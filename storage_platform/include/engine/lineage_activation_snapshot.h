#pragma once

/**
 * @file lineage_activation_snapshot.h
 * @brief P4 2B1a：从**本地 opt-in format:2** 快照正文里，以有界只读解析取出激活成对键
 *        （`lineage/activation/v1` 与 `state/max_command_version`）的原始字节（header-only，无生产调用者）。
 *
 * 目的：在“这条快照就是本地 MetaState 在给定边界捕获”的**假设**下，把两键的字节抽出来交给
 * B3.1/B3.3 做形状自洽判定。本文件**不**做完整恢复校验，**不**证明 provenance、授权或跨库一致，
 * **不**信任任何远端字节：调用方必须先确认快照来自**本地稳定的 MetaState 捕获**且边界匹配，
 * 远端收到的字节永远不能据此获得信任。没有生产消费者，也不写盘、不联网、无时钟。
 *
 * 只接受**纯 JSON 的 format:2** 快照（`src/engine/metastate_snapshot.cpp:219+` 的
 * `{"commit_index":U,"term":U,"format":2,"data":{cf:[{"k":b64url,"v":b64url}]}}`）。旧格式（无
 * `format`）与未来格式一律拒绝。除严格 JSON 与有限形状外，本解析器**不**对其他 CF 的载荷做任何
 * 背书。
 */

#include <cstddef>
#include <cstdint>
#include <exception>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>

