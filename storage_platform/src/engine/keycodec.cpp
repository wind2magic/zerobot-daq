/**
 * @file keycodec.cpp
 * @brief RocksDB 键的编解码：长度前缀段、定长大端整数与各族键的构造函数。
 *
 * 约束：
 *   - 段编码为 "<十进制长度>:<原始字节>"，长度无前导 0；段内 '/' 不转义但不得裸出现。
 *   - 索引类整数用定长大端编码，字典序等于数值序；变长十进制会打乱扫描顺序。
 *   - 解码逐段推进，只接受规范编码，并用字段重建键做逐字节复核，不符即失败。
 *   - 键布局属于磁盘格式，改动需同步快照与迁移路径。
 */

#include "engine/keycodec.h"

#include "common/crypto.h"

namespace sp {
namespace engine {

std::string encodeSegment(const std::string &strValue) {
    return std::to_string(strValue.size()) + ":" + strValue;
}

std::optional<std::string> decodeSegment(const std::string &strSegment) {
    const size_t nColon = strSegment.find(':');
    if (nColon == std::string::npos || nColon == 0) {
        return std::nullopt;
    }
    const std::string strLen = strSegment.substr(0, nColon);
    // 长度段最多 10 位十进制，覆盖 size_t 的十进制位数；含非数字即形状异常。
    if (strLen.size() > 10 ||
        strLen.find_first_not_of("0123456789") != std::string::npos) {
        return std::nullopt;
    }
    const std::string strBytes = strSegment.substr(nColon + 1);
    if (strBytes.size() != static_cast<size_t>(std::stoul(strLen))) {
        return std::nullopt;
    }
    return strBytes;
}

// 按偏移解码键的匿名辅助：逐段推进游标，只在协议规定的位置消费字面量分隔符。
namespace {

// 读一个长度前缀段 '<len>:<bytes>'，成功时游标推进到段后。
//
// - 声明的字节数必须能在剩余键内读出，否则失败。
// - 长度前缀必须是单个 "0"或无前导 0的规范十进制。
// - encodeSegment 从不产生前导 0，出现前导 0 说明键不是由本编解码器写出。
bool readSegmentAt(std::string_view vKey, size_t &nAt, std::string &strOut) {
    const size_t nColon = vKey.find(':', nAt);
    if (nColon == std::string_view::npos) {
        return false;
    }
    const std::string_view vLen = vKey.substr(nAt, nColon - nAt);
    if (vLen.empty() || vLen.size() > 10) {
        return false;
    }
    if (vLen.size() > 1 && vLen.front() == '0') {
        return false;
    }
    size_t nLen = 0;
    for (const char chByte : vLen) {
        if (chByte < '0' || chByte > '9') {
            return false;
        }
        nLen = nLen * 10 + static_cast<size_t>(chByte - '0');
    }
    const size_t nStart = nColon + 1;
    if (nLen > vKey.size() - nStart) {
        return false;
    }
    strOut.assign(vKey.data() + nStart, nLen);
    nAt = nStart + nLen;
    return true;
}

// - 在游标处精确匹配一个字面量：长度与内容都要一致，匹配成功才推进游标。
bool expectLiteralAt(std::string_view vKey, size_t &nAt, std::string_view vLiteral) {
    if (nAt > vKey.size() || vLiteral.size() > vKey.size() - nAt) {
        return false;
    }
    if (vKey.substr(nAt, vLiteral.size()) != vLiteral) {
        return false;
    }
    nAt += vLiteral.size();
    return true;
}

// - 读固定 nBytes 字节的大端无符号整数；字节不足即失败，不按剩余长度是否整除推断。
bool readBigEndianAt(std::string_view vKey, size_t &nAt, size_t nBytes, uint64_t &u64Out) {
    if (nAt > vKey.size() || nBytes > vKey.size() - nAt) {
        return false;
    }
    uint64_t u64Value = 0;
    for (size_t nIndex = 0; nIndex < nBytes; ++nIndex) {
        u64Value = (u64Value << 8U) | static_cast<uint8_t>(vKey[nAt + nIndex]);
    }
    nAt += nBytes;
    u64Out = u64Value;
    return true;
}

}  // namespace

bool decodeObjectChunkKey(std::string_view vKey, std::string &strObjectId, uint32_t &u32Index) {
    size_t nAt = 0;
    uint64_t u64Index = 0;
    if (!expectLiteralAt(vKey, nAt, kPrefixObject)) {
        return false;
    }
    if (!readSegmentAt(vKey, nAt, strObjectId)) {
        return false;
    }
    if (!expectLiteralAt(vKey, nAt, kSepChunk)) {
        return false;
    }
    if (!readBigEndianAt(vKey, nAt, 4, u64Index)) {
        return false;
    }
    if (nAt != vKey.size()) {
        return false;  // 多余后缀：键不是恰好以 be32 结尾。
    }
    u32Index = static_cast<uint32_t>(u64Index);
    return true;
}

bool decodePackageVersionKey(std::string_view vKey, std::string &strPackageId,
                             uint64_t &u64Version) {
    size_t nAt = 0;
    if (!expectLiteralAt(vKey, nAt, kPrefixPackage)) {
        return false;
    }
    if (!readSegmentAt(vKey, nAt, strPackageId)) {
        return false;
    }
    if (!expectLiteralAt(vKey, nAt, kSepVersion)) {
        return false;
    }
    if (!readBigEndianAt(vKey, nAt, 8, u64Version)) {
        return false;
    }
    return nAt == vKey.size();
}

bool decodeAnnotationEpisodeKey(std::string_view vKey, std::string &strProjectId,
                                std::string &strPackageId, uint64_t &u64EpisodeIndex) {
    size_t nAt = 0;
    if (!expectLiteralAt(vKey, nAt, kPrefixAnnotationEpisode)) {
        return false;
    }
    if (!readSegmentAt(vKey, nAt, strProjectId)) {
        return false;
    }
    if (!expectLiteralAt(vKey, nAt, "/")) {
        return false;
    }
    if (!readSegmentAt(vKey, nAt, strPackageId)) {
        return false;
    }
    if (!expectLiteralAt(vKey, nAt, "/")) {
        return false;
    }
    if (!readBigEndianAt(vKey, nAt, 8, u64EpisodeIndex)) {
        return false;
    }
    return nAt == vKey.size();
}

bool decodeAnnotationReviewKey(std::string_view vKey, std::string &strProjectId,
                               std::string &strPackageId, uint64_t &u64EpisodeIndex,
                               uint64_t &u64ReviewSeq) {
    size_t nAt = 0;
    if (!expectLiteralAt(vKey, nAt, kPrefixAnnotationReview)) {
        return false;
    }
    if (!readSegmentAt(vKey, nAt, strProjectId)) {
        return false;
    }
    if (!expectLiteralAt(vKey, nAt, "/")) {
        return false;
    }
    if (!readSegmentAt(vKey, nAt, strPackageId)) {
        return false;
    }
    if (!expectLiteralAt(vKey, nAt, "/")) {
        return false;
    }
    // - review 的两段整数各占 8 字节，中间一个 '/'；不以"后缀可整除 8"判定合法。
    if (!readBigEndianAt(vKey, nAt, 8, u64EpisodeIndex)) {
        return false;
    }
    if (!expectLiteralAt(vKey, nAt, "/")) {
        return false;
    }
    if (!readBigEndianAt(vKey, nAt, 8, u64ReviewSeq)) {
        return false;
    }
    return nAt == vKey.size();
}

KeyLayoutVerdict checkKeyLayout(std::string_view vKey) {
    std::string strFirst;
    std::string strSecond;
    uint64_t u64First = 0;
    uint64_t u64Second = 0;
    // - 族判定只认固定族标记（object/<seg>/chunk/、package/<seg>/version/）或固定前缀。
    // - 用"含某个子串"之类的模糊包含，会把普通记录键误算进数值键族。
    if (isObjectChunkKeyFamily(vKey)) {
        uint32_t u32Index = 0;
        const bool bOk = decodeObjectChunkKey(vKey, strFirst, u32Index) &&
                         std::string_view(keyObjectChunk(strFirst, u32Index)) == vKey;
        return bOk ? KeyLayoutVerdict::kObjectChunkOk : KeyLayoutVerdict::kObjectChunkBad;
    }
    if (decodeObjectKey(vKey, strFirst)) {
        return KeyLayoutVerdict::kPlainRecord;
    }
    if (isPackageVersionKeyFamily(vKey)) {
        const bool bOk = decodePackageVersionKey(vKey, strFirst, u64First) &&
                         std::string_view(keyPackageVersion(strFirst, u64First)) == vKey;
        return bOk ? KeyLayoutVerdict::kPackageVersionOk : KeyLayoutVerdict::kPackageVersionBad;
    }
    if (decodePackageMetaKey(vKey, strFirst)) {
        return KeyLayoutVerdict::kPlainRecord;
    }
    if (vKey.rfind(kPrefixAnnotationEpisode, 0) == 0) {
        const bool bOk = decodeAnnotationEpisodeKey(vKey, strFirst, strSecond, u64First) &&
                         std::string_view(keyAnnotationEpisode(strFirst, strSecond, u64First)) ==
                             vKey;
        return bOk ? KeyLayoutVerdict::kAnnotationEpisodeOk
                   : KeyLayoutVerdict::kAnnotationEpisodeBad;
    }
    if (vKey.rfind(kPrefixAnnotationReview, 0) == 0) {
        const bool bOk =
            decodeAnnotationReviewKey(vKey, strFirst, strSecond, u64First, u64Second) &&
            std::string_view(keyAnnotationReview(strFirst, strSecond, u64First, u64Second)) == vKey;
        return bOk ? KeyLayoutVerdict::kAnnotationReviewOk : KeyLayoutVerdict::kAnnotationReviewBad;
    }
    return KeyLayoutVerdict::kOther;
}

bool decodeNumericKeyFamilyPrefix(std::string_view vKey, NumericKeyPrefix *pPrefix) {
    NumericKeyPrefix prefix;
    size_t nAt = 0;
    if (expectLiteralAt(vKey, nAt, kPrefixObject)) {
        if (!readSegmentAt(vKey, nAt, prefix.m_strFirst) ||
            !expectLiteralAt(vKey, nAt, kSepChunk)) {
            return false;  // 与 object/<seg>/chunk/ 不符；普通对象键走 decodeObjectKey
        }
        prefix.m_eFamily = NumericKeyFamily::kObjectChunk;
        *pPrefix = prefix;
        return true;
    }
    nAt = 0;
    if (expectLiteralAt(vKey, nAt, kPrefixPackage)) {
        if (!readSegmentAt(vKey, nAt, prefix.m_strFirst) ||
            !expectLiteralAt(vKey, nAt, kSepVersion)) {
            return false;
        }
        prefix.m_eFamily = NumericKeyFamily::kPackageVersion;
        *pPrefix = prefix;
        return true;
    }
    nAt = 0;
    if (expectLiteralAt(vKey, nAt, kPrefixAnnotationEpisode)) {
        if (!readSegmentAt(vKey, nAt, prefix.m_strFirst) ||
            !expectLiteralAt(vKey, nAt, "/") ||
            !readSegmentAt(vKey, nAt, prefix.m_strSecond) ||
            !expectLiteralAt(vKey, nAt, "/")) {
            return false;
        }
        prefix.m_eFamily = NumericKeyFamily::kAnnotationEpisode;
        *pPrefix = prefix;
        return true;
    }
    nAt = 0;
    if (expectLiteralAt(vKey, nAt, kPrefixAnnotationReview)) {
        if (!readSegmentAt(vKey, nAt, prefix.m_strFirst) ||
            !expectLiteralAt(vKey, nAt, "/") ||
            !readSegmentAt(vKey, nAt, prefix.m_strSecond) ||
            !expectLiteralAt(vKey, nAt, "/")) {
            return false;
        }
        prefix.m_eFamily = NumericKeyFamily::kAnnotationReview;
        *pPrefix = prefix;
        return true;
    }
    return false;
}

bool decodeObjectKey(std::string_view vKey, std::string &strObjectId) {
    size_t nAt = 0;
    if (!expectLiteralAt(vKey, nAt, kPrefixObject)) {
        return false;
    }
    if (!readSegmentAt(vKey, nAt, strObjectId)) {
        return false;
    }
    return nAt == vKey.size();
}

bool decodePackageMetaKey(std::string_view vKey, std::string &strPackageId) {
    size_t nAt = 0;
    if (!expectLiteralAt(vKey, nAt, kPrefixPackage)) {
        return false;
    }
    if (!readSegmentAt(vKey, nAt, strPackageId)) {
        return false;
    }
    if (!expectLiteralAt(vKey, nAt, kSepPackageMeta)) {
        return false;
    }
    return nAt == vKey.size();
}

bool isObjectChunkKeyFamily(std::string_view vKey) {
    size_t nAt = 0;
    std::string strObjectId;
    if (!expectLiteralAt(vKey, nAt, kPrefixObject)) {
        return false;
    }
    if (!readSegmentAt(vKey, nAt, strObjectId)) {
        return false;
    }
    return expectLiteralAt(vKey, nAt, kSepChunk);
}

bool isPackageVersionKeyFamily(std::string_view vKey) {
    size_t nAt = 0;
    std::string strPackageId;
    if (!expectLiteralAt(vKey, nAt, kPrefixPackage)) {
        return false;
    }
    if (!readSegmentAt(vKey, nAt, strPackageId)) {
        return false;
    }
    return expectLiteralAt(vKey, nAt, kSepVersion);
}

std::string encodeUint32(uint32_t u32Value) {
    std::string strOut(4, '\0');
    for (int nIndex = 3; nIndex >= 0; --nIndex) {
        strOut[static_cast<size_t>(nIndex)] = static_cast<char>(u32Value & 0xFF);
        u32Value >>= 8;
    }
    return strOut;
}

std::string encodeUint64(uint64_t u64Value) {
    std::string strOut(8, '\0');
    for (int nIndex = 7; nIndex >= 0; --nIndex) {
        strOut[static_cast<size_t>(nIndex)] = static_cast<char>(u64Value & 0xFF);
        u64Value >>= 8;
    }
    return strOut;
}

std::optional<uint32_t> decodeUint32(const std::string &strValue) {
    if (strValue.size() < 4) {
        return std::nullopt;
    }
    uint32_t u32Out = 0;
    for (size_t nIndex = 0; nIndex < 4; ++nIndex) {
        u32Out = (u32Out << 8) | static_cast<uint8_t>(strValue[nIndex]);
    }
    return u32Out;
}

std::optional<uint64_t> decodeUint64(const std::string &strValue) {
    if (strValue.size() < 8) {
        return std::nullopt;
    }
    uint64_t u64Out = 0;
    for (size_t nIndex = 0; nIndex < 8; ++nIndex) {
        u64Out = (u64Out << 8) | static_cast<uint8_t>(strValue[nIndex]);
    }
    return u64Out;
}

std::string keyNode(const std::string &strNodeId) {
    return std::string(kPrefixNode) + encodeSegment(strNodeId);
}

std::string keyPlacementGroup(uint32_t u32PgId) {
    return std::string(kPrefixPg) + encodeUint32(u32PgId);
}

std::string keyObject(const std::string &strObjectId) {
    return std::string(kPrefixObject) + encodeSegment(strObjectId);
}

std::string keyObjectChunk(const std::string &strObjectId, uint32_t u32Index) {
    return keyObjectChunkPrefix(strObjectId) + encodeUint32(u32Index);
}

std::string keyObjectChunkPrefix(const std::string &strObjectId) {
    return keyObject(strObjectId) + "/chunk/";
}

std::string keyChunk(const std::string &strChunkId) {
    return std::string(kPrefixChunk) + encodeSegment(strChunkId);
}

// 跨节点 GC 的逐代任务键chunkgc_pending/<chunk_id>/<be64 generation>。
//
// - 代际用 encodeUint64（8 字节大端）：字典序等于数值序，按块前缀扫描即按代际升序。
// - 十进制串会把 10 排在 9 前面，回填游标与多代处理顺序随之错乱。
std::string keyChunkGcPending(const std::string &strChunkId, uint64_t u64Generation) {
    return std::string(kPrefixChunkGcPending) + strChunkId + "/" + encodeUint64(u64Generation);
}

std::string keyChunkGcPendingPrefix(const std::string &strChunkId) {
    // - 结尾带 '/'：chunkgc_pending/<id>/ 不会误配到以该 id 为前缀的更长的 chunk_id。
    return std::string(kPrefixChunkGcPending) + strChunkId + "/";
}

bool decodeChunkGcPendingKey(std::string_view vKey, std::string &strChunkId,
                             uint64_t &u64Generation) {
    size_t nAt = 0;
    if (!expectLiteralAt(vKey, nAt, kPrefixChunkGcPending)) {
        return false;
    }
    // - chunk_id 是裸段，读到下一个 '/' 为止；形状按 64 位十六进制校验。
    // - 只验长度会把坏键当成任务，让回填或完成命令对着不存在的块算摘要。
    const size_t nSlash = vKey.find('/', nAt);
    if (nSlash == std::string_view::npos) {
        return false;
    }
    std::string strParsedId(vKey.substr(nAt, nSlash - nAt));
    if (!isHexSha256(strParsedId)) {
        return false;
    }
    nAt = nSlash;
    if (!expectLiteralAt(vKey, nAt, "/")) {
        return false;
    }
    uint64_t u64ParsedGeneration = 0;
    if (!readBigEndianAt(vKey, nAt, 8, u64ParsedGeneration)) {
        return false;
    }
    if (nAt != vKey.size()) {
        return false;  // 多余后缀：键不是恰好以 be64 结尾。
    }
    // - 规范重编码复核：截断、非大端或形状不符的键一律拒绝，不按剩余长度猜。
    if (keyChunkGcPending(strParsedId, u64ParsedGeneration) != vKey) {
        return false;
    }
    strChunkId = strParsedId;
    u64Generation = u64ParsedGeneration;
    return true;
}

bool decodeChunkGcTombstoneKey(std::string_view vKey, std::string &strChunkId) {
    constexpr std::string_view vPrefix = kPrefixChunkGc;
    if (vKey.size() <= vPrefix.size()) {
        return false;
    }
    if (vKey.compare(0, vPrefix.size(), vPrefix) != 0) {
        return false;
    }
    std::string strParsedId(vKey.substr(vPrefix.size()));
    if (!isHexSha256(strParsedId)) {
        return false;
    }
    // - keyChunkGc 由 metastate 内部持有，同族键不对外暴露；这里按同一布局复核，
    // 效果等价于"规范重编码后逐字节一致"。
    if (std::string(kPrefixChunkGc) + strParsedId != vKey) {
        return false;
    }
    strChunkId = strParsedId;
    return true;
}

std::string keyChunkGcDisposed(const std::string &strChunkId) {
    return std::string(kPrefixChunkGcDisposed) + strChunkId;
}

bool decodeChunkGcDisposedKey(std::string_view vKey, std::string &strChunkId) {
    constexpr std::string_view vPrefix = kPrefixChunkGcDisposed;
    if (vKey.size() <= vPrefix.size() ||
        vKey.compare(0, vPrefix.size(), vPrefix) != 0) {
        return false;
    }
    std::string strParsedId(vKey.substr(vPrefix.size()));
    if (!isHexSha256(strParsedId)) {
        return false;
    }
    // - 规范重编码复核：多余后缀或截断的键一律拒绝，不按剩余字节数猜。
    if (keyChunkGcDisposed(strParsedId) != vKey) {
        return false;
    }
    strChunkId = strParsedId;
    return true;
}

// 反向索引（独立 chunkrefs CF）chunkref/<seg(chunk_id)>/<kind>/<seg(owner)>/<be32 index>。
//
// - chunk_id 与 owner 用 encodeSegment（变长，段内不含裸 '/'），index 用 be32。
// - 按块前缀（或块加 owner 前缀）扫描即按 index 升序枚举引用。
// - 同键重写与重放幂等。
std::string keyChunkRefPrefix(const std::string &strChunkId) {
    return std::string(kPrefixChunkRef) + encodeSegment(strChunkId) + "/";
}

std::string keyChunkRefObject(const std::string &strChunkId, const std::string &strObjectId,
                              uint32_t u32Index) {
    return std::string(kPrefixChunkRef) + encodeSegment(strChunkId) + "/" +
           encodeSegment(kChunkRefOwnerObject) + "/" + encodeSegment(strObjectId) + "/" +
           encodeUint32(u32Index);
}

std::string keyChunkRefObjectOwnerPrefix(const std::string &strChunkId,
                                         const std::string &strObjectId) {
    return std::string(kPrefixChunkRef) + encodeSegment(strChunkId) + "/" +
           encodeSegment(kChunkRefOwnerObject) + "/" + encodeSegment(strObjectId) + "/";
}

std::string keyChunkRefSession(const std::string &strChunkId, const std::string &strProjectId,
                               const std::string &strUploadId, uint32_t u32Index) {
    // - 会话分片的 owner 带 project 维度（双段，与 keyUploadSession 一致）。
    // - 否则跨项目的同名 upload_id 会命中同一索引键。
    return std::string(kPrefixChunkRef) + encodeSegment(strChunkId) + "/" +
           encodeSegment(kChunkRefOwnerSession) + "/" + encodeSegment(strProjectId) + "/" +
           encodeSegment(strUploadId) + "/" + encodeUint32(u32Index);
}

std::string keyChunkRefSessionPrefix(const std::string &strChunkId, const std::string &strProjectId,
                                     const std::string &strUploadId) {
    return std::string(kPrefixChunkRef) + encodeSegment(strChunkId) + "/" +
           encodeSegment(kChunkRefOwnerSession) + "/" + encodeSegment(strProjectId) + "/" +
           encodeSegment(strUploadId) + "/";
}

// 反向索引键的结构化解码：按协议逐段解析，再用字段重建规范键逐字节复核。
//
// - 只认 §5.3的两种 owner 布局；未知 kind 直接失败，不猜测。
// - 多余后缀、非规范长度前缀、会话 owner 少一段都返回 false。
// - 坏索引键必须被诊断并保留，不能当成"无引用"。
bool decodeChunkRefKey(std::string_view vKey, ChunkRefKeyParts &parts) {
    size_t nAt = 0;
    std::string strKind;
    uint64_t u64Index = 0;
    ChunkRefKeyParts parsed;
    if (!expectLiteralAt(vKey, nAt, kPrefixChunkRef)) {
        return false;
    }
    if (!readSegmentAt(vKey, nAt, parsed.m_strChunkId)) {
        return false;
    }
    if (!expectLiteralAt(vKey, nAt, "/") || !readSegmentAt(vKey, nAt, strKind)) {
        return false;
    }
    parsed.m_strOwnerKind = strKind;
    if (strKind == kChunkRefOwnerObject) {
        if (!expectLiteralAt(vKey, nAt, "/") || !readSegmentAt(vKey, nAt, parsed.m_strObjectId)) {
            return false;
        }
    } else if (strKind == kChunkRefOwnerSession) {
        if (!expectLiteralAt(vKey, nAt, "/") || !readSegmentAt(vKey, nAt, parsed.m_strProjectId) ||
            !expectLiteralAt(vKey, nAt, "/") || !readSegmentAt(vKey, nAt, parsed.m_strUploadId)) {
            return false;
        }
    } else {
        return false;  // 未知 owner 类型：不是本 schema 的键，不猜
    }
    if (!expectLiteralAt(vKey, nAt, "/") || !readBigEndianAt(vKey, nAt, 4, u64Index)) {
        return false;
    }
    if (nAt != vKey.size()) {
        return false;  // 多余后缀：键不是恰好以 be32 结尾。
    }
    parsed.m_u32Index = static_cast<uint32_t>(u64Index);
    // - 规范编码复核：长度前缀必须是最短十进制（"09:" 这类写法拒绝），
    // 由字段重建的键必须与磁盘上的键逐字节相同。
    std::string strCanonical;
    if (strKind == kChunkRefOwnerObject) {
        strCanonical = keyChunkRefObject(parsed.m_strChunkId, parsed.m_strObjectId,
                                         parsed.m_u32Index);
    } else {
        strCanonical = keyChunkRefSession(parsed.m_strChunkId, parsed.m_strProjectId,
                                          parsed.m_strUploadId, parsed.m_u32Index);
    }
    if (strCanonical != vKey) {
        return false;
    }
    parts = parsed;
    return true;
}

// - 索引维护功能标记：meta CF 的 feature/chunkref_index。
// - 键序与 kPrefixFeature 一致；值由 metastate 编解码（{"enabled":…,"backfill_complete":…}）。
std::string keyChunkRefIndexFeature() {
    return std::string(kPrefixFeature) + "chunkref_index";
}

// - 新索引 schema 与回填代次标记（§4.1）：与 v1 标记同族同 CF，但用独立键。
// - v1 的 backfill_complete 由旧审计置位，不能作为新 schema 的完整性证明（§3.2）。
std::string keyChunkRefIndexV2Feature() {
    return std::string(kPrefixFeature) + "chunkref_index_v2";
}

// - safe_blob_gc 复制功能标记（§3.1 第 3 条）：与索引标记同族同 CF，键序按 feature/ 归并。
// - 值由 metastate 编解码（{"enabled":bool}）。
std::string keySafeBlobGcFeature() {
    return std::string(kPrefixFeature) + "safe_blob_gc";
}

// - conversion_cancel_resolution 复制功能标记（§3.1 第 3 条）：同族同 CF、同前缀。
// - 键名与 op 名一起构成复制规格；值由 metastate 编解码（{"enabled":bool}）。
std::string keyConversionCancelResolutionFeature() {
    return std::string(kPrefixFeature) + "conversion_cancel_resolution";
}

// 跨节点 GC 协议的复制功能标记（meta CF / feature/chunk_gc_v2）。
//
// - 与 4 条 cv=3 命令一起构成复制规格。
// - 标记为 true 后，所有删除或覆盖旧墓碑的 apply 路径必须先在同一批保留 pending
// 任务（MetaState::appendChunkGcPendingRetention）。
std::string keyChunkGcV2Feature() {
    return std::string(kPrefixFeature) + "chunk_gc_v2";
}

// admin_result_v1 复制功能标记（§9 第 8 条）：同族同 CF、同前缀。
//
// - 键名与命令名一起构成"确定性失败也落盘首结果"这一复制规格。
// - 值由 metastate 编解码：{"enabled":bool,"activated_at_ms":N,"prior_failures_recorded":bool}。
std::string keyAdminResultFeature() {
    return std::string(kPrefixFeature) + "admin_result_v1";
}

// - resumable_upload_assembly 复制功能标记（§6.1）：同族同 CF、同前缀。
// - 键名与启用命令名一起构成"装配可恢复且有期限"的复制规格；值由 metastate 编解码。
std::string keyResumableUploadAssemblyFeature() {
    return std::string(kPrefixFeature) + "resumable_upload_assembly";
}

// credential_order_v1 复制功能标记（§7.1）：同族同 CF、同前缀键缺失即未启用。
//
// - 键名与两条启用命令名一起构成"撤销按 Raft 顺序裁决"这一复制规格。
// - 标记为 true 后：凭据创建路径由 apply 补顺序索引，鉴权入口改用顺序判定，
// 撤销写入revoked_through_index。
// - 值形态 {"enabled":bool}，由引擎侧编解码。
std::string keyCredentialOrderFeature() {
    return std::string(kPrefixFeature) + "credential_order_v1";
}

std::string keyPackageVersion(const std::string &strPackageId, uint64_t u64Version) {
    return keyPackageVersionPrefix(strPackageId) + "/version/" + encodeUint64(u64Version);
}

std::string keyPackageVersionPrefix(const std::string &strPackageId) {
    return std::string(kPrefixPackage) + encodeSegment(strPackageId);
}

std::string keyPackageMeta(const std::string &strPackageId) {
    return std::string(kPrefixPackage) + encodeSegment(strPackageId) + kSepPackageMeta;
}

std::string keyProject(const std::string &strProjectId) {
    return std::string(kPrefixProject) + encodeSegment(strProjectId);
}

std::string keyConversionPrefix() { return std::string(kPrefixTask) + "conv/"; }

std::string keyConversion(const std::string &strTaskId) {
    return keyConversionPrefix() + encodeSegment(strTaskId);
}

std::string keyToken(const std::string &strDigest) {
    return std::string(kPrefixToken) + encodeSegment(strDigest);
}

// - 账号与会话键。user/id/、user/name/、user/project/ 在首段后分叉。
// - 字面量段保证各前缀扫描互不重叠（encodeSegment 带长度前缀，段内无裸 '/'）。
std::string keyUser(const std::string &strUserId) {
    return std::string(kPrefixUser) + "id/" + encodeSegment(strUserId);
}

std::string keyUserName(const std::string &strUsernameNormalized) {
    return std::string(kPrefixUser) + "name/" + encodeSegment(strUsernameNormalized);
}

std::string keyUserProject(const std::string &strUserId, const std::string &strProjectId) {
    return keyUserProjectPrefix(strUserId) + encodeSegment(strProjectId);
}

std::string keyUserProjectPrefix(const std::string &strUserId) {
    return std::string(kPrefixUser) + "project/" + encodeSegment(strUserId) + "/";
}

std::string keyWebSession(const std::string &strDigest) {
    return std::string(kPrefixWebSession) + encodeSegment(strDigest);
}

std::string keyLoginAttempt(const std::string &strDimension, const std::string &strSubject) {
    return std::string(kPrefixLoginAttempt) + encodeSegment(strDimension) + "/" +
           encodeSegment(strSubject);
}

// - 时间标注键（§4.4）：各段用长度前缀，前缀扫描按项目隔离。
// - episode_index 用大端定长编码，字典序等于数值序。
std::string keyAnnotationWorkspace(const std::string &strProjectId,
                                   const std::string &strPackageId) {
    return std::string(kPrefixAnnotationWorkspace) + encodeSegment(strProjectId) + "/" +
           encodeSegment(strPackageId);
}

std::string keyAnnotationLabels(const std::string &strProjectId) {
    return std::string(kPrefixAnnotationLabels) + encodeSegment(strProjectId);
}

std::string keyAnnotationEpisodePrefix(const std::string &strProjectId) {
    return std::string(kPrefixAnnotationEpisode) + encodeSegment(strProjectId) + "/";
}

std::string keyAnnotationEpisodePackagePrefix(const std::string &strProjectId,
                                              const std::string &strPackageId) {
    return keyAnnotationEpisodePrefix(strProjectId) + encodeSegment(strPackageId) + "/";
}

std::string keyAnnotationEpisode(const std::string &strProjectId,
                                 const std::string &strPackageId, uint64_t u64EpisodeIndex) {
    return keyAnnotationEpisodePackagePrefix(strProjectId, strPackageId) +
           encodeUint64(u64EpisodeIndex);
}

std::string keyAnnotationReviewPrefix(const std::string &strProjectId,
                                      const std::string &strPackageId,
                                      uint64_t u64EpisodeIndex) {
    return std::string(kPrefixAnnotationReview) + encodeSegment(strProjectId) + "/" +
           encodeSegment(strPackageId) + "/" + encodeUint64(u64EpisodeIndex) + "/";
}

std::string keyAnnotationReview(const std::string &strProjectId, const std::string &strPackageId,
                                uint64_t u64EpisodeIndex, uint64_t u64ReviewSeq) {
    return keyAnnotationReviewPrefix(strProjectId, strPackageId, u64EpisodeIndex) +
           encodeUint64(u64ReviewSeq);
}

std::string keyIdempotency(const std::string &strTenant, const std::string &strKey) {
    return keyIdempotencyPrefix(strTenant) + "/" + encodeSegment(strKey);
}

std::string keyIdempotencyPrefix(const std::string &strTenant) {
    return std::string(kPrefixIdempotency) + encodeSegment(strTenant);
}

std::string keyTask(const std::string &strTaskId) {
    return std::string(kPrefixTask) + encodeSegment(strTaskId);
}

// - 二级索引，值为空串。前缀后紧跟 encodeSegment，段内 '/' 被长度前缀转义。
// - 因此扫描某项目前缀不会跨到别的项目（与 keyIdempotency、keyUserProject 同理）。
std::string keyPkgIndexPrefix(const std::string &strProjectId) {
    return std::string(kPrefixPkgIdx) + encodeSegment(strProjectId) + "/";
}

std::string keyPkgIndex(const std::string &strProjectId, const std::string &strPackageId) {
    return keyPkgIndexPrefix(strProjectId) + encodeSegment(strPackageId);
}

std::string keyConvIndexPrefix(const std::string &strProjectId) {
    return std::string(kPrefixConvIdx) + encodeSegment(strProjectId) + "/";
}

std::string keyConvIndex(const std::string &strProjectId, const std::string &strTaskId) {
    return keyConvIndexPrefix(strProjectId) + encodeSegment(strTaskId);
}

std::string keyMaxCommandVersion() {
    return std::string(kPrefixState) + "max_command_version";
}

// 管理命令层键族。变长段一律用 encodeSegment，段内 '/' 被长度前缀转义。
//
// - "adminop/"与 "admin_audit/"没有既有的 "admin"前缀。
// - "token-revoke-water/"第 6 字节是 '-'，keyToken 前缀 "token/"第 6 字节是 '/'。
// - "user-session-revoke-water/"第 5 字节是 '-'，kPrefixUser "user/"第 5 字节是 '/'。
// - 四个前缀首字节即分叉：listTokens()（前缀 "token/"）与用户扫描不会误命中水位键。
std::string keyAdminOp(const std::string &strAdminOpId) {
    return std::string(kPrefixAdminOp) + encodeSegment(strAdminOpId);
}

std::string keyAdminAudit(const std::string &strAdminOpId) {
    return std::string(kPrefixAdminAudit) + encodeSegment(strAdminOpId);
}

std::string keyAdminAuditConflict(const std::string &strAdminOpId,
                                  const std::string &strFingerprint) {
    return std::string(kPrefixAdminAuditConflict) + encodeSegment(strAdminOpId) + "/" +
           encodeSegment(strFingerprint);
}

std::string keyAdminReclaimSummary(const std::string &strKind, uint64_t u64ApplyIndex) {
    // - 定宽索引：字符串键序等于数值序，便于按 Raft 索引顺序核对回收留痕。
    std::string strIndex = std::to_string(u64ApplyIndex);
    if (strIndex.size() < 20) {
        strIndex.insert(0, 20 - strIndex.size(), '0');
    }
    return std::string(kPrefixAdminReclaim) + strKind + "/" + strIndex;
}

std::string keyTokenRevokeWater(const std::string &strProjectId) {
    return std::string(kPrefixTokenRevokeWater) + encodeSegment(strProjectId);
}

std::string keyUserSessionRevokeWater(const std::string &strUserId) {
    return std::string(kPrefixUserSessionRevokeWater) + encodeSegment(strUserId);
}

}  // namespace engine
}  // namespace sp
