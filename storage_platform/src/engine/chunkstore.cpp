/**
 * @file chunkstore.cpp
 * @brief 块文件的落盘、校验、代际维护与回收。
 *
 * 约束：
 *   - 块 ID 即内容 SHA-256，写入先写临时文件，校验通过后再原子改名。
 *   - 按块锁保护同一块 id 的写入、删除与回收，核对代际后再动文件。
 *   - 目录 fsync 与文件 fsync 都要做；缺失不能当作持久化成功。
 */

#include "engine/chunkstore.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string_view>
#include <vector>

#include <openssl/evp.h>
#include <system_error>

#include "common/crypto.h"
#include "common/error.h"
#include "common/fsutil.h"
#include "common/log.h"

namespace sp {
namespace engine {
namespace {

constexpr size_t kCopyChunk = 1 << 20;

// 目录/文件名安全字符集：允许字母数字与 `-`/`_`
//
// - 但绝不允许 `.`、`/`、`\` 等可构造路径穿越的字符。
// - 外部输入（RPC的 chunk_id、请求里的 upload_id）在拼进路径前都必须通过它，否则 "../"
// 之类的值可越出data_dir 任意读写。
bool isSafeSegment(const std::string &strValue) {
    if (strValue.empty() || strValue.size() > 128) {
        return false;
    }
    for (char cChar : strValue) {
        const bool bAlnum = (cChar >= '0' && cChar <= '9') ||
                            (cChar >= 'a' && cChar <= 'z') ||
                            (cChar >= 'A' && cChar <= 'Z');
        if (!bAlnum && cChar != '-' && cChar != '_') {
            return false;
        }
    }
    return true;
}

// trash 内文件名编码删除时间（毫秒）：rename 保留原 mtime
//
// - 不会自动刷新；只有把删除时间写进文件名，reclaimTrash 才能对每个文件按各自年龄判定，
// 而不必依赖目录mtime（目录 mtime 会被同一代际目录里任意一次移入刷新，导致长期不回收）。
int64_t wallClockMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// - 已校验缓存键：期望内容身份（chunk_id + 期望 SHA +
// 期望长度 + 代际）与打开 fd 的文件身份（dev/ino/size/mtime_ns/ctime_ns）。
// - 前缀固定为 `<chunk_id>|`；ChunkVerifyCache::invalidate 按该前缀删除全部变体。
// - 任一字段变化都必须重新整块校验：只按 chunk_id 命中会把"换了文件、换了代际、
// 期望摘要不同的副本"当成已验证。
std::string verifyCacheKey(const std::string &strChunkId, const std::string &strExpectedSha,
                           uint64_t u64ExpectedLength, uint64_t u64Generation,
                           const struct stat &resStat) {
    return strChunkId + "|" + strExpectedSha + "|" + std::to_string(u64ExpectedLength) + "|" +
           std::to_string(u64Generation) + "|" + std::to_string(resStat.st_dev) + "|" +
           std::to_string(resStat.st_ino) + "|" +
           std::to_string(static_cast<uint64_t>(resStat.st_size)) + "|" +
           std::to_string(static_cast<int64_t>(resStat.st_mtim.tv_sec)) + "." +
           std::to_string(resStat.st_mtim.tv_nsec) + "|" +
           std::to_string(static_cast<int64_t>(resStat.st_ctim.tv_sec)) + "." +
           std::to_string(resStat.st_ctim.tv_nsec);
}

// - 文件身份等价（§4.1 的复核判据）：dev/ino/size/mtime_ns/ctime_ns 全等。
bool sameFileIdentity(const struct stat &resA, const struct stat &resB) {
    return resA.st_dev == resB.st_dev && resA.st_ino == resB.st_ino &&
           resA.st_size == resB.st_size &&
           resA.st_mtim.tv_sec == resB.st_mtim.tv_sec &&
           resA.st_mtim.tv_nsec == resB.st_mtim.tv_nsec &&
           resA.st_ctim.tv_sec == resB.st_ctim.tv_sec &&
           resA.st_ctim.tv_nsec == resB.st_ctim.tv_nsec;
}

// - 稳定错误码分类：容量不足只认错误码；sp::Error 的
// m_strCode，或 std::system_error 的 ENOSPC/EDQUOT。绝不匹配 message 文本：文案会随
// 措辞/本地化漂移，也会把含"空间/容量"字样的普通 IO 故障误判成容量不足（返回 507
// 会让客户端无限等待容量恢复）。返回空串 = 未分类（按普通失败处理）。
std::string classifyIoErrorCode(const std::exception &errorException) {
    if (const auto *pError = dynamic_cast<const sp::Error *>(&errorException);
        pError != nullptr) {
        return pError->m_strCode;
    }
    if (const auto *pSystem = dynamic_cast<const std::system_error *>(&errorException);
        pSystem != nullptr) {
        if (pSystem->code().value() == ENOSPC || pSystem->code().value() == EDQUOT) {
            return sp::errcode::kInsufficientStorage;
        }
    }
    return {};
}

std::string trashFileName(const std::string &strChunkId, int64_t i64DeletedMs) {
    return strChunkId + "." + std::to_string(i64DeletedMs) + ".chunk";
}

// - 从 trash 文件名解析 chunk_id 与删除时间。兼容旧命名 <chunk_id>.chunk（无时间戳，
// optDeletedMsOut 为空，调用方回退到文件 mtime）。解析失败返回 false（跳过该文件）。
bool parseTrashFileName(const std::string &strName, std::string &strChunkIdOut,
                        std::optional<int64_t> &optDeletedMsOut) {
    strChunkIdOut.clear();
    optDeletedMsOut.reset();
    static constexpr std::string_view kStrSuffix = ".chunk";
    if (strName.size() <= kStrSuffix.size() ||
        strName.compare(strName.size() - kStrSuffix.size(), kStrSuffix.size(), kStrSuffix) !=
            0) {
        return false;
    }
    const std::string strBase = strName.substr(0, strName.size() - kStrSuffix.size());
    const size_t nDot = strBase.find('.');
    if (nDot == std::string::npos) {
        strChunkIdOut = strBase;
    } else {
        strChunkIdOut = strBase.substr(0, nDot);
        const std::string strMs = strBase.substr(nDot + 1);
        if (strMs.empty()) {
            return false;
        }
        try {
            size_t nConsumed = 0;
            const int64_t i64Ms = std::stoll(strMs, &nConsumed);
            if (nConsumed != strMs.size()) {
                return false;
            }
            optDeletedMsOut = i64Ms;
        } catch (const std::exception &) {
            return false;
        }
    }
    // - chunk_id 必须是 64 位十六进制，避免把运维残留的任意文件当成块回收。
    return isHexSha256(strChunkIdOut);
}

}  // namespace

// - 已校验缓存

int64_t ChunkVerifyCache::monotonicMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

ChunkVerifyCache::ChunkVerifyCache(size_t nMaxEntries, int nTtlSeconds)
    : m_nMaxEntries(std::max<size_t>(1, nMaxEntries)),
      m_i64TtlMs(std::max(1, nTtlSeconds) * 1000LL) {}

bool ChunkVerifyCache::hitLocked(const std::string &strKey) const {
    const auto iterEntry = m_mapEntries.find(strKey);
    if (iterEntry == m_mapEntries.end()) {
        return false;
    }
    if (iterEntry->second.m_i64ExpiresMs <= monotonicMs()) {
        return false;  // 过期：调用方按需重新校验并覆盖
    }
    return true;
}

void ChunkVerifyCache::insertLocked(const std::string &strKey) {
    Entry entry;
    entry.m_i64ExpiresMs = monotonicMs() + m_i64TtlMs;
    m_mapEntries[strKey] = entry;
    if (const auto iterOrder = m_mapOrder.find(strKey); iterOrder != m_mapOrder.end()) {
        m_listOrder.splice(m_listOrder.end(), m_listOrder, iterOrder->second);
    } else {
        m_listOrder.push_back(strKey);
        m_mapOrder[strKey] = std::prev(m_listOrder.end());
    }
    evictLocked();
}

void ChunkVerifyCache::evictLocked() {
    while (m_mapEntries.size() > m_nMaxEntries && !m_listOrder.empty()) {
        const std::string strOldest = m_listOrder.front();
        m_listOrder.pop_front();
        m_mapOrder.erase(strOldest);
        m_mapEntries.erase(strOldest);
    }
}

ChunkVerifyCache::Lookup ChunkVerifyCache::begin(const std::string &strKey) {
    std::lock_guard<std::mutex> lkGuard(m_mtx);
    if (hitLocked(strKey)) {
        // - 命中：刷新 LRU 位置（但不改过期时刻，避免无限续期延长静默损坏窗口）。
        if (const auto iterOrder = m_mapOrder.find(strKey); iterOrder != m_mapOrder.end()) {
            m_listOrder.splice(m_listOrder.end(), m_listOrder, iterOrder->second);
        }
        return Lookup::kHit;
    }
    if (m_mapFlight[strKey] > 0) {
        return Lookup::kInFlight;
    }
    ++m_mapFlight[strKey];
    return Lookup::kMiss;
}

void ChunkVerifyCache::finish(const std::string &strKey, bool bOk) {
    {
        std::lock_guard<std::mutex> lkGuard(m_mtx);
        if (bOk) {
            insertLocked(strKey);
        }
        clearFlightLocked(strKey);
    }
    m_cv.notify_all();
}

void ChunkVerifyCache::recordVerified(const std::string &strKey) {
    std::lock_guard<std::mutex> lkGuard(m_mtx);
    insertLocked(strKey);
}

void ChunkVerifyCache::clearFlightLocked(const std::string &strKey) {
    if (const auto iterFlight = m_mapFlight.find(strKey); iterFlight != m_mapFlight.end()) {
        if (--iterFlight->second == 0) {
            m_mapFlight.erase(iterFlight);
        }
    }
}

ChunkVerifyCache::Flight::Flight(ChunkVerifyCache *pCache, std::string strKey)
    : m_pCache(pCache), m_strKey(std::move(strKey)) {
    if (m_pCache == nullptr) {
        m_eLookup = Lookup::kHit;  // 无缓存：调用方按"无需校验"处理
        return;
    }
    // - 完整的 begin/wait 循环：命中即返回；同键在途则等待其完成（single-flight）
    // - 校验失败后由本对象接管（kMiss）。仅 kMiss 时本对象持有在途标记。
    for (;;) {
        const Lookup eLookup = m_pCache->begin(m_strKey);
        if (eLookup == Lookup::kHit) {
            m_eLookup = Lookup::kHit;
            return;
        }
        if (eLookup == Lookup::kInFlight) {
            if (m_pCache->waitFlight(m_strKey)) {
                m_eLookup = Lookup::kHit;
                return;
            }
            continue;  // 在途校验失败：本对象接管校验
        }
        m_eLookup = Lookup::kMiss;  // begin 已置在途标记，由本对象持有
        return;
    }
}

ChunkVerifyCache::Flight::~Flight() {
    // - 无论正常结束、提前返回还是抛异常，都必须清掉在途标记；否则该键会永久"在途"，
    // 后续等待者（waitFlight）将永远阻塞（单飞泄漏）。
    if (m_pCache != nullptr && m_eLookup == Lookup::kMiss) {
        m_pCache->finish(m_strKey, m_bResult);
    }
}

bool ChunkVerifyCache::waitFlight(const std::string &strKey) {
    std::unique_lock<std::mutex> lkGuard(m_mtx);
    m_cv.wait(lkGuard, [&] { return m_mapFlight.find(strKey) == m_mapFlight.end(); });
    return hitLocked(strKey);
}

void ChunkVerifyCache::invalidate(const std::string &strChunkId) {
    // - 键前缀 "chunk_id|"：删除该块的全部身份变体。写/删/隔离/代际变更后调用。
    const std::string strPrefix = strChunkId + "|";
    std::lock_guard<std::mutex> lkGuard(m_mtx);
    for (auto iterEntry = m_mapEntries.begin(); iterEntry != m_mapEntries.end();) {
        if (iterEntry->first.compare(0, strPrefix.size(), strPrefix) == 0) {
            if (const auto iterOrder = m_mapOrder.find(iterEntry->first);
                iterOrder != m_mapOrder.end()) {
                m_listOrder.erase(iterOrder->second);
                m_mapOrder.erase(iterOrder);
            }
            iterEntry = m_mapEntries.erase(iterEntry);
        } else {
            ++iterEntry;
        }
    }
}

void ChunkVerifyCache::clear() {
    std::lock_guard<std::mutex> lkGuard(m_mtx);
    m_mapEntries.clear();
    m_mapOrder.clear();
    m_listOrder.clear();
}

size_t ChunkVerifyCache::size() const {
    std::lock_guard<std::mutex> lkGuard(m_mtx);
    return m_mapEntries.size();
}

void ChunkVerifyCache::recordHashedBytes(uint64_t u64Bytes) {
    std::lock_guard<std::mutex> lkGuard(m_mtx);
    m_u64HashedBytes += u64Bytes;
}

uint64_t ChunkVerifyCache::hashedBytes() const {
    std::lock_guard<std::mutex> lkGuard(m_mtx);
    return m_u64HashedBytes;
}

void ChunkVerifyCache::resetHashedBytes() {
    std::lock_guard<std::mutex> lkGuard(m_mtx);
    m_u64HashedBytes = 0;
}

ChunkStore::ChunkStore(Config pConfig)
    : m_config(std::move(pConfig)),
      m_spWriteBudget(WriteBudget::sharedForPath(m_config.m_pathRoot)) {
    m_upVerifyCache = std::make_unique<ChunkVerifyCache>(m_config.m_nChunkVerifyCacheEntries,
                                                         m_config.m_nChunkVerifyCacheTtlSeconds);
}

fs::path ChunkStore::chunkPath(const std::string &strChunkId) const {
    // - <data_dir>/chunks/<sha256[0:2]>/<sha256[2:4]>/<chunk_id>.chunk（§4）。
    // - chunk_id 必须是 64 位小写十六进制：直接拼进路径前校验，拒绝路径穿越。
    if (!isHexSha256(strChunkId)) {
        throw std::invalid_argument("非法 chunk_id");
    }
    fs::path pathBase = m_config.m_pathRoot / "chunks";
    pathBase /= strChunkId.substr(0, 2);
    pathBase /= strChunkId.substr(2, 2);
    return pathBase / (strChunkId + ".chunk");
}

fs::path ChunkStore::stagingDir(const std::string &strRequestId) const {
    if (!isSafeSegment(strRequestId)) {
        throw std::invalid_argument("非法 staging 请求 ID");
    }
    return m_config.m_pathRoot / "staging" / strRequestId;
}

void ChunkStore::prepare() {
    ensureDir(m_config.m_pathRoot / "chunks");
    ensureDir(m_config.m_pathRoot / "staging");
    ensureDir(m_config.m_pathRoot / "trash");
}

std::string ChunkStore::chunkIoErrorCode(const std::exception &errorException) {
    return classifyIoErrorCode(errorException);
}

void ChunkStore::checkSpace(uint64_t u64Bytes) const {
    // - 判据与文案复用 common 层唯一实现（与 BlobStore、WriteBudget 一致）。
    assertFreeCapacity(spaceInfo(m_config.m_pathRoot), u64Bytes, m_config.m_dMinFreeRatio);
}

bool ChunkStore::hasSpaceFor(uint64_t u64Bytes) const {
    // 计入在途写入预约：并发写入的字节占用已经确定（只是尚未落盘）
    //
    // - 检查时必须一起扣减，否则多个并发写入可同时通过检查后一起越过 MIN_FREE_RATIO。
    // - 预算按文件系统共享，因此同盘 BlobStore的在途预约同样计入。
    try {
        checkSpace(u64Bytes + m_spWriteBudget->reservedBytes());
        return true;
    } catch (const std::exception &) {
        return false;
    }
}

ChunkStore::WriteReserve ChunkStore::reserveForWrite(uint64_t u64Bytes) {
    // - 检查与计入在同一把共享预算锁内完成：并发预留（含同盘 BlobStore 的溢写预约）
    // 不会同时通过检查后一起落盘。
    m_spWriteBudget->reserve(m_config.m_pathRoot, u64Bytes, m_config.m_dMinFreeRatio);
    return WriteReserve(this, u64Bytes);
}

ChunkStore::WriteReserve::WriteReserve(ChunkStore *pStore, uint64_t u64Bytes)
    : m_pStore(pStore), m_u64Bytes(u64Bytes) {}

ChunkStore::WriteReserve::WriteReserve(WriteReserve &&other) noexcept
    : m_pStore(other.m_pStore), m_u64Bytes(other.m_u64Bytes) {
    other.m_pStore = nullptr;
    other.m_u64Bytes = 0;
}

ChunkStore::WriteReserve &ChunkStore::WriteReserve::operator=(WriteReserve &&other) noexcept {
    if (this != &other) {
        release();
        m_pStore = other.m_pStore;
        m_u64Bytes = other.m_u64Bytes;
        other.m_pStore = nullptr;
        other.m_u64Bytes = 0;
    }
    return *this;
}

void ChunkStore::WriteReserve::release() noexcept {
    if (m_pStore != nullptr) {
        m_pStore->m_spWriteBudget->release(m_u64Bytes);
        m_pStore = nullptr;
        m_u64Bytes = 0;
    }
}

ChunkStore::WriteReserve::~WriteReserve() { release(); }

void ChunkStore::syncDir(const fs::path &pathDir) const {
    // - 测试缝优先：注入的同步失败模拟"rename 成功、fsync 失败"的持久化边界。
    if (m_fnTestDirSync) {
        m_fnTestDirSync(pathDir);
        return;
    }
    fsyncDir(pathDir);
}

bool ChunkStore::generationAllowedLocked(const std::string &strChunkId,
                                            uint64_t u64Generation) const {
    // - 闸门由引擎注入（读启用标记与 max_gc）。未注入时保持历史语义：ChunkStore 的
    // 直接调用方（离线工具/单测）没有状态机可读，不能凭空拒绝。
    if (!m_fnGenerationGate) {
        return true;
    }
    return m_fnGenerationGate(strChunkId, u64Generation);
}

ChunkIoResult ChunkStore::writeChunk(const std::string &strRequestId,
                                     const std::string &strChunkId, const char *pData,
                                     uint64_t u64Length, uint64_t u64Generation) {
    if (!isHexSha256(strChunkId)) {
        return {false, "非法 chunk_id"};
    }
    if (!isSafeSegment(strRequestId)) {
        return {false, "非法 staging 请求 ID"};
    }
    // 同 chunk_id 已落盘：内容由 ID 决定
    //
    // - 但不能无条件短路；已存在的文件可能被截断、损坏或伪造。
    // - 先校验内容摘要，通过才视为幂等；否则覆盖重建，避免把损坏副本当成 durable
    // 报告给调用方（修复路径依赖这一点）。
    // - 存在性校验、内容校验、代际闸门与代际标记更新必须与 deleteChunk的"核对代际 +
    // 移入trash"处于同一临界区（§11）：若在锁外校验、只在写标记时加锁，
    // 则并发的旧代际删除可在两步之间把文件移入 trash，本线程随后仅拿锁写标记并返回durable，
    // 而文件已不在原位；违反 §11「在途的旧代际删除不得删除更新的副本」。
    // - 幂等短路仍须更新代际标记：同一内容被新一代再写入时，标记要前进到新一代，
    // 否则旧代际删除会把这份文件当成"旧文件"删掉。
    // - 整个写入只取一次块锁：持有块锁再调 writeChunk/overwriteChunk
    // 会重新取同一把非递归锁（自死锁），因此落盘动作走已持锁的私有原语。
    std::lock_guard<std::mutex> lkGuard(chunkLock(strChunkId));
    if (!generationAllowedLocked(strChunkId, u64Generation)) {
        return {false, "预约代际不可用（零代际或已被回收），需重新分配",
                "generation_unavailable"};
    }
    const fs::path pathFinal = chunkPath(strChunkId);
    if (fileExists(pathFinal)) {
        if (verifyChunk(strChunkId)) {
            // 防线（纵深）：文件已带更大的代际标记
            //
            // - 说明当前请求携带的预约已过期（如：本次写入的预约 R 之后，已有更新的一次 alloc + GC
            // 推进了水位/墓碑）。
            // - 此时报告 durable 会让迟到的旧代际删除把这份更新的副本当"旧文件"删掉，
            // 而调用方已认为它落盘成功（§11）。
            // - 拒绝并要求重新分配。
            // - 空预约（0）保持历史旁路语义（旧调用方/单元测试）。
            if (u64Generation != 0) {
                if (const auto optTag = readChunkTag(strChunkId);
                    optTag.has_value() && *optTag > u64Generation) {
                    return {false, "预约已过期，需重新分配代际"};
                }
            }
            if (u64Generation != 0 && !putChunkTag(strChunkId, u64Generation)) {
                return {false, "写代际标记失败"};
            }
            return {true, ""};
        }
        logWarn("engine.chunkstore_existing_corrupt",
                {{"chunk_id", strChunkId}, {"action", "overwrite"}});
    }
    return writeChunkFileLocked(strRequestId, strChunkId, pData, u64Length, u64Generation);
}

StageChunkWriteResult ChunkStore::writeStageChunk(const std::string &strRequestId,
                                                   const std::string &strChunkId,
                                                   const char *pData, uint64_t u64Length,
                                                   uint64_t u64Generation) {
    StageChunkWriteResult result;
    result.m_strChunkId = strChunkId;
    result.m_u64Generation = u64Generation;
    result.m_u64Length = u64Length;
    const auto reject = [&result](StageChunkWriteStatus eStatus,
                                  const std::string &strDetail) {
        result.m_eStatus = eStatus;
        result.m_strDetail = strDetail;
        result.m_bDurable = false;
        result.m_bFreshCreationProven = false;
        result.m_bFreshCreate = false;
        result.m_bBytesVerified = false;
        return result;
    };
    if (!isHexSha256(strChunkId) || !isSafeSegment(strRequestId) || pData == nullptr ||
        u64Length == 0 || u64Generation == 0) {
        return reject(StageChunkWriteStatus::kConflict, "invalid_stage_write_request");
    }
    if (sha256Hex(std::string_view(pData, static_cast<size_t>(u64Length))) != strChunkId) {
        return reject(StageChunkWriteStatus::kConflict, "stage_bytes_digest_mismatch");
    }

    std::lock_guard<std::mutex> lkGuard(chunkLock(strChunkId));
    if (!generationAllowedLocked(strChunkId, u64Generation)) {
        return reject(StageChunkWriteStatus::kConflict, "generation_unavailable");
    }
    const fs::path pathFinal = chunkPath(strChunkId);
    const bool bFileExists = fileExists(pathFinal);
    const std::optional<uint64_t> optTag = readChunkTag(strChunkId);
    if (bFileExists || optTag.has_value()) {
        // 任何既有文件/tag 都必须精确匹配，否则不覆盖：歧义、旧代、新代一律 conflict。
        if (!bFileExists || !optTag.has_value()) {
            return reject(StageChunkWriteStatus::kConflict,
                          "existing_file_or_tag_ambiguous");
        }
        if (*optTag != u64Generation) {
            return reject(StageChunkWriteStatus::kConflict,
                          *optTag > u64Generation ? "newer_tag_preserved"
                                                  : "older_tag_preserved");
        }
        result.m_bObservedUnderPhysicalLock = true;
        if (chunkLength(strChunkId) != u64Length) {
            return reject(StageChunkWriteStatus::kConflict, "existing_length_mismatch");
        }
        if (!openVerifiedResult(strChunkId, u64Length).ok()) {
            return reject(StageChunkWriteStatus::kConflict,
                          "existing_bytes_not_verified");
        }
        result.m_eStatus = StageChunkWriteStatus::kDurableExisting;
        result.m_strDetail = "durable_existing_exact_generation";
        result.m_bDurable = true;
        result.m_bFreshCreationProven = false;
        result.m_bNoExistingFileOrTagBeforeCreate = false;
        result.m_bFreshCreate = false;
        result.m_bBytesVerified = true;
        return result;
    }

    // 无既有文件且无 tag：锁内观察成立，开始 fresh create。
    result.m_bObservedUnderPhysicalLock = true;
    result.m_bNoExistingFileOrTagBeforeCreate = true;
    try {
        // 与普通副本写一致：实际新增字节前检查空间并计入在途预算，容量不足保持 507。
        ChunkStore::WriteReserve reserve = reserveForWrite(u64Length);
        const ChunkIoResult resWrite =
            writeChunkFileLocked(strRequestId, strChunkId, pData, u64Length, u64Generation);
        if (!resWrite.m_bOk) {
            if (resWrite.m_strCode == sp::errcode::kInsufficientStorage) {
                return reject(StageChunkWriteStatus::kInsufficientStorage,
                              resWrite.m_strError.empty() ? "insufficient_storage"
                                                          : resWrite.m_strError);
            }
            return reject(StageChunkWriteStatus::kIoError,
                          resWrite.m_strError.empty() ? "stage_write_failed"
                                                      : resWrite.m_strError);
        }
    } catch (const std::exception &errorException) {
        if (chunkIoErrorCode(errorException) == sp::errcode::kInsufficientStorage) {
            return reject(StageChunkWriteStatus::kInsufficientStorage,
                          "insufficient_storage");
        }
        return reject(StageChunkWriteStatus::kIoError, "stage_write_exception");
    }
    if (readChunkTag(strChunkId) != std::optional<uint64_t>(u64Generation) ||
        chunkLength(strChunkId) != u64Length ||
        !openVerifiedResult(strChunkId, u64Length).ok()) {
        return reject(StageChunkWriteStatus::kIoError, "post_create_verify_failed");
    }
    result.m_eStatus = StageChunkWriteStatus::kDurableFresh;
    result.m_strDetail = "durable_fresh_lock_scoped";
    result.m_bDurable = true;
    result.m_bFreshCreationProven = true;
    result.m_bFreshCreate = true;
    result.m_bBytesVerified = true;
    return result;
}

ChunkIoResult ChunkStore::overwriteChunk(const std::string &strRequestId,
                                        const std::string &strChunkId, const char *pData,
                                        uint64_t u64Length, uint64_t u64Generation) {
    if (!isHexSha256(strChunkId)) {
        return {false, "非法 chunk_id"};
    }
    if (!isSafeSegment(strRequestId)) {
        return {false, "非法 staging 请求 ID"};
    }
    // - 与 deleteChunk 共用按块锁：删除的"核对代际 + 移入 trash"不能与本次写入交错，
    // 否则删掉的可能是刚写入的新副本（§11 的竞态窗口）。
    std::lock_guard<std::mutex> lkGuard(chunkLock(strChunkId));
    if (!generationAllowedLocked(strChunkId, u64Generation)) {
        return {false, "预约代际不可用（零代际或已被回收），需重新分配",
                "generation_unavailable"};
    }
    return writeChunkFileLocked(strRequestId, strChunkId, pData, u64Length, u64Generation);
}

ChunkIoResult ChunkStore::writeChunkFileLocked(const std::string &strRequestId,
                                               const std::string &strChunkId, const char *pData,
                                               uint64_t u64Length, uint64_t u64Generation) {
    // - 调用方必须已持有该块的按块锁（writeChunk/overwriteChunk 统一取一次锁）。
    const fs::path pathFinal = chunkPath(strChunkId);
    try {
        const fs::path pathStaging = stagingDir(strRequestId);
        // 目录创建放在 try 内：写满（ENOSPC/EDQUOT）等失败与后续写入走同一失败路径
        //
        // - 错误经chunkIoErrorCode 归类为稳定错误码（insufficient_storage → 507）
        // - 其余按 500/503 上报（容量不足保留读取、拒绝写入）。
        ensureDir(pathFinal.parent_path());
        ensureDir(pathStaging);
        // - 临时文件 -> 校验 -> fsync -> 原子改名（§4 写入顺序）。
        TempFile temp(pathStaging, ".tmp");
        size_t nWritten = 0;
        while (nWritten < u64Length) {
            const ssize_t nResult =
                ::write(temp.fd(), pData + nWritten,
                        static_cast<size_t>(u64Length) - nWritten);
            if (nResult < 0) {
                if (errno == EINTR) {
                    continue;
                }
                throwFsError(errno, "写入块临时文件失败");
            }
            nWritten += static_cast<size_t>(nResult);
        }
        temp.sync();
        temp.commit(pathFinal);
        // - 写入改变了文件身份：失效该块的已校验缓存，避免把新内容误当作已验证
        // （§4.1：写入/删除/隔离/代际变更都必须失效）。
        m_upVerifyCache->invalidate(strChunkId);
        // 文件落盘后再写代际标记（同一临界区内）：标记是"这份文件属于哪一代"的唯一凭据
        //
        // - 删除据此判断是否该拒绝（§11的竞态窗口）。
        // - 标记写失败不能算落盘成功；否则调用方会以为副本 durable，而它处于"可能被旧代际删除误删"
        // 的状态。
        if (u64Generation != 0 && !putChunkTag(strChunkId, u64Generation)) {
            return {false, "写代际标记失败"};
        }
        return {true, ""};
    } catch (const std::exception &errorException) {
        // 只清理本次的临时文件：TempFile 析构已负责 unlink 自己的 .tmp
        //
        // - 不能调用 discardStaging(requestId)；它删除整个 request的 staging 目录，
        // 而同一上传的多个分片共享该目录（requestId = upload_id）：
        // 并发分片时一次失败会删掉其他在途分片的临时文件，使它们的 rename 以 ENOENT 失败。
        return {false, errorException.what(), chunkIoErrorCode(errorException)};
    }
}

ChunkIoResult ChunkStore::readChunk(const std::string &strChunkId, uint64_t u64Offset,
                                    uint64_t u64Length, std::string &strOut) {
    if (!isHexSha256(strChunkId)) {
        return {false, "非法 chunk_id"};
    }
    const fs::path pathFile = chunkPath(strChunkId);
    if (!fileExists(pathFile)) {
        return {false, "块不存在: " + strChunkId};
    }
    try {
        ReadHandle handle = ReadHandle::open(pathFile);
        // - 越界读取按损坏处理：长度不符说明落盘内容被截断或改写。
        if (u64Offset > handle.size() || u64Length > handle.size() - u64Offset) {
            return {false, "读取范围超出块长度: " + strChunkId};
        }
        strOut.assign(static_cast<size_t>(u64Length), '\0');
        uint64_t u64Done = 0;
        while (u64Done < u64Length) {
            const size_t nWanted = static_cast<size_t>(
                std::min<uint64_t>(u64Length - u64Done, kCopyChunk));
            handle.preadExact(strOut.data() + u64Done, nWanted, u64Offset + u64Done);
            u64Done += nWanted;
        }
        return {true, ""};
    } catch (const std::exception &errorException) {
        // - 读路径同样按码分类：EIO/短读是 IO 故障，ENOSPC 只是容量（读不该因容量失败，
        // 但分类必须真实，不能靠文案猜测）。
        return {false, errorException.what(), chunkIoErrorCode(errorException)};
    }
}

uint64_t ChunkStore::chunkLength(const std::string &strChunkId) const {
    if (!isHexSha256(strChunkId)) {
        return 0;
    }
    const fs::path pathFile = chunkPath(strChunkId);
    if (!fileExists(pathFile)) {
        return 0;
    }
    try {
        return fileSize(pathFile);
    } catch (const std::exception &) {
        return 0;
    }
}

int64_t ChunkStore::chunkFileAgeSeconds(const std::string &strChunkId) const {
    if (!isHexSha256(strChunkId)) {
        return -1;
    }
    std::error_code resEc;
    const fs::path pathFile = chunkPath(strChunkId);
    const auto tpWrite = fs::last_write_time(pathFile, resEc);
    if (resEc) {
        return -1;
    }
    const auto tpNow = fs::file_time_type::clock::now();
    return std::chrono::duration_cast<std::chrono::seconds>(tpNow - tpWrite).count();
}

// 内容寻址校验的唯一实现：分块读取句柄内容并计算 SHA-256
//
// - 与期望 id 比较。
// - bDigestOkOut 为真表示摘要本身算成功（内容未必匹配）；pCtx 分配/读取/计算失败时按 IO
// 故障处理（返回false 且 bDigestOkOut=false）。
// - 分块读取避免整块驻留内存。
// - pfnTakeBandwidth 非空时在每段（≤1 MiB）读取前回调其字节数，供 scrub 分段限速。
// - pu64BytesReadOut 非空时累计本次为校验而读入的字节数（§4.1的"验证读字节计数"：
// 命中校验缓存时必须为0，冷块必须等于整块长度）。
static bool digestHandleMatches(const ReadHandle &handle, const std::string &strExpectedId,
                                bool *pbDigestOkOut,
                                const std::function<void(uint64_t)> &pfnTakeBandwidth = {},
                                uint64_t *pu64BytesReadOut = nullptr) {
    if (pbDigestOkOut != nullptr) {
        *pbDigestOkOut = false;
    }
    const uint64_t u64Size = handle.size();
    EVP_MD_CTX *pCtx = EVP_MD_CTX_new();
    if (pCtx == nullptr) {
        return false;  // 本地资源故障，不是内容损坏
    }
    bool bOk = EVP_DigestInit_ex(pCtx, EVP_sha256(), nullptr) == 1;
    std::string strBuffer;
    strBuffer.resize(kCopyChunk);
    uint64_t u64Offset = 0;
    while (bOk && u64Offset < u64Size) {
        const size_t nWanted = static_cast<size_t>(
            std::min<uint64_t>(u64Size - u64Offset, strBuffer.size()));
        if (pfnTakeBandwidth) {
            pfnTakeBandwidth(nWanted);
        }
        handle.preadExact(strBuffer.data(), nWanted, u64Offset);
        if (pu64BytesReadOut != nullptr) {
            *pu64BytesReadOut += nWanted;
        }
        bOk = EVP_DigestUpdate(pCtx, strBuffer.data(), nWanted) == 1;
        u64Offset += nWanted;
    }
    unsigned char arrDigest[EVP_MAX_MD_SIZE];
    unsigned int nDigest = 0;
    if (bOk) {
        bOk = EVP_DigestFinal_ex(pCtx, arrDigest, &nDigest) == 1;
    }
    EVP_MD_CTX_free(pCtx);
    if (!bOk) {
        return false;
    }
    if (pbDigestOkOut != nullptr) {
        *pbDigestOkOut = true;
    }
    return hexEncode(arrDigest, nDigest) == strExpectedId;
}

// - 取打开句柄的文件身份（dev/ino/size/时间戳）；失败返回 false。
static bool fstatHandle(const ReadHandle &handle, struct stat *pStatOut) {
    if (::fstat(handle.fd(), pStatOut) != 0 || !S_ISREG(pStatOut->st_mode)) {
        return false;
    }
    return true;
}

// 哈希完成后的身份复核：先调用测试缝（生产为空）
//
// - 句柄不换，比较的才是同一 inode的身份变化（原位改写/截断），而不是"路径指向了新文件"。
// - pbStatOkOut 为假 = 复核 fstat 本身失败：这是 IO 故障，不是身份变化。
bool identityUnchangedAfterHash(const ReadHandle &handle, const struct stat &resBefore,
                                const std::function<void()> *pfnFaultForTest,
                                bool *pbStatOkOut) {
    if (pbStatOkOut != nullptr) {
        *pbStatOkOut = false;
    }
    if (pfnFaultForTest != nullptr && *pfnFaultForTest) {
        (*pfnFaultForTest)();
    }
    struct stat resAfter {};
    if (::fstat(handle.fd(), &resAfter) != 0) {
        return false;
    }
    if (pbStatOkOut != nullptr) {
        *pbStatOkOut = true;
    }
    return sameFileIdentity(resBefore, resAfter);
}

bool ChunkStore::verifyChunk(const std::string &strChunkId) const {
    if (!isHexSha256(strChunkId)) {
        return false;
    }
    const fs::path pathFile = chunkPath(strChunkId);
    if (!fileExists(pathFile)) {
        return false;
    }
    const uint64_t u64Generation = readChunkTag(strChunkId).value_or(0);
    // - §4.1：验证前后身份必须一致；不一致（原位改写/截断发生在哈希期间）时重试一次，
    // 两次都不一致按读取失败处理；绝不把"文件被换掉"当成内容损坏或已验证。
    for (int nAttempt = 0; nAttempt < 2; ++nAttempt) {
        try {
            ReadHandle handle = ReadHandle::open(pathFile);
            struct stat resStat {};
            if (!fstatHandle(handle, &resStat)) {
                return false;
            }
            const std::string strKey =
                verifyCacheKey(strChunkId, strChunkId, 0, u64Generation, resStat);
            // 已校验缓存：命中即直接返回
            //
            // - 不重复整块哈希（§4.1的性能边界）；同键在途则等待（single-flight）。
            // - Flight 构造即完成整个 begin/wait/接管循环，并保证任何路径都清除在途标记。
            ChunkVerifyCache::Flight flight(m_upVerifyCache.get(), strKey);
            if (flight.lookup() == ChunkVerifyCache::Lookup::kHit) {
                return true;
            }
            bool bDigestOk = false;
            uint64_t u64Hashed = 0;
            const bool bMatch =
                digestHandleMatches(handle, strChunkId, &bDigestOk, {}, &u64Hashed);
            m_upVerifyCache->recordHashedBytes(u64Hashed);
            // - 只有摘要算成功（无论匹配与否）才登记缓存：IO 故障不得被缓存成"已验证"。
            if (!bDigestOk) {
                flight.setResult(false);
                return false;
            }
            if (!identityUnchangedAfterHash(handle, resStat, &m_fnTestIdentityFault, nullptr)) {
                flight.setResult(false);  // 身份不稳定：不缓存，重试一次
                continue;
            }
            flight.setResult(bMatch);
            return bMatch;
        } catch (const std::exception &) {
            return false;
        }
    }
    return false;  // 两轮身份都不一致：按读取失败处理
}

ChunkOpenStatus ChunkStore::verifyChunkForcedResult(
    const std::string &strChunkId, const std::function<void(uint64_t)> &pfnTakeBandwidth) {
    if (!isHexSha256(strChunkId)) {
        return ChunkOpenStatus::kInvalidId;
    }
    const fs::path pathFile = chunkPath(strChunkId);
    if (!fileExists(pathFile)) {
        return ChunkOpenStatus::kNotFound;
    }
    const uint64_t u64Generation = readChunkTag(strChunkId).value_or(0);
    // - §4.1：强制校验同样要求验证前后身份一致；不一致重试一次，两次都不一致按 IO 故障
    // 报出（不得当损坏隔离：健康副本不能被一次身份抖动移走）。
    for (int nAttempt = 0; nAttempt < 2; ++nAttempt) {
        try {
            // - 忽略热缓存：周期 scrub 必须真正读一遍，才能发现"不改身份"的介质静默损坏。
            ReadHandle handle = ReadHandle::open(pathFile);
            struct stat resStat {};
            if (!fstatHandle(handle, &resStat)) {
                return ChunkOpenStatus::kIoError;
            }
            bool bDigestOk = false;
            uint64_t u64Hashed = 0;
            const bool bMatch =
                digestHandleMatches(handle, strChunkId, &bDigestOk, pfnTakeBandwidth,
                                    &u64Hashed);
            m_upVerifyCache->recordHashedBytes(u64Hashed);
            if (!bDigestOk) {
                return ChunkOpenStatus::kIoError;  // 摘要算失败：瞬时故障，不隔离
            }
            bool bStatOk = false;
            if (!identityUnchangedAfterHash(handle, resStat, &m_fnTestIdentityFault, &bStatOk)) {
                if (!bStatOk) {
                    return ChunkOpenStatus::kIoError;
                }
                continue;  // 身份不一致：重试一次
            }
            if (!bMatch) {
                return ChunkOpenStatus::kDigestMismatch;  // 真损坏，可隔离
            }
            // - 强制校验成功：刷新该文件身份的缓存（不入在途计数，避免与并发的单飞
            // 计数混淆）。
            struct stat resAfter {};
            if (fstatHandle(handle, &resAfter)) {
                m_upVerifyCache->recordVerified(
                    verifyCacheKey(strChunkId, strChunkId, 0, u64Generation, resAfter));
            }
            return ChunkOpenStatus::kOk;
        } catch (const std::exception &) {
            return ChunkOpenStatus::kIoError;
        }
    }
    return ChunkOpenStatus::kIoError;  // 两轮身份都不一致：不隔离、不缓存
}

ChunkOpenResult VerifiedChunkReader::open(const fs::path &pathFile,
                                          const ChunkVerifyRequest &request) {
    ChunkOpenResult resOut;
    if (!isHexSha256(request.m_strChunkId) || !isHexSha256(request.m_strExpectedSha256)) {
        resOut.m_eStatus = ChunkOpenStatus::kInvalidId;
        resOut.m_strError = "非法 chunk_id";
        return resOut;
    }
    if (!fileExists(pathFile)) {
        resOut.m_eStatus = ChunkOpenStatus::kNotFound;
        resOut.m_strError = "块文件不存在";
        return resOut;
    }
    // - §4.1：验证前后身份必须一致；不一致时重试一次，两次都不一致返回 kIoError
    // （瞬时/并发替换，不是内容损坏，不得隔离）。
    for (int nAttempt = 0; nAttempt < 2; ++nAttempt) {
        try {
            ReadHandle handle = ReadHandle::open(pathFile);
            std::string strKey;
            struct stat resStat {};
            const bool bHaveKey = fstatHandle(handle, &resStat);
            std::optional<ChunkVerifyCache::Flight> optFlight;
            if (request.m_pCache != nullptr && bHaveKey) {
                strKey = verifyCacheKey(request.m_strChunkId, request.m_strExpectedSha256,
                                        request.m_u64ExpectedLength, request.m_u64Generation,
                                        resStat);
                // - Flight 构造即完成 begin/wait/接管循环；kHit 时无需再校验。
                optFlight.emplace(request.m_pCache, strKey);
                if (optFlight->lookup() == ChunkVerifyCache::Lookup::kHit) {
                    auto upReader = std::make_unique<VerifiedChunkReader>();
                    upReader->m_handle = std::move(handle);
                    resOut.m_eStatus = ChunkOpenStatus::kOk;
                    resOut.m_upReader = std::move(upReader);
                    return resOut;
                }
            }
            bool bDigestOk = false;
            uint64_t u64Hashed = 0;
            const bool bMatch = digestHandleMatches(handle, request.m_strExpectedSha256,
                                                    &bDigestOk, {}, &u64Hashed);
            if (request.m_pCache != nullptr) {
                request.m_pCache->recordHashedBytes(u64Hashed);
            }
            if (!bDigestOk) {
                // - Digest 计算失败（OpenSSL 内部错误/读错误）：按 IO/本地故障处理，
                // 不判为损坏。
                if (optFlight.has_value()) {
                    optFlight->setResult(false);
                }
                resOut.m_eStatus = ChunkOpenStatus::kIoError;
                resOut.m_strError = "摘要计算失败";
                return resOut;
            }
            bool bStatOk = false;
            if (bHaveKey &&
                !identityUnchangedAfterHash(handle, resStat, request.m_pfnIdentityFaultForTest,
                                            &bStatOk)) {
                if (optFlight.has_value()) {
                    optFlight->setResult(false);  // 身份不稳定：不缓存
                }
                if (!bStatOk) {
                    resOut.m_eStatus = ChunkOpenStatus::kIoError;
                    resOut.m_strError = "块身份复核失败";
                    return resOut;
                }
                continue;  // 身份不一致：重试一次
            }
            if (optFlight.has_value()) {
                optFlight->setResult(bDigestOk && bMatch);
            }
            if (!bMatch) {
                // - 文件完整读出但摘要不符：内容确实损坏，允许隔离。
                resOut.m_eStatus = ChunkOpenStatus::kDigestMismatch;
                resOut.m_strError = "块摘要与 chunk_id 不符";
                return resOut;
            }
            auto upReader = std::make_unique<VerifiedChunkReader>();
            upReader->m_handle = std::move(handle);
            resOut.m_eStatus = ChunkOpenStatus::kOk;
            resOut.m_upReader = std::move(upReader);
            return resOut;
        } catch (const std::exception &errorException) {
            // - 打开/读取/短读抛出的异常（EMFILE、EIO 等）都是"这次没读成"，
            // 不能据此判定副本已坏；否则瞬时故障会把健康副本也移进隔离区。
            resOut.m_eStatus = ChunkOpenStatus::kIoError;
            resOut.m_strError = errorException.what();
            return resOut;
        }
    }
    resOut.m_eStatus = ChunkOpenStatus::kIoError;
    resOut.m_strError = "块校验期间文件身份反复变化";
    return resOut;
}

bool VerifiedChunkReader::readRange(uint64_t u64Offset, uint64_t u64Length,
                                    std::string &strOut) const {
    if (u64Offset > m_handle.size() || u64Length > m_handle.size() - u64Offset) {
        return false;
    }
    strOut.assign(static_cast<size_t>(u64Length), '\0');
    if (u64Length > 0) {
        m_handle.preadExact(strOut.data(), static_cast<size_t>(u64Length), u64Offset);
        m_u64RangeReadBytes += u64Length;  // 只读目标区间：热缓存命中不再整块读
    }
    return true;
}

std::unique_ptr<VerifiedChunkReader> ChunkStore::openVerified(
    const std::string &strChunkId) const {
    return openVerifiedResult(strChunkId).m_upReader;
}

ChunkOpenResult ChunkStore::openVerifiedResult(const std::string &strChunkId,
                                                            uint64_t u64ExpectedLength) const {
    if (!isHexSha256(strChunkId)) {
        ChunkOpenResult resOut;
        resOut.m_eStatus = ChunkOpenStatus::kInvalidId;
        resOut.m_strError = "非法 chunk_id";
        return resOut;
    }
    ChunkVerifyRequest request;
    request.m_strChunkId = strChunkId;
    request.m_strExpectedSha256 = strChunkId;
    request.m_u64ExpectedLength = u64ExpectedLength;
    request.m_u64Generation = readChunkTag(strChunkId).value_or(0);
    request.m_pCache = m_upVerifyCache.get();
    request.m_pfnIdentityFaultForTest = &m_fnTestIdentityFault;
    // - 命中已校验缓存时跳过整块哈希（§4.1，小 Range 不再放大成整块读。
    return VerifiedChunkReader::open(chunkPath(strChunkId), request);
}

bool ChunkStore::hasChunk(const std::string &strChunkId) const {
    if (!isHexSha256(strChunkId)) {
        return false;
    }
    return fileExists(chunkPath(strChunkId));
}

// - 代际标记（§11：副本落盘与旧代际删除的竞态窗口）

fs::path ChunkStore::chunkTagPath(const std::string &strChunkId) const {
    // - 与块文件同目录、同前缀，便于按目录运维（<chunk_id>.chunk.gen）。
    return fs::path(chunkPath(strChunkId).string() + ".gen");
}

std::mutex &ChunkStore::chunkLock(const std::string &strChunkId) {
    // - 固定桶数：同一 chunk_id 必然落同一桶，不同 id 偶发碰撞只多一次串行。
    const size_t nBucket = std::hash<std::string>{}(strChunkId) % kChunkLockBuckets;
    return m_arrChunkLocks[nBucket];
}

std::optional<uint64_t> ChunkStore::readChunkTag(const std::string &strChunkId) const {
    if (!isHexSha256(strChunkId)) {
        return std::nullopt;
    }
    const fs::path pathTag = chunkTagPath(strChunkId);
    if (!fileExists(pathTag)) {
        return std::nullopt;
    }
    try {
        // - 标记文件很小（十进制代际，<21 字节），且由 durableWriteFile 原子改名写入，
        // 因此一次读即可拿全；EINTR 重试，读空/读失败按无标记处理。
        const int hFd = ::open(pathTag.c_str(), O_RDONLY | O_CLOEXEC);
        if (hFd < 0) {
            return std::nullopt;
        }
        char arrBuffer[32] = {0};
        ssize_t nRead = -1;
        do {
            nRead = ::read(hFd, arrBuffer, sizeof(arrBuffer) - 1);
        } while (nRead < 0 && errno == EINTR);
        ::close(hFd);
        if (nRead <= 0) {
            return std::nullopt;
        }
        const std::string strText(arrBuffer, static_cast<size_t>(nRead));
        size_t nConsumed = 0;
        const uint64_t u64Generation = std::stoull(strText, &nConsumed);
        if (nConsumed != strText.size()) {
            return std::nullopt;  // 内容不完整（崩溃残留）：按无标记处理
        }
        return u64Generation;
    } catch (const std::exception &) {
        return std::nullopt;  // 读取/解析失败按无标记处理，删除退化为历史行为
    }
}

bool ChunkStore::putChunkTag(const std::string &strChunkId, uint64_t u64Generation) {
    // - 取较大者：同一内容被新一代再写入时标记必须前进，绝不能回退；回退会让
    // 旧代际删除把新一代的文件误判为"旧文件"而删掉。
    if (const auto optExisting = readChunkTag(strChunkId); optExisting.has_value()) {
        if (*optExisting >= u64Generation) {
            return true;
        }
    }
    try {
        durableWriteFile(chunkTagPath(strChunkId), std::to_string(u64Generation), 0644);
        return true;
    } catch (const std::exception &errorException) {
        logWarn("engine.chunkstore_tag_write_failed",
                {{"chunk_id", strChunkId}, {"generation", u64Generation},
                 {"error", errorException.what()}});
        return false;
    }
}

bool ChunkStore::quarantineChunk(const std::string &strChunkId) {
    if (!isHexSha256(strChunkId)) {
        return false;
    }
    std::lock_guard<std::mutex> lkGuard(chunkLock(strChunkId));
    const fs::path pathFile = chunkPath(strChunkId);
    if (!fileExists(pathFile)) {
        return false;
    }
    try {
        // 隔离到独立子目录（与正常 GC 分代区分）
        //
        // - 文件名带删除时间便于定位；reclaimTrash 跳过 corrupt/，
        // 避免把隔离副本随保留期物理删除（§3.7：误隔离或临时故障隔离的副本仍需留作 repair
        // 的最后手段）。
        const fs::path pathTrash = m_config.m_pathRoot / "trash" / "corrupt";
        ensureDir(pathTrash);
        const fs::path pathTarget = pathTrash / trashFileName(strChunkId, wallClockMs());
        std::error_code resEc;
        fs::rename(pathFile, pathTarget, resEc);
        if (resEc) {
            return false;
        }
        // rename 成功后必须同步源目录与目标目录：否则崩溃可能让"已隔离"只在内存中成立
        //
        // - 恢复后损坏副本仍占用原位、被当作有效副本
        // - 目录同步失败不得报告成功；调用方已据此把该副本视为不可读。
        syncDir(pathFile.parent_path());
        syncDir(pathTrash);
        // - 标记随文件一起离开原位：留着会让重建后的文件被误判为"那一代"。
        removeFile(chunkTagPath(strChunkId));
        m_upVerifyCache->invalidate(strChunkId);
        return true;
    } catch (const std::exception &) {
        return false;
    }
}

ChunkIoResult ChunkStore::deleteChunk(const std::string &strChunkId, uint64_t u64Generation,
                                      const std::function<bool()> &fnAuthorize) {
    if (!isHexSha256(strChunkId)) {
        return {false, "非法 chunk_id"};
    }
    // - 核对与移入 trash 必须原子：否则"核对时文件是旧的、删除时已被新写入替换"，
    // 新副本会被移进 trash（§11 的竞态窗口）。写路径用同一把按块锁。
    std::lock_guard<std::mutex> lkGuard(chunkLock(strChunkId));
    if (fnAuthorize && !fnAuthorize()) return {false, "退休授权已变化"};
    return deleteChunkLocked(strChunkId, u64Generation);
}

ChunkIoResult ChunkStore::deleteChunkLocked(const std::string &strChunkId,
                                            uint64_t u64Generation) {
    // - 调用方必须已持有该块的按块锁（deleteChunk 统一取一次锁）。
    const fs::path pathFile = chunkPath(strChunkId);
    if (!fileExists(pathFile)) {
        // 文件已不在原位
        //
        // - 可能是从未写入，也可能是上一轮 rename 已完成但目录 fsync 失败
        // 不能把"缺失"当作持久化成功，必须补做目录同步后才报告 ALREADY_ABSENT，
        // 否则该删除在崩溃后可能回滚。
        try {
            syncDir(pathFile.parent_path());
        } catch (const std::exception &errorException) {
            return {false, std::string("目录同步失败: ") + errorException.what(),
                    chunkIoErrorCode(errorException)};
        }
        if (const auto optTag = readChunkTag(strChunkId); optTag.has_value()) {
            // - 孤立标记：删除它并同步标记目录，保证"标记消失"也持久化。
            removeFile(chunkTagPath(strChunkId));
            try {
                syncDir(pathFile.parent_path());
            } catch (const std::exception &errorException) {
                return {false, std::string("标记目录同步失败: ") + errorException.what(),
                        chunkIoErrorCode(errorException)};
            }
        }
        m_upVerifyCache->invalidate(strChunkId);
        return {true, ""};
    }
    // - 文件标记比本次要回收的代际更新 → 这份文件由更新的写入产生（典型现场：
    // 新上传已落盘、元数据尚未提交，而旧的删除请求正在重试）。拒绝删除。
    if (const auto optTag = readChunkTag(strChunkId); optTag.has_value()) {
        if (*optTag > u64Generation) {
            return {false, "文件代际 " + std::to_string(*optTag) + " 更新于待回收代际 " +
                               std::to_string(u64Generation) + "，拒绝删除"};
        }
    }
    try {
        // 先移动到 trash
        //
        // - 超保留期后回收（§4）：立即删会让正在读取的请求失败。
        // - 文件名编码本次删除时间：reclaimTrash 逐文件按年龄判定（§3.9）。
        // - 若只靠目录 mtime，同一代际目录里任何一次移入都会刷新它，长期有 GC 时永不回收。
        const fs::path pathTrash =
            m_config.m_pathRoot / "trash" / std::to_string(u64Generation);
        ensureDir(pathTrash);
        const fs::path pathTarget = pathTrash / trashFileName(strChunkId, wallClockMs());
        std::error_code resEc;
        fs::rename(pathFile, pathTarget, resEc);
        if (resEc) {
            return {false, "移入 trash 失败: " + resEc.message()};
        }
        // rename 后必须同步源目录与目标 trash 目录
        //
        // - 任何目录 fsync 失败都不能报告durable 删除
        // - 否则崩溃后文件可能回到原位而调用方已认为回收完成（迟到旧写入也会绕过 max_gc
        // 重新落回在线目录）。
        syncDir(pathFile.parent_path());
        syncDir(pathTrash);
        removeFile(chunkTagPath(strChunkId));
        // - 标记（chunkTagPath 与块文件同目录）删除后再次同步该目录。
        syncDir(pathFile.parent_path());
        m_upVerifyCache->invalidate(strChunkId);
        return {true, ""};
    } catch (const std::exception &errorException) {
        return {false, errorException.what(), chunkIoErrorCode(errorException)};
    }
}

ChunkRetireOutcome ChunkStore::retireChunkGeneration(
    const std::string &strChunkId, uint64_t u64Generation,
    const std::function<ChunkRetireGrant()> &fnGate, std::string &strReason,
    std::string &strError) {
    strReason.clear();
    strError.clear();
    if (!isHexSha256(strChunkId) || u64Generation == 0) {
        strReason = kChunkRetireReasonStateConflict;
        return ChunkRetireOutcome::kRetry;
    }
    // 整个"复核授权 → 判定 → 移入 trash → 同步 → 删旧标记 → 失效缓存"在同一把按块锁内完成：
    // 文件检查与改名不得分成两个临界区
    //
    // - 否则新写入可在两者之间替换文件。
    // - fnGate 只做短 MetaState 读取（允许块锁→短 MetaState 读取；禁止反向、
    // 禁止在锁内等网络/RPC/哈希）。
    std::lock_guard<std::mutex> lkGuard(chunkLock(strChunkId));
    ChunkRetireGrant grant;
    if (fnGate) {
        grant = fnGate();
    }
    if (!grant.m_bGranted) {
        // - 无授权绝不碰文件：请求者自称 Leader、任务还没 apply、自身不在目标副本集合、
        // max_gc 未推进，都落到这里（可重试，不是"已清理"）。
        strReason = grant.m_strReason.empty() ? kChunkRetireReasonNotApplied
                                              : grant.m_strReason;
        return ChunkRetireOutcome::kRetry;
    }
    const fs::path pathFile = chunkPath(strChunkId);
    ChunkRetireLocalState state;
    state.m_bFileExists = fileExists(pathFile);
    state.m_optTag = readChunkTag(strChunkId);
    state.m_optRecordGeneration = grant.m_optRecordGeneration;
    std::string strDecisionReason;
    const ChunkRetireOutcome eDecision =
        chunkRetireLocalDecision(state, u64Generation, strDecisionReason);
    if (eDecision == ChunkRetireOutcome::kRetry) {
        strReason = strDecisionReason;
        return ChunkRetireOutcome::kRetry;
    }
    if (eDecision == ChunkRetireOutcome::kNewerPreserved) {
        // - 新副本保护：不动文件、不删新标记（保护判据见 chunkRetireLocalDecision）。
        return ChunkRetireOutcome::kNewerPreserved;
    }
    try {
        if (!state.m_bFileExists) {
            // - 上一轮 rename 已完成但目录 fsync 失败时，本轮的"缺失"不等于持久化成功：
            // 必须先补做目录同步，才能确认旧在线副本确实不存在。
            syncDir(pathFile.parent_path());
            // - 在线文件缺失时只确认旧在线副本不存在：不删除更新标记、不动 trash。
            m_upVerifyCache->invalidate(strChunkId);
            return ChunkRetireOutcome::kAlreadyAbsent;
        }
        // 清理顺序：先移入唯一 trash 名 → fsync 原块目录与 trash 目录 →
        // 只删除对应旧标记并fsync 标记目录 → 失效校验缓存 → 才应答
        //
        // - 任何一步失败都不得报告成功：rename 已生效而同步失败时，下一轮会看到缺失并补做同步。
        const fs::path pathTrash =
            m_config.m_pathRoot / "trash" / std::to_string(u64Generation);
        ensureDir(pathTrash);
        const fs::path pathTarget =
            pathTrash / trashFileName(strChunkId, wallClockMs());
        std::error_code resEc;
        fs::rename(pathFile, pathTarget, resEc);
        if (resEc) {
            strError = "移入 trash 失败: " + resEc.message();
            strReason = kChunkRetireReasonIoError;
            return ChunkRetireOutcome::kRetry;
        }
        syncDir(pathFile.parent_path());
        syncDir(pathTrash);
        // - 标记与块文件同目录：删除旧标记后再次同步该目录（同目录合并一次同步，但不
        // 省略目标目录）。只删这一代对应的旧标记，绝不动更新标记或 trash 内容。
        removeFile(chunkTagPath(strChunkId));
        syncDir(pathFile.parent_path());
        m_upVerifyCache->invalidate(strChunkId);
        return ChunkRetireOutcome::kDeleted;
    } catch (const std::exception &errorException) {
        // - syscall/同步失败一律 RETRY，不返回成功布尔：调用方必须保留任务、下一轮重试。
        strError = errorException.what();
        strReason = kChunkRetireReasonIoError;
        return ChunkRetireOutcome::kRetry;
    }
}

void ChunkStore::discardStaging(const std::string &strRequestId) {
    if (!isSafeSegment(strRequestId)) {
        return;  // 非法请求 ID：不做任何删除（避免误删或越界）
    }
    std::error_code resEc;
    fs::remove_all(stagingDir(strRequestId), resEc);
}

uint64_t ChunkStore::reclaimTrash(int nRetentionSeconds) {
    uint64_t u64Removed = 0;
    const fs::path pathTrashRoot = m_config.m_pathRoot / "trash";
    std::error_code resEc;
    if (!fs::exists(pathTrashRoot, resEc)) {
        return 0;
    }
    // 按文件判定年龄（§3.9）：目录 mtime 会被同一代际目录里任意一次移入刷新
    //
    // - 保留期内持续有 GC 时那个目录就永不回收。
    // - 删除时间编码在文件名里（见 deleteChunk/trashFileName）
    // 旧命名（无时间戳）回退到文件mtime。
    const int64_t i64CutoffMs = wallClockMs() - static_cast<int64_t>(nRetentionSeconds) * 1000;
    const auto tpCutoff = fs::file_time_type::clock::now() - std::chrono::seconds(nRetentionSeconds);
    // - 分代目录逐层进入；corrupt/ 是隔离区，不随保留期回收（§3.7），直接跳过。
    std::vector<fs::path> vSubDirs{pathTrashRoot};
    for (size_t i = 0; i < vSubDirs.size(); ++i) {
        std::error_code resIterEc;
        for (const auto &entryDir : fs::directory_iterator(vSubDirs[i], resIterEc)) {
            if (resIterEc) {
                break;
            }
            std::error_code resTypeEc;
            if (entryDir.is_directory(resTypeEc)) {
                if (resTypeEc) {
                    continue;
                }
                // - 只下潜一层：trash/<generation>/；但对 trash/corrupt 不下潜。
                const fs::path pathSub = entryDir.path();
                if (pathSub.filename() == "corrupt") {
                    continue;
                }
                vSubDirs.push_back(pathSub);
                continue;
            }
            if (!entryDir.is_regular_file(resTypeEc) || resTypeEc) {
                continue;
            }
            std::string strChunkId;
            std::optional<int64_t> optDeletedMs;
            const bool bParsed = parseTrashFileName(entryDir.path().filename().string(),
                                                    strChunkId, optDeletedMs);
            if (!bParsed) {
                continue;  // 非本系统的文件：不擅自删除（保守保留）
            }
            // 与并发 deleteChunk 共用按块锁删除"核对代际 + rename"期间不回收同一块的 trash 文件
            //
            // - 避免刚移入就被本轮回收（rename 已完成后才判定时间，
            // 锁保证判定与删除之间不会插入一次新的移入）。
            std::lock_guard<std::mutex> lkGuard(chunkLock(strChunkId));
            bool bExpired = false;
            if (optDeletedMs.has_value()) {
                // - 文件名编码了删除时间：按文件自身年龄判定（§3.9）。这是修复的核心
                // 同一代际目录里任意一次新移入都会刷新目录 mtime，若按目录判定，
                // 只要保留期内持续有 GC，目录就永不回收、空间只增不减。
                // - 用 `<=`：保留期 0 表示"已删除的都可回收"，而删除与回收可能落在同一
                // 毫秒，`<` 会让刚删除的文件判为未到期（本用例即此边界）。同一块的
                // deleteChunk 与本次回收共用按块锁，不会误伤"刚要移入"的文件。
                bExpired = *optDeletedMs <= i64CutoffMs;
            } else {
                // - 旧命名（无时间戳）：回退到文件 mtime（rename 保留原 mtime）。
                std::error_code resTimeEc;
                const auto tpWrite = fs::last_write_time(entryDir.path(), resTimeEc);
                if (resTimeEc) {
                    continue;  // 无法读取时间：保守保留
                }
                bExpired = tpWrite < tpCutoff;
            }
            if (!bExpired) {
                continue;
            }
            std::error_code resRemoveEc;
            if (fs::remove(entryDir.path(), resRemoveEc) && !resRemoveEc) {
                ++u64Removed;
            }
        }
    }
    // - 回收后清空只含分代目录的 trash：空目录本身不占地，但清掉便于运维观测。
    for (const auto &pathDir : vSubDirs) {
        if (pathDir == pathTrashRoot) {
            continue;
        }
        std::error_code resEmptyEc;
        fs::remove(pathDir, resEmptyEc);  // 非空时 remove 失败，无害
    }
    return u64Removed;
}

uint64_t ChunkStore::stagingFileCount() const {
    uint64_t u64Count = 0;
    const fs::path pathStagingRoot = m_config.m_pathRoot / "staging";
    std::error_code resEc;
    if (!fs::exists(pathStagingRoot, resEc)) {
        return 0;
    }
    for (const auto &entryDir : fs::directory_iterator(pathStagingRoot, resEc)) {
        if (resEc) {
            break;
        }
        std::error_code resSubEc;
        for (const auto &entryFile : fs::directory_iterator(entryDir.path(), resSubEc)) {
            if (resSubEc) {
                break;
            }
            if (entryFile.is_regular_file()) {
                ++u64Count;
            }
        }
    }
    return u64Count;
}

uint64_t ChunkStore::stagingBytes() const {
    // - D5：只统计本设施管理的 staging 普通文件，且不吞读取错误（由 collectMetrics 转成
    // null，API 输出 NaN）；chunks/trash/隔离文件与 Raft/RocksDB 一律不算临时数据。
    return directoryBytesStrict(m_config.m_pathRoot / "staging");
}

ChunkStore::LocalChunkPage ChunkStore::scanLocalChunkIdsFrom(
    const std::string &strAfterChunkId, size_t nMax) const {
    // scrub：按 <data_dir>/chunks/<id[0:2]>/<id[2:4]>/ 的分片目录确定性顺序分页枚举本地块 id
    //
    // - 不构造全量列表：一次只打开一个分片目录，页内条数上界为 nMax（默认调用方用 128），内存有界
    // 游标用 chunk_id 字符串，重启可从头。
    LocalChunkPage page;
    const fs::path pathChunks = m_config.m_pathRoot / "chunks";
    std::error_code resRootEc;
    if (!fs::is_directory(pathChunks, resRootEc)) {
        return page;
    }
    // - 分片目录为 2 位十六进制 [00-ff]；上一级 [00-ff]。整体排序即按 chunk_id 字典序。
    auto listShard = [&](const std::string &strLevel1, const std::string &strLevel2) {
        const fs::path pathShard = pathChunks / strLevel1 / strLevel2;
        std::error_code resIterEc;
        for (const auto &entryFile : fs::directory_iterator(pathShard, resIterEc)) {
            if (resIterEc) {
                break;
            }
            std::error_code resTypeEc;
            if (!entryFile.is_regular_file(resTypeEc) || resTypeEc) {
                continue;
            }
            const std::string strName = entryFile.path().filename().string();
            // - 只认 <chunk_id>.chunk：.chunk.gen 标记、临时文件等一律跳过。
            static constexpr std::string_view kStrSuffix = ".chunk";
            if (strName.size() != 64 + kStrSuffix.size() ||
                strName.compare(strName.size() - kStrSuffix.size(), kStrSuffix.size(),
                                kStrSuffix) != 0) {
                continue;
            }
            const std::string strChunkId = strName.substr(0, 64);
            if (!isHexSha256(strChunkId)) {
                continue;
            }
            if (!strAfterChunkId.empty() && strChunkId <= strAfterChunkId) {
                continue;  // 排他续扫游标
            }
            if (page.m_vChunkIds.size() >= nMax) {
                page.m_bTruncated = true;
                return;
            }
            page.m_vChunkIds.push_back(strChunkId);
        }
    };
    for (int nHi = 0; nHi < 256; ++nHi) {
        char szHi[3];
        std::snprintf(szHi, sizeof(szHi), "%02x", nHi);
        for (int nLo = 0; nLo < 256; ++nLo) {
            char szLo[3];
            std::snprintf(szLo, sizeof(szLo), "%02x", nLo);
            listShard(szHi, szLo);
            if (page.m_bTruncated) {
                return page;
            }
        }
    }
    return page;
}

}  // namespace engine
}  // namespace sp