#include "common/crypto.h"      // base64UrlEncode/base64UrlDecode（canonical 复核）
#include "common/jsonutil.h"    // parseJsonStrict / Json
#include "engine/keycodec.h"    // keyMaxCommandVersion()
#include "engine/lineage_activation_pair.h"  // classify / PairVerdict / RawKey
#include "engine/lineage_cv13.h"  // withinContainerDepth 等有界预解析
#include "engine/snapshotfile.h"  // SnapshotFileDescriptor / SnapshotFileReader / cf id

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace sp {
namespace engine {
namespace lineage_activation_snapshot {

/** @brief 快照正文的原始字节上限（与 opt-in inline 快照规模一致）。 */
inline constexpr std::size_t kMaxInlineSnapshotBytes = 8 * 1024 * 1024;

/** @brief 有界预解析的容器深度上限（快照仅几层，留余量防递归放大）。 */
inline constexpr int kMaxSnapshotContainerDepth = 12;

/**
 * @brief format:3 文件扫描的**显式文件工作量预算**（字节）。本地一次性 fixture 快照规模远小于此；
 *        超出即拒绝，避免对任意大文件做无界扫描/复制。
 */
inline constexpr std::uint64_t kMaxFilePairScanBytes = 32 * 1024 * 1024;
/** @brief 扫描时的记录条数上限（同样只是防御性上界；触发即拒绝）。 */
inline constexpr std::uint64_t kMaxFilePairScanRecords = 1 * 1024 * 1024;

/** @brief 取出的一对原始字节（自有副本，无悬挂视图）。 */
struct InlinePair {
    std::string m_strProof;
    std::string m_strWatermark;
};

namespace detail {

/** 激活证据键的**字面量**（与 metastate.cpp 的本地常量一致；此处不引入内部头）。 */
inline constexpr char kKeyActivationV1[] = "lineage/activation/v1";

/**
 * @brief 无符号整数读取：只接受 JSON 无符号整数（`-0`/浮点/字符串都不是）。
 * @note vendored 词法器对任何前导 `-` 都生成有符号类型，故负数/`-0` 自然被拒。
 */
inline bool readUnsigned(const Json &jsValue, uint64_t *pOut) {
    if (!jsValue.is_number_unsigned()) {
        return false;
    }
    *pOut = jsValue.get<uint64_t>();
    return true;
}

/** @brief 严格封闭键集合：对象元素个数精确且所需键都在（用于 meta 数组元素）。 */
inline bool hasExactKeys(const Json &jsObject, std::initializer_list<const char *> vKnown) {
    if (!jsObject.is_object() || jsObject.size() != vKnown.size()) {
        return false;
    }
    for (const char *szKey : vKnown) {
        if (!jsObject.contains(szKey)) {
            return false;
        }
    }
    return true;
}

/**
 * @brief 解码一个 base64url 文本并**要求规范**：再编码必须逐字节等于输入。
 *
 * @note `base64UrlDecode` 本身不拒绝非规范的尾位/填充；这里用“解码后再编码相等”排除别名
 *       （例如把若干输入解成同一字节串）。空串视为合法（对应空字节），由上层决定是否接受。
 */
inline bool decodeCanonicalBase64Url(std::string_view vText, std::string *pOut) {
    std::string strDecoded;
    if (!base64UrlDecode(vText, strDecoded)) {
        return false;
    }
    if (base64UrlEncode(strDecoded) != vText) {
        return false;  // 非规范编码（别名/填充等）
    }
    *pOut = std::move(strDecoded);
    return true;
}

}  // namespace detail

/**
 * @brief 有界只读解析本地 format:2 快照，取出激活成对键的原始字节。
 *
 * 逐项满足才返回，任一不满足即 `std::nullopt`（不抛异常、不做部分结果、不信任远端字节）：
 * 1. 非空；原始字节 ≤ `kMaxInlineSnapshotBytes`；不含裸 NUL；容器深度 ≤ 上限（均在解析前）。
 * 2. `parseJsonStrict` 成功；顶层含 `format`（**无符号整数**且恰为 2）、`commit_index`、
 *    `term`（均无符号整数），且 `commit_index == u64Index`、`term == u64Term`；`u64Index/u64Term`
 *    必须非零（期望坐标有效）。`data` 为对象，`data.meta` 为数组。
 * 3. 遍历 `data.meta`：每项是封闭 `{k,v}` 且都是字符串；键必须是非空的**规范** base64url。
 *    按解码后的键判重；只解码和验证两个目标键的值，不校验其它值的编码。
 * 4. 恰好命中 `lineage/activation/v1` 与 `keyMaxCommandVersion()` 各一次；两者都必须在。
 *    先按**编码尺寸**做预算（proof ≤128 KiB、watermark ≤256），解码后在**原始字节**上再核对上限
 *    （避免超限分配）。
 * 5. 水位原始字节必须精确等于规范 `{"max_command_version":13}`；成对形状用 B3.1 `classify`
 *    校验为 `kActivationPairShapeValid`（**仅形状自洽**，非权威）。
 *
 * @param vBody   本地 format:2 快照正文字节（调用方保证其来自本地稳定 MetaState 捕获）。
 * @param u64Index 期望提交索引（须与正文 `commit_index` 精确相等且非零）。
 * @param u64Term  期望任期（须与正文 `term` 精确相等且非零）。
 * @return 两键的原始字节；不满足即 `std::nullopt`。
 */
inline std::optional<InlinePair> inspectInlinePair(std::string_view vBody, uint64_t u64Index,
                                                   uint64_t u64Term) try {
    // 期望坐标必须非零（未知坐标不能与未知相等）。
    if (u64Index == 0 || u64Term == 0) {
        return std::nullopt;
    }
    // 1) 解析前的原始字节上限 / 裸 NUL / 深度（只做有界线性扫描，不分配）。
    if (vBody.empty() || vBody.size() > kMaxInlineSnapshotBytes) {
        return std::nullopt;
    }
    if (vBody.find('\0') != std::string_view::npos) {
        return std::nullopt;
    }
    if (!lineage_cv13::detail::withinContainerDepth(vBody, kMaxSnapshotContainerDepth)) {
        return std::nullopt;
    }
    const Json jsRoot = parseJsonStrict(vBody, "inline snapshot");
    // 2) 顶层：format==2（无符号）、commit_index/term 精确等于非零期望；data.meta 为数组。
    if (!jsRoot.is_object() || !jsRoot.contains("format") ||
        !jsRoot.contains("commit_index") || !jsRoot.contains("term") ||
        !jsRoot.contains("data")) {
        return std::nullopt;
    }
    uint64_t u64Format = 0;
    uint64_t u64CommitIndex = 0;
    uint64_t u64TermValue = 0;
    if (!detail::readUnsigned(jsRoot.at("format"), &u64Format) || u64Format != 2 ||
        !detail::readUnsigned(jsRoot.at("commit_index"), &u64CommitIndex) ||
        u64CommitIndex != u64Index ||
        !detail::readUnsigned(jsRoot.at("term"), &u64TermValue) || u64TermValue != u64Term) {
        return std::nullopt;
    }
    const Json &jsData = jsRoot.at("data");
    if (!jsData.is_object() || !jsData.contains("meta") || !jsData.at("meta").is_array()) {
        return std::nullopt;
    }
    const Json &jsMeta = jsData.at("meta");
    const std::string strWatermarkKey = keyMaxCommandVersion();
    bool bHaveProof = false;
    bool bHaveWatermark = false;
    std::string strProof;
    std::string strWatermark;
    // 3) 逐项：封闭 {k,v}、都是字符串，按规范解码的非空键判重。
    std::unordered_set<std::string> setSeenKeys;
    setSeenKeys.reserve(jsMeta.size());
    for (const Json &jsEntry : jsMeta) {
        if (!detail::hasExactKeys(jsEntry, {"k", "v"})) {
            return std::nullopt;
        }
        const Json &jsKey = jsEntry.at("k");
        const Json &jsValue = jsEntry.at("v");
        if (!jsKey.is_string() || !jsValue.is_string()) {
            return std::nullopt;
        }
        std::string strDecodedKey;
        if (!detail::decodeCanonicalBase64Url(jsKey.get_ref<const std::string &>(),
                                              &strDecodedKey)) {
            return std::nullopt;
        }
        if (strDecodedKey.empty() || !setSeenKeys.insert(strDecodedKey).second) {
            return std::nullopt;  // 重复键：整份拒绝（不区分是否相关）
        }
        // 只关心两枚目标键；其余键仅做严格形状校验，不解析其载荷。
        const bool bProofKey = (strDecodedKey == detail::kKeyActivationV1);
        const bool bWatermarkKey = (strDecodedKey == strWatermarkKey);
        if (!bProofKey && !bWatermarkKey) {
            continue;
        }
        const std::string &strEncodedValue = jsValue.get_ref<const std::string &>();
        // 规范 base64url 无填充；用原始预算推得精确编码长度上限。
        const std::size_t nMaxRaw = bProofKey ? lineage_activation_pair::detail::kMaxProofBytes
                                             : lineage_activation_pair::detail::kMaxWatermarkBytes;
        if (strEncodedValue.size() > (nMaxRaw * 4 + 2) / 3) {
            return std::nullopt;
        }
        std::string strDecodedValue;
        if (!detail::decodeCanonicalBase64Url(strEncodedValue, &strDecodedValue)) {
            return std::nullopt;
        }
        // 4b) 解码后再按原始字节上限核对（避免超限分配）。
        if (strDecodedValue.size() > nMaxRaw) {
            return std::nullopt;
        }
        if (bProofKey) {
            if (bHaveProof) return std::nullopt;  // 同名重复已由键判重覆盖，这里再防御
            bHaveProof = true;
            strProof = std::move(strDecodedValue);
        } else {
            if (bHaveWatermark) return std::nullopt;
            bHaveWatermark = true;
            strWatermark = std::move(strDecodedValue);
        }
    }
    if (!bHaveProof || !bHaveWatermark) {
        return std::nullopt;
    }
    // 5) 水位原始字节必须精确为规范 13；成对形状用 B3.1 校验为“仅形状自洽”。
    const std::string strExpectedWatermark = canonicalJson(
        {{"max_command_version", lineage_cv13::kActivationCommandVersion}});
    if (strWatermark != strExpectedWatermark) {
        return std::nullopt;
    }
    const lineage_activation_pair::PairVerdict verdict = lineage_activation_pair::classify(
        lineage_activation_pair::RawKey{lineage_activation_pair::KeyReadState::kPresent,
                                        std::string_view(strProof)},
        lineage_activation_pair::RawKey{lineage_activation_pair::KeyReadState::kPresent,
                                        std::string_view(strWatermark)});
    if (verdict != lineage_activation_pair::PairVerdict::kActivationPairShapeValid) {
        return std::nullopt;
    }
    InlinePair pair;
    pair.m_strProof = std::move(strProof);
    pair.m_strWatermark = std::move(strWatermark);
    return pair;
} catch (const std::exception &) {
    return std::nullopt;
}

/**
 * @brief 从**已暂存的本地不可变 format:3 快照文件**只读扫描出激活成对键（`SnapshotFileReader`）。
 *
 * 用途：调用方持有一个 fixture 自有的、已落盘的 format:3 文件描述符（路径/边界/大小/total_sha256
 * 均已知）；本函数以**只读 fd** 流式读取并核对，把两枚目标键的原始字节取出，交给既有 B3.1/B3.3
 * 做形状判定。它**不**做 provenance、授权、恢复或任何可调用的运行期接线；也**不**信任远端字节：
 * 调用方必须先确认文件是本地稳定暂存、且其描述符来自本地可信导出。
 *
 * 严格性（任一不满足即 `std::nullopt`，不返回部分数据、异常也 fail closed）：
 * - 描述符：路径非空、`m_u64Bytes` 正且 ≤ 扫描预算、`m_strSha256` 是 64 位小写十六进制、
 *   `m_u64Index`/`m_u64Term`/`m_u64CommitIndex` 均正；本 slice 要求 `commit == boundary`
 *   （`m_u64CommitIndex == m_u64Index`）。
 * - 打开：只读 + close-on-exec（平台支持时再加 `O_NOFOLLOW`）；`fstat` 必须是普通文件且大小精确
 *   等于描述符字节数。
 * - 流式读取：`readHeader` 后要求头部 `snapshot_index/term` == 描述符、`commit_index` == boundary、
 *   `max_command_version` == 13（与本地 MetaState 导出一致性；仅作附加一致性核对）。
 * - 逐记录：只关心 meta CF（`snapshotCfIdForName("meta")`）；命中两枚目标键时**先按编码前上限**
 *   检查当前记录值大小、再复制（reader 已对单条记录做有界分配）。目标键重复即拒绝。
 * - 收尾：`finishVerify` 必须对 `desc.m_strSha256` 通过（内部/末尾/整体 SHA 全对）。
 * - 结果：两键都在；水位原始字节精确为规范 13；proof 的 `entry_index` 落在边界内且成对形状自洽
 *   （B3.3 `inspect` 的 `kActivationPairShapeValid`，**仅形状**，无权威）。
 *
 * @note `SnapshotFileReader` 会为**当前记录**做有界分配（受 `kSnapshotMaxRecordKey/ValueBytes`
 *       约束）；本函数在其上再叠加描述符字节预算与记录数上限。其他 CF 的载荷不做任何背书。
 *
 * @param desc 已暂存的本地不可变 format:3 文件描述符。
 * @return 两枚目标键的原始字节；任何错误/异常均 `std::nullopt`。
 */
inline std::optional<InlinePair> inspectFilePair(const SnapshotFileDescriptor &desc) try {
    // 1) 描述符形状（不触碰文件）。
    if (desc.m_strPath.empty() || desc.m_strPath.find('\0') != std::string::npos ||
        desc.m_u64Bytes == 0 ||
        desc.m_u64Bytes > kMaxFilePairScanBytes) {
        return std::nullopt;
    }
    if (desc.m_u64Index == 0 || desc.m_u64Term == 0 || desc.m_u64CommitIndex == 0 ||
        desc.m_u64CommitIndex != desc.m_u64Index) {
        return std::nullopt;  // 本 slice：commit 必须等于边界
    }
    if (desc.m_strSha256.size() != 64 ||
        desc.m_strSha256.find_first_not_of("0123456789abcdef") != std::string::npos) {
        return std::nullopt;
    }
    // 2) 只读打开 + close-on-exec（尽量不跟随最终符号链接）+ fstat 精确普通文件。
    // 拒绝非普通文件之前也不能在 FIFO 的 open 上等待。
    int nOpenFlags = O_RDONLY | O_CLOEXEC | O_NONBLOCK;
#ifdef O_NOFOLLOW
    nOpenFlags |= O_NOFOLLOW;
#endif
    const int hFd = ::open(desc.m_strPath.c_str(), nOpenFlags);
    if (hFd < 0) {
        return std::nullopt;
    }
    struct FdGuard {
        int m_hFd;
        ~FdGuard() {
            if (m_hFd >= 0) {
                ::close(m_hFd);
            }
        }
    } guardFd{hFd};
    struct stat resStat {};
    if (::fstat(hFd, &resStat) != 0 || !S_ISREG(resStat.st_mode)) {
        return std::nullopt;
    }
    if (resStat.st_size < 0 ||
        static_cast<std::uint64_t>(resStat.st_size) != desc.m_u64Bytes) {
        return std::nullopt;  // 大小必须精确匹配
    }
    // 3) 流式读取：头部一致性 + 记录预算。
    SnapshotFileReader reader(hFd, desc.m_u64Bytes);
    SnapshotFileHeader header;
    std::string strError;
    if (!reader.readHeader(&header, &strError)) {
        return std::nullopt;
    }
    if (header.m_u64SnapshotIndex != desc.m_u64Index ||
        header.m_u64SnapshotTerm != desc.m_u64Term ||
        header.m_u64CommitIndex != desc.m_u64CommitIndex ||
        header.m_u64MaxCommandVersion != lineage_cv13::kActivationCommandVersion) {
        return std::nullopt;  // 头部边界/提交/命令版本一致性（附加核对）
    }
    if (header.m_u64RecordCount == 0 ||
        header.m_u64RecordCount > kMaxFilePairScanRecords) {
        return std::nullopt;  // 空快照不可能含两键；记录数防御上界
    }
    // meta CF 的字面量名（与 metastate.cpp 的 kCfMeta 一致；不引入 metastate.h）。
    const std::uint8_t u8MetaCfId = snapshotCfIdForName("meta");
    if (u8MetaCfId == 0) {
        return std::nullopt;  // 未知 meta CF：拒绝
    }
    const std::string strWatermarkKey = keyMaxCommandVersion();
    bool bHaveProof = false;
    bool bHaveWatermark = false;
    std::string strProof;
    std::string strWatermark;
    bool bHasMore = false;
    std::uint64_t u64Records = 0;
    do {
        if (++u64Records > kMaxFilePairScanRecords) {
            return std::nullopt;  // 实际记录数超上界
        }
        std::uint8_t u8CfId = 0;
        std::string strKey;
        std::string strValue;
        if (!reader.readRecord(&u8CfId, &strKey, &strValue, &bHasMore, &strError)) {
            return std::nullopt;
        }
        if (u8CfId != u8MetaCfId) {
            continue;  // 仅 meta CF；其他 CF 只被 reader 的严格框架校验，不做背书
        }
        const bool bProofKey = (strKey == detail::kKeyActivationV1);
        const bool bWatermarkKey = (strKey == strWatermarkKey);
        if (!bProofKey && !bWatermarkKey) {
            continue;
        }
        const std::size_t nMaxRaw = (bProofKey
                                         ? lineage_activation_pair::detail::kMaxProofBytes
                                         : lineage_activation_pair::detail::kMaxWatermarkBytes);
        if (strValue.size() > nMaxRaw) {
            return std::nullopt;  // 按当前记录值上限先判再复制
        }
        if (bProofKey) {
            if (bHaveProof) return std::nullopt;  // 目标键重复
            bHaveProof = true;
            strProof = std::move(strValue);
        } else {
            if (bHaveWatermark) return std::nullopt;
            bHaveWatermark = true;
            strWatermark = std::move(strValue);
        }
    } while (bHasMore);
    if (!bHaveProof || !bHaveWatermark) {
        return std::nullopt;
    }
    // 4) 收尾校验：整体 total_sha256 必须与描述符一致。
    if (!reader.finishVerify(desc.m_strSha256, &strError)) {
        return std::nullopt;
    }
    // 5) 水位必须精确为规范 13；proof entry_index 在边界内；成对形状自洽（仅形状）。
    if (strWatermark != canonicalJson(
                            {{"max_command_version", lineage_cv13::kActivationCommandVersion}})) {
        return std::nullopt;
    }
    const lineage_activation_pair::PairInspection pairInspection = lineage_activation_pair::inspect(
        lineage_activation_pair::RawKey{lineage_activation_pair::KeyReadState::kPresent,
                                        std::string_view(strProof)},
        lineage_activation_pair::RawKey{lineage_activation_pair::KeyReadState::kPresent,
                                        std::string_view(strWatermark)});
    if (pairInspection.m_eVerdict !=
            lineage_activation_pair::PairVerdict::kActivationPairShapeValid ||
        !pairInspection.m_optRecord.has_value() ||
        pairInspection.m_optRecord->m_u64EntryIndex > desc.m_u64Index) {
        return std::nullopt;  // 形状不自洽或证明条目越过边界
    }
    InlinePair pair;
    pair.m_strProof = std::move(strProof);
    pair.m_strWatermark = std::move(strWatermark);
    return pair;
} catch (const std::exception &) {
    return std::nullopt;
} catch (...) {
    return std::nullopt;
}

// ---- P4 2B2a：入站快照的激活类分类（纯只读；不做接收/授权/安装）----
//
// 用途：未来**scoped installer** 在接收侧先判断「这份快照是旧格式(无激活)、还是携带激活、还是
// 无效/不可用」。分类结果只描述**形状/内部一致性**：`kLegacy`/`kActivationPresent` 是后续 installer
// 继续处理的**必要非充分**条件，二者都仍需在安装时按各自策略拒绝/放行；本文件**不**接收、不安装、
// 不鉴权、不声称 provenance。`inspect…` 的 `nullopt` **不**会被解释成 `kLegacy`。

/** @brief 入站快照的激活类。 */
enum class SnapshotActivationClass {
    kLegacy,               // 合法形状、无证明，水位缺失或严格 1..11
    kActivationPresent,    // 合法证明 + 精确 13，且证明条目索引 <= 边界
    kInvalidOrUnavailable, // 畸形/部分/12/未知/超限/IO/坐标不一致
};

namespace detail {

/** @brief 从快照中抽出的两枚目标键（自有副本）。 */
struct ExtractedPair {
    bool m_bHaveProof = false;
    bool m_bHaveWatermark = false;
    std::string m_strProof;
    std::string m_strWatermark;
};

/**
 * @brief 有界解析旧式水位的**数值**：严格单键 `{"max_command_version":N}`，N 为无符号整数 1..11。
 *
 * 解析前拒绝：空、超水位上限、裸 NUL、超深容器；`parseJsonStrict` 负责语法/重复键/UTF-8 权威。
 * 不做任何数值强制转换（字符串/浮点/布尔/`-0` 都不是无符号整数）。超出范围返回 `std::nullopt`。
 */
inline std::optional<uint64_t> parseLegacyWatermarkUint(std::string_view vBytes) {
    if (vBytes.empty() ||
        vBytes.size() > lineage_activation_pair::detail::kMaxWatermarkBytes ||
        vBytes.find('\0') != std::string_view::npos) {
        return std::nullopt;
    }
    if (!lineage_cv13::detail::withinContainerDepth(vBytes, kMaxSnapshotContainerDepth)) {
        return std::nullopt;
    }
    Json jsWatermark;
    try {
        jsWatermark = parseJsonStrict(vBytes, "max_command_version");
    } catch (const std::exception &) {
        return std::nullopt;
    }
    if (!jsWatermark.is_object() || jsWatermark.size() != 1 ||
        !jsWatermark.contains("max_command_version")) {
        return std::nullopt;
    }
    uint64_t u64Watermark = 0;
    if (!readUnsigned(jsWatermark.at("max_command_version"), &u64Watermark)) {
        return std::nullopt;
    }
    if (u64Watermark < 1 || u64Watermark > 11) {
        return std::nullopt;
    }
    return u64Watermark;
}

/** @brief 旧式水位字节是否严格合法（1..11）；便捷包装 `parseLegacyWatermarkUint`。 */
inline bool isLegacyWatermarkBytes(std::string_view vBytes) {
    return parseLegacyWatermarkUint(vBytes).has_value();
}

/**
 * @brief format3 头部水位：水位缺失 → 0（导出器的持久镜像）；存在则必须严格 1..11。
 * @return 合法时返回数值；存在但非法返回 `std::nullopt`。
 */
inline std::optional<uint64_t> effectiveLegacyWatermark(const ExtractedPair &pair) {
    if (!pair.m_bHaveWatermark) {
        return uint64_t{0};  // 对外有效版本为 1，但文件头保存持久镜像 0。
    }
    return parseLegacyWatermarkUint(pair.m_strWatermark);
}

/** @brief 由抽取到的两键 + 边界索引折算分类（仅形状/内部一致性）。 */
inline SnapshotActivationClass classifyFromPair(const ExtractedPair &pair,
                                                uint64_t u64BoundaryIndex) {
    if (!pair.m_bHaveProof) {
        if (!pair.m_bHaveWatermark) {
            return SnapshotActivationClass::kLegacy;  // 无证明、无水位
        }
        return isLegacyWatermarkBytes(pair.m_strWatermark)
                   ? SnapshotActivationClass::kLegacy
                   : SnapshotActivationClass::kInvalidOrUnavailable;  // 12/13/>11 却无证明
    }
    // 有证明：水位必须精确 13，成对形状自洽，且证明条目索引不越过边界。
    if (!pair.m_bHaveWatermark ||
        pair.m_strWatermark != canonicalJson({{"max_command_version", 13}})) {
        return SnapshotActivationClass::kInvalidOrUnavailable;
    }
    const lineage_activation_pair::PairInspection inspection = lineage_activation_pair::inspect(
        lineage_activation_pair::RawKey{lineage_activation_pair::KeyReadState::kPresent,
                                        std::string_view(pair.m_strProof)},
        lineage_activation_pair::RawKey{lineage_activation_pair::KeyReadState::kPresent,
                                        std::string_view(pair.m_strWatermark)});
    if (inspection.m_eVerdict != lineage_activation_pair::PairVerdict::kActivationPairShapeValid ||
        !inspection.m_optRecord.has_value() ||
        inspection.m_optRecord->m_u64EntryIndex > u64BoundaryIndex) {
        return SnapshotActivationClass::kInvalidOrUnavailable;
    }
    return SnapshotActivationClass::kActivationPresent;
}

}  // namespace detail

/**
 * @brief 分类一份**入站 format:2 或旧式(无 format)JSON 快照**的激活类（不接收、不安装）。
 *
 * 边界：`u64Index/u64Term` 必须为正；正文 `commit_index`（=边界）与 `term` 必须分别**精确等于**
 * 期望（本 slice 采用保守精确比对，绝不把更新的提交索引静默当作边界）；其它格式/无符号以外的数值
 * 一律 Invalid。
 *
 * - format:2：`data.<cf>` 为 `[{"k","v"}]`，`meta` CF 的键必须是**规范** base64url（解码再编码一致）、
 *   解码键重复即拒绝；只对 `meta` CF 的两枚目标键做值解码/校验，**其它 CF 的载荷只经过严格 JSON 与
 *   `meta` 的有限形状判定，不做任何内容或编码背书**。
 * - 旧式（无 format）：`data.<cf>` 为 `{ "<原生键>": "<原生值>" }`。仅 `meta` CF 的目标键参与判定；
 *   目标键存在但值非字符串 → Invalid（不按“缺失”跳过）。U+FFFD 在**整份 legacy body 原始字节**上
 *   拒绝（字面 UTF-8 `EF BF BD`，与旧恢复器一致），不做逐值语义裁读。旧式原生值**不**要求规范
 *   空白/排序等 canonical 形式（本分类器不强制 legacy 的 canonical 化）。
 *
 * 分类规则见 `detail::classifyFromPair`：无证明 + 水位缺失/严格 1..11（经有界单键解析，拒绝 NUL/
 * 深度/重复键/数值强制转换）→ `kLegacy`；证明有效 + 精确 13 + 条目索引 <= 边界 →
 * `kActivationPresent`；其余（含 12/13 无证明、目标键存在但非字符串、部分、超限、IO、坐标不符）→
 * `kInvalidOrUnavailable`。
 */
inline SnapshotActivationClass classifyInboundInline(std::string_view vBody, uint64_t u64Index,
                                                     uint64_t u64Term) try {
    if (u64Index == 0 || u64Term == 0 || vBody.empty() ||
        vBody.size() > kMaxInlineSnapshotBytes || vBody.find('\0') != std::string_view::npos) {
        return SnapshotActivationClass::kInvalidOrUnavailable;
    }
    if (!lineage_cv13::detail::withinContainerDepth(vBody, kMaxSnapshotContainerDepth)) {
        return SnapshotActivationClass::kInvalidOrUnavailable;
    }
    const Json jsRoot = parseJsonStrict(vBody, "inbound snapshot");
    if (!jsRoot.is_object() || !jsRoot.contains("commit_index") || !jsRoot.contains("term") ||
        !jsRoot.contains("data") || !jsRoot.at("data").is_object()) {
        return SnapshotActivationClass::kInvalidOrUnavailable;
    }
    uint64_t u64CommitIndex = 0;
    uint64_t u64TermValue = 0;
    if (!detail::readUnsigned(jsRoot.at("commit_index"), &u64CommitIndex) ||
        u64CommitIndex != u64Index || !detail::readUnsigned(jsRoot.at("term"), &u64TermValue) ||
        u64TermValue != u64Term) {
        return SnapshotActivationClass::kInvalidOrUnavailable;  // 坐标保守精确比对
    }
    // 格式判定：无 format → 旧式；format 必须是无符号整数 2。
    bool bLegacy = false;
    if (!jsRoot.contains("format")) {
        bLegacy = true;
    } else {
        uint64_t u64Format = 0;
        if (!detail::readUnsigned(jsRoot.at("format"), &u64Format) || u64Format != 2) {
            return SnapshotActivationClass::kInvalidOrUnavailable;  // 未知/未来格式
        }
    }
    if (bLegacy && vBody.find("\xEF\xBF\xBD") != std::string_view::npos) {
        return SnapshotActivationClass::kInvalidOrUnavailable;
    }
    const Json &jsData = jsRoot.at("data");
    for (const auto &[strCf, jsCf] : jsData.items()) {
        if (snapshotCfIdForName(strCf) == 0 || (bLegacy ? !jsCf.is_object() : !jsCf.is_array())) {
            return SnapshotActivationClass::kInvalidOrUnavailable;
        }
    }
    if (!jsData.contains("meta")) {
        return SnapshotActivationClass::kLegacy;  // 无 meta CF：不可能含激活键
    }
    const Json &jsMetaCf = jsData.at("meta");
    const std::string strWatermarkKey = keyMaxCommandVersion();
    detail::ExtractedPair pair;
    if (bLegacy) {
        if (!jsMetaCf.is_object()) {
            return SnapshotActivationClass::kInvalidOrUnavailable;
        }
        for (const auto &[strKey, jsValue] : jsMetaCf.items()) {
            // 先判**精确键存在**（目标键命中），再判值类型：目标键存在但非字符串 -> 无效，
            // 不能像恢复器那样当“无值”跳过（那会把“存在但坏”误读成“缺失”）。
            const bool bProofKey = (strKey == detail::kKeyActivationV1);
            const bool bWatermarkKey = (strKey == strWatermarkKey);
            if (!bProofKey && !bWatermarkKey) {
                continue;
            }
            if (!jsValue.is_string()) {
                return SnapshotActivationClass::kInvalidOrUnavailable;  // 目标键存在但非字符串
            }
            const std::string &strValue = jsValue.get_ref<const std::string &>();
            const std::size_t nMaxRaw =
                bProofKey ? lineage_activation_pair::detail::kMaxProofBytes
                          : lineage_activation_pair::detail::kMaxWatermarkBytes;
            if (strValue.size() > nMaxRaw) {
                return SnapshotActivationClass::kInvalidOrUnavailable;
            }
            if (bProofKey) {
                if (pair.m_bHaveProof) return SnapshotActivationClass::kInvalidOrUnavailable;
                pair.m_bHaveProof = true;
                pair.m_strProof = strValue;
            } else {
                if (pair.m_bHaveWatermark) return SnapshotActivationClass::kInvalidOrUnavailable;
                pair.m_bHaveWatermark = true;
                pair.m_strWatermark = strValue;
            }
        }
    } else {
        if (!jsMetaCf.is_array()) {
            return SnapshotActivationClass::kInvalidOrUnavailable;
        }
        std::unordered_set<std::string> setSeenKeys;
        for (const Json &jsEntry : jsMetaCf) {
            if (!detail::hasExactKeys(jsEntry, {"k", "v"}) || !jsEntry.at("k").is_string() ||
                !jsEntry.at("v").is_string()) {
                return SnapshotActivationClass::kInvalidOrUnavailable;
            }
            std::string strDecodedKey;
            if (!detail::decodeCanonicalBase64Url(jsEntry.at("k").get_ref<const std::string &>(),
                                                  &strDecodedKey) ||
                strDecodedKey.empty() || !setSeenKeys.insert(strDecodedKey).second) {
                return SnapshotActivationClass::kInvalidOrUnavailable;
            }
            const bool bProofKey = (strDecodedKey == detail::kKeyActivationV1);
            const bool bWatermarkKey = (strDecodedKey == strWatermarkKey);
            if (!bProofKey && !bWatermarkKey) {
                continue;
            }
            const std::string &strEncodedValue = jsEntry.at("v").get_ref<const std::string &>();
            const std::size_t nMaxRaw =
                bProofKey ? lineage_activation_pair::detail::kMaxProofBytes
                          : lineage_activation_pair::detail::kMaxWatermarkBytes;
            if (strEncodedValue.size() > (nMaxRaw * 4 + 2) / 3) {
                return SnapshotActivationClass::kInvalidOrUnavailable;
            }
            std::string strDecodedValue;
            if (!detail::decodeCanonicalBase64Url(strEncodedValue, &strDecodedValue) ||
                strDecodedValue.size() > nMaxRaw) {
                return SnapshotActivationClass::kInvalidOrUnavailable;
            }
            if (bProofKey) {
                if (pair.m_bHaveProof) return SnapshotActivationClass::kInvalidOrUnavailable;
                pair.m_bHaveProof = true;
                pair.m_strProof = std::move(strDecodedValue);
            } else {
                if (pair.m_bHaveWatermark) return SnapshotActivationClass::kInvalidOrUnavailable;
                pair.m_bHaveWatermark = true;
                pair.m_strWatermark = std::move(strDecodedValue);
            }
        }
    }
    return detail::classifyFromPair(pair, u64Index);
} catch (const std::exception &) {
    return SnapshotActivationClass::kInvalidOrUnavailable;
} catch (...) {
    return SnapshotActivationClass::kInvalidOrUnavailable;
}

/**
 * @brief 分类一份**已暂存的本地不可变 format:3 文件**的激活类（只读；不接收、不安装）。
 *
 * 描述符与文件严格性同 `inspectFilePair`：路径非空、字节正且 ≤ 扫描预算、`sha256` 小写 64 位、
 * 边界/任期/提交正；本 slice 要求 `commit_index == 边界`（保守精确，fixture 范围，已在文档声明）。
 * 只读 + close-on-exec + `O_NONBLOCK`（尽量 `O_NOFOLLOW`）打开；`fstat` 普通文件且大小精确。
 * `SnapshotFileReader` 读头部并校验 `snapshot_index/term` == 描述符、`commit_index` == 边界；
 * **必须读完所有记录**（推进到末尾校验），仅从 meta CF 抽取目标键（未知 meta CF 映射即拒绝，
 * 非 meta 记录只受 reader 框架校验、不做任何内容背书）；目标键重复即拒绝；`finishVerify` 校验
 * 整体 SHA。
 * 头部 `max_command_version` 必须与抽取结果**精确有效水位**一致：携带激活 ⇒ 13；旧式 ⇒ 由原始水位
 * 字节有界解析出的数值（缺键时匹配导出器的镜像 0）。**不接受**仅“同落在 1..11”的松散匹配。
 * 本分类器不证明 provenance/授权，也不等于完整恢复校验。
 */
inline SnapshotActivationClass classifyInboundFile(const SnapshotFileDescriptor &desc) try {
    if (desc.m_strPath.empty() || desc.m_strPath.find('\0') != std::string::npos ||
        desc.m_u64Bytes == 0 || desc.m_u64Bytes > kMaxFilePairScanBytes) {
        return SnapshotActivationClass::kInvalidOrUnavailable;
    }
    if (desc.m_u64Index == 0 || desc.m_u64Term == 0 || desc.m_u64CommitIndex == 0 ||
        desc.m_u64CommitIndex != desc.m_u64Index) {
        return SnapshotActivationClass::kInvalidOrUnavailable;  // 本 slice：commit==边界
    }
    if (desc.m_strSha256.size() != 64 ||
        desc.m_strSha256.find_first_not_of("0123456789abcdef") != std::string::npos) {
        return SnapshotActivationClass::kInvalidOrUnavailable;
    }
    int nOpenFlags = O_RDONLY | O_CLOEXEC | O_NONBLOCK;
#ifdef O_NOFOLLOW
    nOpenFlags |= O_NOFOLLOW;
#endif
    const int hFd = ::open(desc.m_strPath.c_str(), nOpenFlags);
    if (hFd < 0) {
        return SnapshotActivationClass::kInvalidOrUnavailable;
    }
    struct FdGuard {
        int m_hFd;
        ~FdGuard() {
            if (m_hFd >= 0) {
                ::close(m_hFd);
            }
        }
    } guardFd{hFd};
    struct stat resStat {};
    if (::fstat(hFd, &resStat) != 0 || !S_ISREG(resStat.st_mode) || resStat.st_size < 0 ||
        static_cast<std::uint64_t>(resStat.st_size) != desc.m_u64Bytes) {
        return SnapshotActivationClass::kInvalidOrUnavailable;
    }
    SnapshotFileReader reader(hFd, desc.m_u64Bytes);
    SnapshotFileHeader header;
    std::string strError;
    if (!reader.readHeader(&header, &strError) ||
        header.m_u64SnapshotIndex != desc.m_u64Index ||
        header.m_u64SnapshotTerm != desc.m_u64Term ||
        header.m_u64CommitIndex != desc.m_u64CommitIndex) {
        return SnapshotActivationClass::kInvalidOrUnavailable;  // 头部坐标保守一致
    }
    // meta CF 的字面量名（与 metastate.cpp 的 kCfMeta 一致；不引入 metastate.h）。
    const std::uint8_t u8MetaCfId = snapshotCfIdForName("meta");
    if (u8MetaCfId == 0) {
        return SnapshotActivationClass::kInvalidOrUnavailable;  // 未知 meta CF 映射：拒绝，不静默跳过
    }
    // 仍**必须读完所有记录**（推进到末尾校验），非 meta 记录直接跳过。
    const std::string strWatermarkKey = keyMaxCommandVersion();
    detail::ExtractedPair pair;
    bool bHasMore = (header.m_u64RecordCount != 0);
    std::uint64_t u64Records = 0;
    while (bHasMore) {
        if (++u64Records > kMaxFilePairScanRecords) {
            return SnapshotActivationClass::kInvalidOrUnavailable;
        }
        std::uint8_t u8CfId = 0;
        std::string strKey;
        std::string strValue;
        if (!reader.readRecord(&u8CfId, &strKey, &strValue, &bHasMore, &strError)) {
            return SnapshotActivationClass::kInvalidOrUnavailable;
        }
        if (u8MetaCfId == 0 || u8CfId != u8MetaCfId) {
            continue;  // 非 meta 记录：只被 reader 框架校验，不算本分类背书
        }
        const bool bProofKey = (strKey == detail::kKeyActivationV1);
        const bool bWatermarkKey = (strKey == strWatermarkKey);
        if (!bProofKey && !bWatermarkKey) {
            continue;
        }
        const std::size_t nMaxRaw =
            bProofKey ? lineage_activation_pair::detail::kMaxProofBytes
                      : lineage_activation_pair::detail::kMaxWatermarkBytes;
        if (strValue.size() > nMaxRaw) {
            return SnapshotActivationClass::kInvalidOrUnavailable;
        }
        if (bProofKey) {
            if (pair.m_bHaveProof) return SnapshotActivationClass::kInvalidOrUnavailable;
            pair.m_bHaveProof = true;
            pair.m_strProof = strValue;
        } else {
            if (pair.m_bHaveWatermark) return SnapshotActivationClass::kInvalidOrUnavailable;
            pair.m_bHaveWatermark = true;
            pair.m_strWatermark = strValue;
        }
    }
    // 即使无 meta，也必须验证整体 SHA/末尾（fail-closed 读完整性）。
    if (!reader.finishVerify(desc.m_strSha256, &strError)) {
        return SnapshotActivationClass::kInvalidOrUnavailable;
    }
    const SnapshotActivationClass eClass = detail::classifyFromPair(pair, desc.m_u64Index);
    // 头部 max_command_version 必须与抽取结果的**精确有效水位**一致：
    // - 携带激活 ⇒ 13。
    // - 旧式 ⇒ 由原始水位字节解析出的值；缺键时头部使用导出器的持久镜像 0。
    //   不接受“同落在 1..11 即可”的松散匹配（如 body 为 7 而头部为 9 必须拒绝）。
    if (eClass == SnapshotActivationClass::kActivationPresent) {
        if (header.m_u64MaxCommandVersion != 13) {
            return SnapshotActivationClass::kInvalidOrUnavailable;
        }
    } else if (eClass == SnapshotActivationClass::kLegacy) {
        const std::optional<uint64_t> optEffective = detail::effectiveLegacyWatermark(pair);
        if (!optEffective.has_value() || header.m_u64MaxCommandVersion != *optEffective) {
            return SnapshotActivationClass::kInvalidOrUnavailable;
        }
    } else {
        return SnapshotActivationClass::kInvalidOrUnavailable;
    }
    return eClass;
} catch (const std::exception &) {
    return SnapshotActivationClass::kInvalidOrUnavailable;
} catch (...) {
    return SnapshotActivationClass::kInvalidOrUnavailable;
}

}  // namespace lineage_activation_snapshot
}  // namespace engine
}  // namespace sp
