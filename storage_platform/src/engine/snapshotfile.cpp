/**
 * @file snapshotfile.cpp
 * @brief 快照文件（format 3）的读写与快照文件的保留引用登记表。
 *
 * 约束：
 *   - 布局：magic(8) + format(4) + 边界 32 字节 + CF 位图(1) + 记录数(8) + 记录 + 校验(32)。
 *   - 记录按 CF ID 递增，同 CF 内键严格递增；违反即拒绝，重复键可在常数内存内检出。
 *   - 末尾 32 字节是 SHA-256(头部 + 全部记录)；total_sha256 覆盖含末尾校验的全文。
 *   - 未知 format 与未知 CF 位一律 fail-closed，不按旧版本猜测解释。
 *   - 文件名由边界与摘要前 16 位派生，同内容重发落到同一路径，天然幂等。
 *   - 登记表按路径记账引用与根持有；待删除路径不接受新引用，unlink 在锁外执行。
 */

#include "engine/snapshotfile.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>
#include <stdexcept>
#include <system_error>
#include <utility>

#include "common/crypto.h"
#include "common/fsutil.h"
#include "common/log.h"

namespace sp {
namespace engine {
namespace {

// 逐字节写：短写重试，出错即抛；调用方把异常映射为"导出失败"。
void writeAllFd(int hFd, std::string_view vData) {
    size_t nDone = 0;
    while (nDone < vData.size()) {
        const ssize_t nWrote =
            ::write(hFd, vData.data() + nDone, vData.size() - nDone);
        if (nWrote < 0) {
            if (errno == EINTR) {
                continue;
            }
            throwFsError(errno, "写快照文件失败");
        }
        if (nWrote == 0) {
            throw std::runtime_error("写快照文件短写为 0");
        }
        nDone += static_cast<size_t>(nWrote);
    }
}

std::string encodeU32Be(uint32_t u32Value) {
    std::string strOut(4, '\0');
    for (int nIndex = 3; nIndex >= 0; --nIndex) {
        strOut[static_cast<size_t>(nIndex)] = static_cast<char>(u32Value & 0xFFU);
        u32Value >>= 8U;
    }
    return strOut;
}

std::string encodeU64Be(uint64_t u64Value) {
    std::string strOut(8, '\0');
    for (int nIndex = 7; nIndex >= 0; --nIndex) {
        strOut[static_cast<size_t>(nIndex)] = static_cast<char>(u64Value & 0xFFU);
        u64Value >>= 8U;
    }
    return strOut;
}

uint32_t decodeU32Be(const unsigned char *pData) {
    uint32_t u32Out = 0;
    for (int nIndex = 0; nIndex < 4; ++nIndex) {
        u32Out = (u32Out << 8U) | static_cast<uint32_t>(pData[nIndex]);
    }
    return u32Out;
}

uint64_t decodeU64Be(const unsigned char *pData) {
    uint64_t u64Out = 0;
    for (int nIndex = 0; nIndex < 8; ++nIndex) {
        u64Out = (u64Out << 8U) | static_cast<uint64_t>(pData[nIndex]);
    }
    return u64Out;
}

// 64 位小写十六进制转 32 原始字节；快照内部校验只由本进程产生，长度恒为 64。
std::string hexToRawBytes(const std::string &strHex) {
    std::string strOut(strHex.size() / 2, '\0');
    for (size_t nIndex = 0; nIndex + 1 < strHex.size(); nIndex += 2) {
        const auto nHigh = static_cast<unsigned>(strHex[nIndex]);
        const auto nLow = static_cast<unsigned>(strHex[nIndex + 1]);
        const auto fnNibble = [](unsigned uChar) -> unsigned {
            if (uChar >= '0' && uChar <= '9') {
                return uChar - '0';
            }
            if (uChar >= 'a' && uChar <= 'f') {
                return uChar - 'a' + 10;
            }
            return uChar - 'A' + 10;
        };
        strOut[nIndex / 2] = static_cast<char>((fnNibble(nHigh) << 4U) | fnNibble(nLow));
    }
    return strOut;
}

bool setError(std::string *pstrError, const std::string &strMessage) {
    if (pstrError != nullptr) {
        *pstrError = strMessage;
    }
    return false;
}

}  // namespace

uint8_t snapshotCfIdForName(const std::string &strCf) {
    if (strCf == "meta") {
        return kU8SnapshotCfIdMeta;
    }
    if (strCf == "placement") {
        return kU8SnapshotCfIdPlacement;
    }
    if (strCf == "chunks") {
        return kU8SnapshotCfIdChunks;
    }
    if (strCf == "tasks") {
        return kU8SnapshotCfIdTasks;
    }
    if (strCf == "idempotency") {
        return kU8SnapshotCfIdIdempotency;
    }
    if (strCf == "chunkrefs") {
        return kU8SnapshotCfIdChunkRefs;
    }
    return 0;
}

const char *snapshotCfNameForId(uint8_t u8CfId) {
    switch (u8CfId) {
        case kU8SnapshotCfIdMeta:
            return "meta";
        case kU8SnapshotCfIdPlacement:
            return "placement";
        case kU8SnapshotCfIdChunks:
            return "chunks";
        case kU8SnapshotCfIdTasks:
            return "tasks";
        case kU8SnapshotCfIdIdempotency:
            return "idempotency";
        case kU8SnapshotCfIdChunkRefs:
            return "chunkrefs";
        default:
            return nullptr;
    }
}

fs::path snapshotDirForRoot(const fs::path &pathRoot) { return pathRoot / "snapshots"; }

bool validateSnapshotHeader(const SnapshotFileHeader &header, std::string *pstrError) {
    // 未知 CF 位（bit7..6 保留）置位 → 本二进制不认识该 CF，不得按当前规则解释。
    if ((header.m_u8CfBitmap & static_cast<uint8_t>(~kU8SnapshotKnownCfBitmap)) != 0) {
        return setError(pstrError, "快照头部含未知 CF 位");
    }
    // v3 必须枚举全部六个 CF；缺任一即拒绝，不做"清空该 CF"的兼容。
    if ((header.m_u8CfBitmap & kU8SnapshotRequiredCfBitmap) != kU8SnapshotRequiredCfBitmap) {
        return setError(pstrError, "快照头部缺少必需 CF");
    }
    if (header.m_u64RecordCount > kSnapshotMaxRecords) {
        return setError(pstrError, "快照记录数超上限");
    }
    return true;
}

bool parseSnapshotFileHeader(std::string_view vBody, SnapshotFileHeader *pHeader,
                             std::string *pstrError) {
    if (vBody.size() < kSnapshotHeaderBytes + kSnapshotTrailerBytes) {
        return setError(pstrError, "快照文件过短");
    }
    if (vBody.size() > kSnapshotMaxFileBytes) {
        return setError(pstrError, "快照文件超上限");
    }
    const auto *pRaw = reinterpret_cast<const unsigned char *>(vBody.data());
    if (std::memcmp(pRaw, kSnapshotMagic, kSnapshotMagicBytes) != 0) {
        return setError(pstrError, "快照 magic 不匹配");
    }
    size_t nAt = kSnapshotMagicBytes;
    if (decodeU32Be(pRaw + nAt) != kSnapshotFormat) {
        return setError(pstrError, "快照版本未知（非 format:3）");
    }
    nAt += 4;
    SnapshotFileHeader header;
    header.m_u64SnapshotIndex = decodeU64Be(pRaw + nAt);
    nAt += 8;
    header.m_u64SnapshotTerm = decodeU64Be(pRaw + nAt);
    nAt += 8;
    header.m_u64CommitIndex = decodeU64Be(pRaw + nAt);
    nAt += 8;
    header.m_u64MaxCommandVersion = decodeU64Be(pRaw + nAt);
    nAt += 8;
    header.m_u8CfBitmap = pRaw[nAt];
    nAt += 1;
    header.m_u64RecordCount = decodeU64Be(pRaw + nAt);
    if (!validateSnapshotHeader(header, pstrError)) {
        return false;
    }
    // 记录数乘最小记录 9 字节必须装进正文，防巨大记录数导致的遍历与分配放大。
    const uint64_t u64Remaining =
        static_cast<uint64_t>(vBody.size()) - kSnapshotHeaderBytes - kSnapshotTrailerBytes;
    if (header.m_u64RecordCount > u64Remaining / 9) {
        return setError(pstrError, "快照记录数超过文件可容纳上限（疑似损坏）");
    }
    if (pHeader != nullptr) {
        *pHeader = header;
    }
    return true;
}

bool stageSnapshotFileBytes(const fs::path &pathDir, std::string_view vBody,
                            uint64_t u64ExpectIndex, uint64_t u64ExpectTerm,
                            SnapshotFileDescriptor *pDesc, std::string *pstrError) {
    SnapshotFileHeader header;
    if (!parseSnapshotFileHeader(vBody, &header, pstrError)) {
        return false;
    }
    // 头部边界必须与安装请求一致；不一致一律拒绝，不跳过（§5.6.3）。
    if (u64ExpectIndex != 0 && header.m_u64SnapshotIndex != u64ExpectIndex) {
        return setError(pstrError, "快照头部 index 与安装请求不一致");
    }
    if (header.m_u64SnapshotTerm != u64ExpectTerm && u64ExpectIndex != 0) {
        return setError(pstrError, "快照头部 term 与安装请求不一致");
    }
    // 文件名由边界加内容摘要派生：同内容重发落到同一路径，天然去重且幂等。
    const std::string strSha256 = sha256Hex(vBody);
    const std::string strName = "snapshot-" + std::to_string(header.m_u64SnapshotIndex) + "-" +
                                std::to_string(header.m_u64SnapshotTerm) + "-" +
                                strSha256.substr(0, 16) + ".sp3";
    const fs::path pathFinal = pathDir / strName;
    try {
        ensureDir(pathDir);
        // durableWriteFile 的步骤：临时文件 + fsync + rename + 目录 fsync，正文先落盘。
        durableWriteFile(pathFinal, vBody, 0600);
    } catch (const std::exception &ex) {
        return setError(pstrError, std::string("快照文件落盘失败: ") + ex.what());
    }
    if (pDesc != nullptr) {
        pDesc->m_strPath = pathFinal.string();
        pDesc->m_u64Bytes = vBody.size();
        pDesc->m_strSha256 = strSha256;
        pDesc->m_u64Index = header.m_u64SnapshotIndex;
        pDesc->m_u64Term = header.m_u64SnapshotTerm;
        pDesc->m_u64CommitIndex = header.m_u64CommitIndex;
    }
    return true;
}

bool readSnapshotFileHeaderFromPath(const std::string &strPath, SnapshotFileHeader *pHeader,
                                    std::string *pstrError) {
    const int hFd = ::open(strPath.c_str(), O_RDONLY | O_CLOEXEC);
    if (hFd < 0) {
        return setError(pstrError, "打开快照文件失败");
    }
    struct stat resStat {};
    if (::fstat(hFd, &resStat) != 0 || !S_ISREG(resStat.st_mode)) {
        ::close(hFd);
        return setError(pstrError, "快照文件属性异常");
    }
    const uint64_t u64Bytes = static_cast<uint64_t>(resStat.st_size);
    std::string strHeader(kSnapshotHeaderBytes, '\0');
    size_t nDone = 0;
    while (nDone < strHeader.size()) {
        const ssize_t nRead = ::pread(hFd, strHeader.data() + nDone, strHeader.size() - nDone,
                                      static_cast<off_t>(nDone));
        if (nRead < 0) {
            if (errno == EINTR) {
                continue;
            }
            ::close(hFd);
            return setError(pstrError, "读取快照头部失败");
        }
        if (nRead == 0) {
            break;
        }
        nDone += static_cast<size_t>(nRead);
    }
    ::close(hFd);
    if (nDone != strHeader.size()) {
        return setError(pstrError, "快照文件过短");
    }
    // 只解析头部；记录数上界按完整文件尺寸判定，与按字节解析的路径同规则。
    const auto *pRaw = reinterpret_cast<const unsigned char *>(strHeader.data());
    if (std::memcmp(pRaw, kSnapshotMagic, kSnapshotMagicBytes) != 0) {
        return setError(pstrError, "快照 magic 不匹配");
    }
    if (decodeU32Be(pRaw + kSnapshotMagicBytes) != kSnapshotFormat) {
        return setError(pstrError, "快照版本未知（非 format:3）");
    }
    size_t nAt = kSnapshotMagicBytes + 4;
    SnapshotFileHeader header;
    header.m_u64SnapshotIndex = decodeU64Be(pRaw + nAt);
    nAt += 8;
    header.m_u64SnapshotTerm = decodeU64Be(pRaw + nAt);
    nAt += 8;
    header.m_u64CommitIndex = decodeU64Be(pRaw + nAt);
    nAt += 8;
    header.m_u64MaxCommandVersion = decodeU64Be(pRaw + nAt);
    nAt += 8;
    header.m_u8CfBitmap = pRaw[nAt];
    nAt += 1;
    header.m_u64RecordCount = decodeU64Be(pRaw + nAt);
    if (!validateSnapshotHeader(header, pstrError)) {
        return false;
    }
    if (u64Bytes < kSnapshotHeaderBytes + kSnapshotTrailerBytes) {
        return setError(pstrError, "快照文件过短");
    }
    if (header.m_u64RecordCount >
        (u64Bytes - kSnapshotHeaderBytes - kSnapshotTrailerBytes) / 9) {
        return setError(pstrError, "快照记录数超过文件可容纳上限");
    }
    if (pHeader != nullptr) {
        *pHeader = header;
    }
    return true;
}

// SnapshotFileWriter：写入端。
bool SnapshotFileWriter::writeHeader(const SnapshotFileHeader &header, std::string *pstrError) {
    if (m_bHeaderWritten) {
        return setError(pstrError, "快照头部重复写入");
    }
    if (!validateSnapshotHeader(header, pstrError)) {
        return false;
    }
    std::string strHeader;
    strHeader.reserve(kSnapshotHeaderBytes);
    strHeader.append(kSnapshotMagic, kSnapshotMagicBytes);
    strHeader += encodeU32Be(static_cast<uint32_t>(kSnapshotFormat));
    strHeader += encodeU64Be(header.m_u64SnapshotIndex);
    strHeader += encodeU64Be(header.m_u64SnapshotTerm);
    strHeader += encodeU64Be(header.m_u64CommitIndex);
    strHeader += encodeU64Be(header.m_u64MaxCommandVersion);
    strHeader.push_back(static_cast<char>(header.m_u8CfBitmap));
    strHeader += encodeU64Be(header.m_u64RecordCount);
    writeAllFd(m_hFd, strHeader);
    m_internal.update(strHeader);
    m_total.update(strHeader);
    m_u64Bytes += strHeader.size();
    m_header = header;
    m_bHeaderWritten = true;
    return true;
}

bool SnapshotFileWriter::writeRecord(uint8_t u8CfId, std::string_view vKey,
                                     std::string_view vValue, std::string *pstrError) {
    if (!m_bHeaderWritten || m_bFinished) {
        return setError(pstrError, "快照记录写入顺序非法");
    }
    if (u8CfId == 0 || u8CfId > kU8SnapshotCfIdMax ||
        (m_header.m_u8CfBitmap & static_cast<uint8_t>(1U << (u8CfId - 1U))) == 0) {
        return setError(pstrError, "快照记录 CF ID 未在头部位图声明");
    }
    // CF ID 单调不减、同 CF 内键严格递增；导出按 CF 顺序与键序迭代，天然满足。
    //
    // - 违反即格式异常；重复键因此能在常数内存内被检出。
    // - RocksDB 键非空，上一键为空即视为本 CF的首条记录。
    if (u8CfId < m_u8LastCfId) {
        return setError(pstrError, "快照记录 CF ID 回退");
    }
    if (u8CfId == m_u8LastCfId && !m_strLastKey.empty() &&
        !(m_strLastKey < std::string(vKey))) {
        return setError(pstrError, "快照同 CF 键非严格递增（重复或乱序）");
    }
    if (vKey.size() > kSnapshotMaxRecordKeyBytes) {
        return setError(pstrError, "快照记录键超上限");
    }
    if (vValue.size() > kSnapshotMaxRecordValueBytes) {
        return setError(pstrError, "快照记录值超上限");
    }
    if (m_u64RecordCount >= m_header.m_u64RecordCount) {
        return setError(pstrError, "快照记录数超出头部声明");
    }
    std::string strRecord;
    strRecord.reserve(1 + 4 + vKey.size() + 4 + vValue.size());
    strRecord.push_back(static_cast<char>(u8CfId));
    strRecord += encodeU32Be(static_cast<uint32_t>(vKey.size()));
    strRecord.append(vKey.data(), vKey.size());
    strRecord += encodeU32Be(static_cast<uint32_t>(vValue.size()));
    strRecord.append(vValue.data(), vValue.size());
    writeAllFd(m_hFd, strRecord);
    m_internal.update(strRecord);
    m_total.update(strRecord);
    m_u64Bytes += strRecord.size();
    ++m_u64RecordCount;
    m_u8LastCfId = u8CfId;
    m_strLastKey.assign(vKey.data(), vKey.size());
    return true;
}

bool SnapshotFileWriter::finish(std::string *pstrTotalSha256, uint64_t *pu64TotalBytes,
                                std::string *pstrError) {
    if (!m_bHeaderWritten || m_bFinished) {
        return setError(pstrError, "快照收尾状态非法");
    }
    if (m_u64RecordCount != m_header.m_u64RecordCount) {
        return setError(pstrError, "快照记录数与头部声明不一致");
    }
    // - 末尾内部校验 = SHA-256(头部 + 全部记录) 的 32 原始字节。
    const std::string strTrailer = hexToRawBytes(m_internal.hex());
    if (strTrailer.size() != kSnapshotTrailerBytes) {
        return setError(pstrError, "快照内部校验长度异常");
    }
    writeAllFd(m_hFd, strTrailer);
    m_total.update(strTrailer);
    m_u64Bytes += strTrailer.size();
    m_bFinished = true;
    if (pstrTotalSha256 != nullptr) {
        *pstrTotalSha256 = m_total.hex();
    }
    if (pu64TotalBytes != nullptr) {
        *pu64TotalBytes = m_u64Bytes;
    }
    return true;
}

// - SnapshotFileReader：读取端。

bool SnapshotFileReader::readExact(void *pBuffer, size_t nBytes, std::string *pstrError) {
    if (m_u64Offset + nBytes > m_u64FileBytes) {
        return setError(pstrError, "快照文件读取越界（文件被截断）");
    }
    size_t nDone = 0;
    auto *pOut = static_cast<unsigned char *>(pBuffer);
    while (nDone < nBytes) {
        const ssize_t nRead = ::pread(m_hFd, pOut + nDone, nBytes - nDone,
                                      static_cast<off_t>(m_u64Offset + nDone));
        if (nRead < 0) {
            if (errno == EINTR) {
                continue;
            }
            return setError(pstrError, "读取快照文件失败");
        }
        if (nRead == 0) {
            return setError(pstrError, "快照文件短读（内容被截断）");
        }
        nDone += static_cast<size_t>(nRead);
    }
    m_u64Offset += nBytes;
    return true;
}

bool SnapshotFileReader::readHeader(SnapshotFileHeader *pHeader, std::string *pstrError) {
    if (m_bHeaderRead) {
        return setError(pstrError, "快照头部重复读取");
    }
    if (m_u64FileBytes < kSnapshotHeaderBytes + kSnapshotTrailerBytes) {
        return setError(pstrError, "快照文件过短");
    }
    if (m_u64FileBytes > kSnapshotMaxFileBytes) {
        return setError(pstrError, "快照文件超上限");
    }
    std::string strHeader(kSnapshotHeaderBytes, '\0');
    if (!readExact(strHeader.data(), strHeader.size(), pstrError)) {
        return false;
    }
    const auto *pRaw = reinterpret_cast<const unsigned char *>(strHeader.data());
    if (std::memcmp(pRaw, kSnapshotMagic, kSnapshotMagicBytes) != 0) {
        return setError(pstrError, "快照 magic 不匹配");
    }
    size_t nAt = kSnapshotMagicBytes;
    const uint32_t u32Version = decodeU32Be(pRaw + nAt);
    nAt += 4;
    if (u32Version != kSnapshotFormat) {
        // - 未知 format 一律 fail-closed，不按旧版本猜测解释。
        return setError(pstrError, "快照版本未知（非 format:3）");
    }
    SnapshotFileHeader header;
    header.m_u64SnapshotIndex = decodeU64Be(pRaw + nAt);
    nAt += 8;
    header.m_u64SnapshotTerm = decodeU64Be(pRaw + nAt);
    nAt += 8;
    header.m_u64CommitIndex = decodeU64Be(pRaw + nAt);
    nAt += 8;
    header.m_u64MaxCommandVersion = decodeU64Be(pRaw + nAt);
    nAt += 8;
    header.m_u8CfBitmap = pRaw[nAt];
    nAt += 1;
    header.m_u64RecordCount = decodeU64Be(pRaw + nAt);
    nAt += 8;
    if (nAt != kSnapshotHeaderBytes) {
        return setError(pstrError, "快照头部长度自洽失败");
    }
    if (!validateSnapshotHeader(header, pstrError)) {
        return false;
    }
    // - 溢出与资源上界：每条记录至少 9 字节（cf_id 1 + key_len 4 + value_len 4），
    // 记录数乘 9 必须装进剩余文件；先比大小再相乘，避免溢出。
    const uint64_t u64Remaining = m_u64FileBytes - m_u64Offset - kSnapshotTrailerBytes;
    if (header.m_u64RecordCount > u64Remaining / 9) {
        return setError(pstrError, "快照记录数超过文件可容纳上限（疑似损坏）");
    }
    m_internal.update(strHeader);
    m_total.update(strHeader);
    m_u64RecordCount = header.m_u64RecordCount;
    m_header = header;
    m_bHeaderRead = true;
    if (pHeader != nullptr) {
        *pHeader = header;
    }
    return true;
}

bool SnapshotFileReader::readRecord(uint8_t *pu8CfId, std::string *pstrKey,
                                    std::string *pstrValue, bool *pbHasMore,
                                    std::string *pstrError) {
    if (!m_bHeaderRead || m_bTrailerRead) {
        return setError(pstrError, "快照记录读取顺序非法");
    }
    if (m_u64RecordsRead >= m_u64RecordCount) {
        return setError(pstrError, "快照记录数超出头部声明");
    }
    // - 记录布局（§5.6.3）：cf_id(1) + key_len(4) + key + value_len(4) + value。
    // - 逐段读取，不假设键长与值长相邻；与写入端逐字节对齐。
    std::string strRecord;
    strRecord.reserve(64);
    unsigned char arrHead[5] = {};
    if (!readExact(arrHead, sizeof(arrHead), pstrError)) {
        return false;
    }
    const uint8_t u8CfId = arrHead[0];
    const uint32_t u32KeyLen = decodeU32Be(arrHead + 1);
    if (u8CfId == 0 || u8CfId > kU8SnapshotCfIdMax ||
        (m_header.m_u8CfBitmap & static_cast<uint8_t>(1U << (u8CfId - 1U))) == 0) {
        return setError(pstrError, "快照记录含未知 CF ID");
    }
    if (u32KeyLen == 0 || u32KeyLen > kSnapshotMaxRecordKeyBytes) {
        return setError(pstrError, "快照记录键长非法");
    }
    // - 键必须落在末尾校验区之前；先防下溢，再比较"文件尺寸减校验区"与偏移。
    const uint64_t u64BodyEnd =
        m_u64FileBytes >= kSnapshotTrailerBytes ? m_u64FileBytes - kSnapshotTrailerBytes
                                                    : 0;
    if (m_u64Offset > u64BodyEnd || u32KeyLen > u64BodyEnd - m_u64Offset) {
        return setError(pstrError, "快照记录键长越过文件末尾");
    }
    std::string strKey(u32KeyLen, '\0');
    if (!readExact(strKey.data(), strKey.size(), pstrError)) {
        return false;
    }
    unsigned char arrValueLen[4] = {};
    if (m_u64Offset + sizeof(arrValueLen) > u64BodyEnd ||
        !readExact(arrValueLen, sizeof(arrValueLen), pstrError)) {
        return setError(pstrError, "快照记录值长越过文件末尾");
    }
    const uint32_t u32ValueLen = decodeU32Be(arrValueLen);
    if (u32ValueLen > kSnapshotMaxRecordValueBytes) {
        return setError(pstrError, "快照记录值长非法");
    }
    // - 剩余空间必须容纳值，防声明巨大长度导致巨大分配；且不得越过末尾校验区。
    if (m_u64Offset > u64BodyEnd || u32ValueLen > u64BodyEnd - m_u64Offset) {
        return setError(pstrError, "快照记录值长越过文件末尾");
    }
    std::string strValue(u32ValueLen, '\0');
    if (u32ValueLen > 0 && !readExact(strValue.data(), strValue.size(), pstrError)) {
        return false;
    }
    if (u8CfId < m_u8LastCfId) {
        return setError(pstrError, "快照记录 CF ID 回退");
    }
    if (u8CfId == m_u8LastCfId && !m_strLastKey.empty() && !(m_strLastKey < strKey)) {
        return setError(pstrError, "快照同 CF 键非严格递增（重复或乱序）");
    }
    // - 增量校验：记录的原样字节喂给两条哈希，与写入端逐字节对齐。
    strRecord.append(reinterpret_cast<const char *>(arrHead), sizeof(arrHead));
    strRecord += strKey;
    strRecord.append(reinterpret_cast<const char *>(arrValueLen), sizeof(arrValueLen));
    strRecord += strValue;
    m_internal.update(strRecord);
    m_total.update(strRecord);
    ++m_u64RecordsRead;
    m_u8LastCfId = u8CfId;
    m_strLastKey = strKey;
    if (pu8CfId != nullptr) {
        *pu8CfId = u8CfId;
    }
    if (pstrKey != nullptr) {
        *pstrKey = std::move(strKey);
    }
    if (pstrValue != nullptr) {
        *pstrValue = std::move(strValue);
    }
    if (pbHasMore != nullptr) {
        *pbHasMore = m_u64RecordsRead < m_u64RecordCount;
    }
    return true;
}

bool SnapshotFileReader::finishVerify(const std::string &strExpectedTotalSha256,
                                      std::string *pstrError,
                                      std::string *pstrActualTotalSha256) {
    if (!m_bHeaderRead || m_bTrailerRead) {
        return setError(pstrError, "快照校验状态非法");
    }
    if (m_u64RecordsRead != m_u64RecordCount) {
        return setError(pstrError, "快照记录数未读完即校验");
    }
    // - 末尾内部校验：32 原始字节必须等于 SHA-256(头部 + 全部记录)。
    unsigned char arrTrailer[kSnapshotTrailerBytes] = {};
    if (!readExact(arrTrailer, sizeof(arrTrailer), pstrError)) {
        return false;
    }
    const std::string strInternal = hexToRawBytes(m_internal.hex());
    if (strInternal.size() != kSnapshotTrailerBytes ||
        std::memcmp(strInternal.data(), arrTrailer, sizeof(arrTrailer)) != 0) {
        return setError(pstrError, "快照末尾内部校验不匹配");
    }
    m_total.update(std::string_view(reinterpret_cast<const char *>(arrTrailer),
                                    sizeof(arrTrailer)));
    m_bTrailerRead = true;
    if (m_u64Offset != m_u64FileBytes) {
        return setError(pstrError, "快照文件在末尾校验后仍有剩余字节");
    }
    const std::string strActual = m_total.hex();
    if (pstrActualTotalSha256 != nullptr) {
        *pstrActualTotalSha256 = strActual;
    }
    if (!strExpectedTotalSha256.empty() && strActual != strExpectedTotalSha256) {
        return setError(pstrError, "快照 total_sha256 不匹配");
    }
    return true;
}

// - 快照文件的保留引用登记表。

struct SnapshotFileRegistryImpl {
    struct Entry {
        uint64_t m_u64Refs = 0;
        // - 持久化描述符（current / pending 安装）的根持有数。大于 0 时该路径不进入
        // 待删除状态：删除会毁掉描述符正在引用的文件。
        uint64_t m_u64Roots = 0;
        bool m_bPendingDelete = false;
        // - 已进入锁外回收队列，避免同一路径重复入队。
        bool m_bQueued = false;
        // - 正在锁外 unlink：不得复活、不得再次入队，否则会删掉刚重新产出的文件。
        bool m_bDraining = false;
        // - 回收失败次数与下次允许尝试的时刻；指数退避，任务不丢。
        uint64_t m_u64Attempts = 0;
        int64_t m_i64NextAttemptMs = 0;
    };
    std::mutex m_mtx;
    std::map<std::string, Entry> m_mapEntries;
    // - 锁外回收队列只保存路径；是否待删除、引用数与退避始终以 m_mapEntries 为准。
    // - 否则队列里已复活或已被直接回收的路径会被误删。
    std::deque<std::string> m_dequeQueue;
    // - 测试缝：注入回收失败，生产为空。
    std::function<bool(const std::string &)> m_fnReclaimFault;
};

namespace {

// - 可回收判定（调用方持登记表锁）：待删除、无引用、无根保护、且不在删除中。
bool entryReclaimableLocked(const SnapshotFileRegistryImpl::Entry &entry) {
    return entry.m_bPendingDelete && !entry.m_bDraining && entry.m_u64Refs == 0 &&
           entry.m_u64Roots == 0;
}

// - 第 n 次失败后的退避时长：base × 2^(n-1)，封顶 max。
int64_t reclaimBackoffMs(uint64_t u64Failures) {
    int64_t i64DelayMs = kSnapshotFileReclaimBackoffBaseMs;
    for (uint64_t u64Step = 1;
         u64Step < u64Failures && i64DelayMs < kSnapshotFileReclaimBackoffMaxMs; ++u64Step) {
        i64DelayMs *= 2;
    }
    return std::min(i64DelayMs, kSnapshotFileReclaimBackoffMaxMs);
}

// - 入队（调用方持登记表锁）：只有可回收的路径入队，同一路径只入队一次。
void enqueueReclaimLocked(SnapshotFileRegistryImpl &impl, const std::string &strPath) {
    const auto iter = impl.m_mapEntries.find(strPath);
    if (iter == impl.m_mapEntries.end() || !entryReclaimableLocked(iter->second) ||
        iter->second.m_bQueued) {
        return;
    }
    iter->second.m_bQueued = true;
    impl.m_dequeQueue.push_back(strPath);
}

}  // namespace

SnapshotFileRegistry::SnapshotFileRegistry()
    : m_pImpl(std::make_shared<SnapshotFileRegistryImpl>()) {}

SnapshotFileLease SnapshotFileRegistry::acquire(const std::string &strPath) {
    if (strPath.empty() || m_pImpl == nullptr) {
        return SnapshotFileLease();
    }
    std::lock_guard<std::mutex> lkGuard(m_pImpl->m_mtx);
    SnapshotFileRegistryImpl::Entry &entry = m_pImpl->m_mapEntries[strPath];
    // - 待删除状态优先于新登记：进入删除流程的文件不得被重新取得，
    // 否则 unlink 会删掉新持有者正在读的路径。
    if (entry.m_bPendingDelete) {
        return SnapshotFileLease();
    }
    ++entry.m_u64Refs;
    return SnapshotFileLease(m_pImpl, strPath, false);
}

SnapshotFileLease SnapshotFileRegistry::protectRoot(const std::string &strPath) {
    if (strPath.empty() || m_pImpl == nullptr) {
        return SnapshotFileLease();
    }
    std::lock_guard<std::mutex> lkGuard(m_pImpl->m_mtx);
    SnapshotFileRegistryImpl::Entry &entry = m_pImpl->m_mapEntries[strPath];
    if (entry.m_bPendingDelete) {
        // - 正在锁外删除，或仍有其它引用：不得复活，否则 unlink 会删掉刚重新产出的
        // 同名文件。只有"队列里尚未执行的旧任务"可以借根持有取消。
        if (entry.m_bDraining || entry.m_u64Refs != 0) {
            return SnapshotFileLease();
        }
        entry.m_bPendingDelete = false;
        entry.m_u64Attempts = 0;
        entry.m_i64NextAttemptMs = 0;
    }
    ++entry.m_u64Refs;
    ++entry.m_u64Roots;
    return SnapshotFileLease(m_pImpl, strPath, true);
}

bool SnapshotFileRegistry::discardUnprotected(const std::string &strPath) {
    if (strPath.empty() || m_pImpl == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> lkGuard(m_pImpl->m_mtx);
    SnapshotFileRegistryImpl::Entry &entry = m_pImpl->m_mapEntries[strPath];
    if (entry.m_u64Refs != 0 || entry.m_u64Roots != 0 || entry.m_bDraining) {
        return false;
    }
    entry.m_bPendingDelete = true;
    enqueueReclaimLocked(*m_pImpl, strPath);
    return true;
}

bool SnapshotFileRegistry::referenced(const std::string &strPath) const {
    return refCount(strPath) > 0;
}

uint64_t SnapshotFileRegistry::refCount(const std::string &strPath) const {
    if (m_pImpl == nullptr) {
        return 0;
    }
    std::lock_guard<std::mutex> lkGuard(m_pImpl->m_mtx);
    const auto iter = m_pImpl->m_mapEntries.find(strPath);
    return iter == m_pImpl->m_mapEntries.end() ? 0 : iter->second.m_u64Refs;
}

bool SnapshotFileRegistry::pendingDelete(const std::string &strPath) const {
    if (m_pImpl == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> lkGuard(m_pImpl->m_mtx);
    const auto iter = m_pImpl->m_mapEntries.find(strPath);
    return iter != m_pImpl->m_mapEntries.end() && iter->second.m_bPendingDelete;
}

std::vector<std::string> SnapshotFileRegistry::drainablePaths() const {
    std::vector<std::string> vOut;
    if (m_pImpl == nullptr) {
        return vOut;
    }
    std::lock_guard<std::mutex> lkGuard(m_pImpl->m_mtx);
    for (const auto &[strPath, entry] : m_pImpl->m_mapEntries) {
        if (entry.m_bPendingDelete && entry.m_u64Refs == 0) {
            vOut.push_back(strPath);
        }
    }
    return vOut;
}

SnapshotFileLease::~SnapshotFileLease() {
    if (!m_bReleased) {
        (void)release(false);
    }
}

SnapshotFileLease::SnapshotFileLease(SnapshotFileLease &&other) noexcept
    : m_pRegistry(std::move(other.m_pRegistry)), m_strPath(std::move(other.m_strPath)),
      m_bReleased(other.m_bReleased), m_bRoot(other.m_bRoot) {
    other.m_bReleased = true;
    other.m_bRoot = false;
    other.m_strPath.clear();
}

SnapshotFileLease &SnapshotFileLease::operator=(SnapshotFileLease &&other) noexcept {
    if (this != &other) {
        if (!m_bReleased) {
            (void)release(false);
        }
        m_pRegistry = std::move(other.m_pRegistry);
        m_strPath = std::move(other.m_strPath);
        m_bReleased = other.m_bReleased;
        m_bRoot = other.m_bRoot;
        other.m_bReleased = true;
        other.m_bRoot = false;
        other.m_strPath.clear();
    }
    return *this;
}

bool SnapshotFileLease::release(bool bMarkPendingDelete) {
    if (m_bReleased || m_pRegistry == nullptr || m_strPath.empty()) {
        m_bReleased = true;
        return false;
    }
    m_bReleased = true;
    std::lock_guard<std::mutex> lkGuard(m_pRegistry->m_mtx);
    const auto iter = m_pRegistry->m_mapEntries.find(m_strPath);
    if (iter == m_pRegistry->m_mapEntries.end()) {
        return false;
    }
    SnapshotFileRegistryImpl::Entry &entry = iter->second;
    if (m_bRoot && entry.m_u64Roots > 0) {
        --entry.m_u64Roots;
    }
    if (entry.m_u64Refs > 0) {
        --entry.m_u64Refs;
    }
    // - 待删除的前提是没有根保护：current/pending 描述符仍在保护该路径时，
    // 按路径标记删除会毁掉它正在用的文件（迟到导出产出同名文件的情形）。
    if (bMarkPendingDelete && entry.m_u64Roots == 0) {
        entry.m_bPendingDelete = true;
    }
    enqueueReclaimLocked(*m_pRegistry, m_strPath);
    return entry.m_bPendingDelete && entry.m_u64Refs == 0 && entry.m_u64Roots == 0;
}

bool SnapshotFileLease::reclaim() {
    if (m_pRegistry == nullptr || m_strPath.empty()) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lkGuard(m_pRegistry->m_mtx);
        const auto iter = m_pRegistry->m_mapEntries.find(m_strPath);
        if (iter == m_pRegistry->m_mapEntries.end() || !iter->second.m_bPendingDelete ||
            iter->second.m_u64Refs != 0 || iter->second.m_u64Roots != 0) {
            return false;
        }
    }
    // - unlink 在登记表锁外执行，可能阻塞；期间不会有新引用出现。
    // - acquire 对待删除路径一律拒绝，因此不会有人在这段时间拿到该路径。
    std::error_code resEc;
    const bool bRemoved = fs::remove(m_strPath, resEc);
    if (!bRemoved || resEc) {
        return false;  // 保留待删除记账，留待退避重试
    }
    std::lock_guard<std::mutex> lkGuard(m_pRegistry->m_mtx);
    m_pRegistry->m_mapEntries.erase(m_strPath);
    return true;
}

uint64_t SnapshotFileRegistry::drainReclaimQueue(int64_t i64NowMs) {
    if (m_pImpl == nullptr) {
        return 0;
    }
    // - 阶段一（锁内）：挑出已到期且可回收的路径，并占住"正在删除"状态。
    // - 占住后既不能复活也不能再入队，判定与 unlink 之间不会插入新引用。
    std::vector<std::string> vDue;
    {
        std::lock_guard<std::mutex> lkGuard(m_pImpl->m_mtx);
        for (const std::string &strPath : m_pImpl->m_dequeQueue) {
            const auto iter = m_pImpl->m_mapEntries.find(strPath);
            if (iter == m_pImpl->m_mapEntries.end() || !entryReclaimableLocked(iter->second)) {
                continue;
            }
            if (iter->second.m_i64NextAttemptMs > i64NowMs) {
                continue;  // 退避中：本轮不重试
            }
            iter->second.m_bDraining = true;
            vDue.push_back(strPath);
        }
    }
    // - 阶段二（锁外）：unlink 可能阻塞，绝不持登记表锁；调用方也不得持 Raft 锁。
    uint64_t u64Removed = 0;
    for (const std::string &strPath : vDue) {
        bool bInjectedFailure = false;
        {
            std::lock_guard<std::mutex> lkGuard(m_pImpl->m_mtx);
            if (m_pImpl->m_fnReclaimFault) {
                bInjectedFailure = m_pImpl->m_fnReclaimFault(strPath);
            }
        }
        bool bGone = false;
        if (!bInjectedFailure) {
            std::error_code resRemoveEc;
            (void)fs::remove(strPath, resRemoveEc);
            std::error_code resExistEc;
            bGone = !fs::exists(strPath, resExistEc);  // 已不存在也视为回收完成（幂等）
        }
        std::lock_guard<std::mutex> lkGuard(m_pImpl->m_mtx);
        const auto iter = m_pImpl->m_mapEntries.find(strPath);
        if (iter == m_pImpl->m_mapEntries.end()) {
            continue;
        }
        SnapshotFileRegistryImpl::Entry &entry = iter->second;
        entry.m_bDraining = false;
        if (bGone) {
            m_pImpl->m_mapEntries.erase(iter);
            ++u64Removed;
            continue;
        }
        // - 失败（EBUSY、权限、瞬时 IO）：保留待删除记账与队列条目，
        // 按退避推迟下一次尝试。
        ++entry.m_u64Attempts;
        entry.m_i64NextAttemptMs = i64NowMs + reclaimBackoffMs(entry.m_u64Attempts);
        logWarn("engine.snapshot_file_reclaim_failed",
                {{"path", strPath},
                 {"attempts", entry.m_u64Attempts},
                 {"backoff_ms", reclaimBackoffMs(entry.m_u64Attempts)},
                 {"injected", bInjectedFailure},
                 {"queued", m_pImpl->m_dequeQueue.size()}});
    }
    // - 阶段三（锁内）：整理队列。已删除、已复活或记账已消失的条目出队，
    // 其余（失败待重试）保留。
    {
        std::lock_guard<std::mutex> lkGuard(m_pImpl->m_mtx);
        for (auto iter = m_pImpl->m_dequeQueue.begin(); iter != m_pImpl->m_dequeQueue.end();) {
            const auto mapIter = m_pImpl->m_mapEntries.find(*iter);
            if (mapIter == m_pImpl->m_mapEntries.end() || !mapIter->second.m_bPendingDelete) {
                if (mapIter != m_pImpl->m_mapEntries.end()) {
                    mapIter->second.m_bQueued = false;
                }
                iter = m_pImpl->m_dequeQueue.erase(iter);
                continue;
            }
            ++iter;
        }
    }
    return u64Removed;
}

size_t SnapshotFileRegistry::reclaimQueueSize() const {
    if (m_pImpl == nullptr) {
        return 0;
    }
    std::lock_guard<std::mutex> lkGuard(m_pImpl->m_mtx);
    return m_pImpl->m_dequeQueue.size();
}

uint64_t SnapshotFileRegistry::reclaimAttempts(const std::string &strPath) const {
    if (m_pImpl == nullptr) {
        return 0;
    }
    std::lock_guard<std::mutex> lkGuard(m_pImpl->m_mtx);
    const auto iter = m_pImpl->m_mapEntries.find(strPath);
    return iter == m_pImpl->m_mapEntries.end() ? 0 : iter->second.m_u64Attempts;
}

int64_t SnapshotFileRegistry::reclaimNextAttemptMs(const std::string &strPath) const {
    if (m_pImpl == nullptr) {
        return 0;
    }
    std::lock_guard<std::mutex> lkGuard(m_pImpl->m_mtx);
    const auto iter = m_pImpl->m_mapEntries.find(strPath);
    return iter == m_pImpl->m_mapEntries.end() ? 0 : iter->second.m_i64NextAttemptMs;
}

void SnapshotFileRegistry::setReclaimFaultHookForTest(
    std::function<bool(const std::string &)> fnFault) {
    if (m_pImpl == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lkGuard(m_pImpl->m_mtx);
    m_pImpl->m_fnReclaimFault = std::move(fnFault);
}

uint64_t removeUnreferencedSnapshotFiles(const fs::path &pathDir,
                                         const std::vector<std::string> &vReferencedPaths) {
    std::error_code resEc;
    if (!fs::is_directory(pathDir, resEc)) {
        return 0;
    }
    uint64_t u64Removed = 0;
    for (const auto &entry : fs::directory_iterator(pathDir, resEc)) {
        if (resEc) {
            break;
        }
        if (!entry.is_regular_file(resEc)) {
            continue;
        }
        const std::string strPath = entry.path().string();
        bool bReferenced = false;
        for (const std::string &strRef : vReferencedPaths) {
            if (!strRef.empty() && strRef == strPath) {
                bReferenced = true;
                break;
            }
        }
        if (bReferenced) {
            continue;
        }
        std::error_code resRemoveEc;
        if (fs::remove(entry.path(), resRemoveEc) && !resRemoveEc) {
            ++u64Removed;
        }
    }
    if (u64Removed > 0) {
        logInfo("engine.snapshot_orphans_removed",
                {{"dir", pathDir.string()}, {"count", u64Removed}});
    }
    return u64Removed;
}

}  // namespace engine
}  // namespace sp
