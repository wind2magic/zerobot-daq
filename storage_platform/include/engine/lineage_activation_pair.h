#pragma once

/**
 * @file lineage_activation_pair.h
 * @brief P4 B3.1：激活「证明 + 已应用水位」成对状态的**纯分类器**（header-only）。
 *
 * 约束（本文件刻意如此）：
 * - **无 DB/Raft 句柄、无时钟、无策略位、无推断的 provenance**：输入只有两个已读出的
 *   原始键视图，输出只有一个枚举。它不读盘、不写盘、不改状态。
 * - `kActivationPairShapeValid` **只**表示两个键在字节/形状/内部位置上自洽，
 *   **绝不**代表可信权威，也**不是**"可以开始服务"的结论。
 * - 没有任何生产消费者：只由离线夹具使用；不进入启动、apply 或 RPC 路径。
 *
 * 现行运行时事实（本文件**不改动**）：`DistributedEngine` 启动检查拒绝**任何**合法的
 * `max_command_version > 11`（包含 12 与 13）。因此下面的 12/13 分类只是对**存储字节**的
 * 描述，不改变该拒绝行为。
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "common/jsonutil.h"
#include "engine/lineage_cv13.h"

namespace sp {
namespace engine {
namespace lineage_activation_pair {

/**
 * @brief 单个键的读取结果。
 *
 * - `kAbsent` 表示键确实不存在（不是"未知"）。
 * - `kReadError` 表示读取失败或状态未知；此时携带的字节**不可信**。
 */
enum class KeyReadState { kAbsent, kPresent, kReadError };

/** @brief 一个键的原始字节视图（不复制；调用方须保证其生存期覆盖本次分类）。 */
struct RawKey {
    KeyReadState m_eState = KeyReadState::kAbsent;
    std::string_view m_vBytes;
};

/**
 * @brief 已校验证明的**自有**类型化结果（B3.3）。
 *
 * 只在 `PairVerdict::kActivationPairShapeValid` 时产生；字段全部是解析后的自有副本，
 * 调用方无需再持有原始字节。
 */
struct ActivationRecord {
    uint64_t m_u64EntryIndex = 0;
    uint64_t m_u64EntryTerm = 0;
    lineage_cv13::ActivationPayload m_payload;
    std::string m_strCanonicalPayload;  ///< 载荷的规范字节（确定性身份）
};

/** @brief 成对状态的分类结果。`kActivationPairShapeValid` 不是权威。 */
enum class PairVerdict {
    kAbsent,                           // 两键都不存在
    kLegacyWatermark,                  // 仅有 ≤11 的水位（旧状态）
    kReservedWatermark,                // 水位恰为 12（保留、未启用）
    kUnsupportedFutureWatermark,       // 水位 >13（未知将来版本）
    kActivationPairShapeValid,         // 13 + 形状合法的证明（仅形状自洽）
    kProofWithoutActivationWatermark,  // 有证明但没有 13 水位
    kActivationWatermarkWithoutProof,  // 有 13 水位但没有证明
    kMalformedProof,                   // 证明键无法通过严格校验
    kMalformedWatermark,               // 水位键无法通过严格校验
    kReadError,                        // 任一键读取失败/状态未知
};

/**
 * @brief 一次成对检查的完整结果（B3.3）。
 *
 * `m_optRecord` **只在** `m_eVerdict == PairVerdict::kActivationPairShapeValid` 时engaged；
 * 其余情况为空（含 malformed/unavailable）。
 */
struct PairInspection {
    PairVerdict m_eVerdict = PairVerdict::kAbsent;
    std::optional<ActivationRecord> m_optRecord;
};

namespace detail {

/** @brief 水位键上限（与 B1.3 相同）。 */
inline constexpr std::size_t kMaxWatermarkBytes = 256;
/** @brief 证明（激活记录）上限（与 B1.3 相同）。 */
inline constexpr std::size_t kMaxProofBytes = 128 * 1024;
/** @brief 有界预解析的容器深度上限（记录本身只需两层，留余量以防递归放大）。 */
inline constexpr int kMaxPairContainerDepth = 8;
/** @brief 激活记录/水位的已知版本。 */
inline constexpr uint64_t kProofVersion = 1;
/** @brief 视为"激活已应用"的水位值。 */
inline constexpr uint64_t kActivationWatermark = 13;
/** @brief 保留但未启用的水位值。 */
inline constexpr uint64_t kReservedWatermark = 12;

/** @brief 键状态是否是认识的枚举值（防止调用方传入非法值）。 */
inline bool isKnownState(KeyReadState eState) {
    return eState == KeyReadState::kAbsent || eState == KeyReadState::kPresent ||
           eState == KeyReadState::kReadError;
}

/**
 * @brief 有界预扫：拒绝原始 NUL、超深容器，避免损坏输入驱动递归解析。
 *
 * 只做**本实现自己的**工作量约束；语法（含引号/转义配平、重复键、非法 UTF-8）一律交由
 * `parseJsonStrict` 权威判定，因此这里不再重复实现一半的引号状态机。
 */
inline bool isBoundedJsonText(std::string_view vText, std::size_t nMaxBytes, int nMaxDepth) {
    if (vText.empty() || vText.size() > nMaxBytes) return false;
    if (vText.find('\0') != std::string_view::npos) return false;
    return lineage_cv13::detail::withinContainerDepth(vText, nMaxDepth);
}

/** @brief 取对象的原始无符号整数字段。 */
inline bool readRawUnsigned(const Json &jsObject, const char *szKey, uint64_t *pOut) {
    const auto iterField = jsObject.find(szKey);
    if (iterField == jsObject.end() || !iterField->is_number_unsigned()) return false;
    *pOut = iterField->get<uint64_t>();
    return true;
}

/** @brief 水位键：恰好一个字段 `max_command_version`，原始无符号且 >0。 */
inline bool parseWatermark(std::string_view vBytes, uint64_t *pOut) {
    if (!isBoundedJsonText(vBytes, kMaxWatermarkBytes, kMaxPairContainerDepth)) return false;
    try {
        const Json jsWatermark = parseJsonStrict(vBytes, "max_command_version");
        if (!jsWatermark.is_object() || jsWatermark.size() != 1) return false;
        uint64_t u64Value = 0;
        if (!readRawUnsigned(jsWatermark, "max_command_version", &u64Value)) return false;
        if (u64Value == 0) return false;
        *pOut = u64Value;
        return true;
    } catch (const std::exception &) {
        return false;
    }
}

/**
 * @brief 激活记录：封闭字段集合 + 精确取值 + 嵌套载荷的规范解码。
 *
 * - 顶层恰好 `version/entry_index/entry_term/payload` 四个字段；`version` 必须是原始无符号 1。
 * - `entry_index`/`entry_term` 原始无符号且非零。
 * - `payload` 必须是对象；`canonicalJson` 再编码必须与存储字节一致（规范形式），
 *   然后走 Stage A 严格解码（角色/预算/schema 全部复用同一判据）。
 * - 记录的载荷 `conf_index` 必须**严格早于**本条物理条目索引（index 0 的播种夹具允许）。
 * - 不做任何"未来版本放行"：版本不是 1 即 malformed。
 */
inline std::optional<ActivationRecord> parseRecord(std::string_view vBytes) {
    if (!isBoundedJsonText(vBytes, kMaxProofBytes, kMaxPairContainerDepth)) return std::nullopt;
    try {
        const Json jsProof = parseJsonStrict(vBytes, "activation proof");
        if (!jsProof.is_object() || jsProof.size() != 4) return std::nullopt;
        static const char *const kKeys[] = {"version", "entry_index", "entry_term", "payload"};
        for (const char *szKey : kKeys) {
            if (!jsProof.contains(szKey)) return std::nullopt;
        }
        uint64_t u64Version = 0;
        ActivationRecord record;
        if (!readRawUnsigned(jsProof, "version", &u64Version) || u64Version != kProofVersion ||
            !readRawUnsigned(jsProof, "entry_index", &record.m_u64EntryIndex) ||
            record.m_u64EntryIndex == 0 ||
            !readRawUnsigned(jsProof, "entry_term", &record.m_u64EntryTerm) ||
            record.m_u64EntryTerm == 0) {
            return std::nullopt;
        }
        const Json &jsPayload = jsProof.at("payload");
        if (!jsPayload.is_object()) return std::nullopt;
        // 必须是**规范**字节：再编码后逐字节相同，才谈得上确定性身份。
        record.m_strCanonicalPayload = canonicalJson(jsPayload);
        const std::optional<lineage_cv13::ActivationPayload> optDecoded =
            lineage_cv13::decodeActivationPayload(record.m_strCanonicalPayload);
        if (!optDecoded.has_value()) return std::nullopt;
        record.m_payload = *optDecoded;
        // 记录内部位置约束：载荷描述的配置必须早于它自己的物理条目（0 允许）。
        if (record.m_payload.m_u64ConfIndex >= record.m_u64EntryIndex) return std::nullopt;
        // 整条记录也必须是规范形式（对象键升序、紧凑），避免同一语义多种字节。
        if (canonicalJson(jsProof) != vBytes) return std::nullopt;
        return record;
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

}  // namespace detail

/**
 * @brief 对两个已读出的键做一次纯检查（无副作用、无 DB/Raft），并交出类型化记录。
 *
 * 优先级（自上而下，先命中者胜；**与 B3.1 完全相同**）：
 * 1. 任一键为 `kReadError` 或状态枚举非法 ⇒ `kReadError`；`kAbsent` 却携带字节同样视为
 *    不可信 ⇒ `kReadError`。
 * 2. 水位存在但畸形（超限/NUL/深度/重复键/类型/`0`/多余字段）⇒ `kMalformedWatermark`。
 * 3. 水位 >13 ⇒ `kUnsupportedFutureWatermark`（未知将来版本，不猜测）。
 * 4. 水位 ==12 ⇒ `kReservedWatermark`（保留未启用，**无论**证明如何）。
 * 5. 有证明但水位不是 13：有 ≤11（或缺失）水位 ⇒ `kProofWithoutActivationWatermark`；
 *    该情况优先于 `kLegacyWatermark`/`kAbsent`。
 * 6. 水位 ==13 但无证明 ⇒ `kActivationWatermarkWithoutProof`。
 * 7. 水位 ==13 且有证明 ⇒ 校验证明：通过 `kActivationPairShapeValid`，否则 `kMalformedProof`。
 * 8. 其余（无证明、无水位或 ≤11 水位）⇒ `kAbsent` / `kLegacyWatermark`。
 *
 * @note `m_optRecord` **只在** `kActivationPairShapeValid` 时engaged：走的是与 `classify`
 *       共用的一次严格解析，不存在"分类通过但记录解析失败"的第二条路径。
 * @note `kActivationPairShapeValid` **只**是形状与内部位置自洽，**不是**信任结论；
 *       调用方不得据它启动服务、放行写入或跳过任何鉴权/版本检查。
 */
inline PairInspection inspect(RawKey proof, RawKey watermark) {
    PairInspection inspection;
    // 1) 读取状态与"带字节的 absent"。
    if (!detail::isKnownState(proof.m_eState) || !detail::isKnownState(watermark.m_eState)) {
        inspection.m_eVerdict = PairVerdict::kReadError;
        return inspection;
    }
    if (proof.m_eState == KeyReadState::kReadError ||
        watermark.m_eState == KeyReadState::kReadError) {
        inspection.m_eVerdict = PairVerdict::kReadError;
        return inspection;
    }
    if (proof.m_eState == KeyReadState::kAbsent && !proof.m_vBytes.empty()) {
        inspection.m_eVerdict = PairVerdict::kReadError;  // absent 却带字节：来源不一致
        return inspection;
    }
    if (watermark.m_eState == KeyReadState::kAbsent && !watermark.m_vBytes.empty()) {
        inspection.m_eVerdict = PairVerdict::kReadError;
        return inspection;
    }

    // 2) 水位解析（存在时）。
    uint64_t u64Watermark = 0;
    const bool bHaveWatermark = watermark.m_eState == KeyReadState::kPresent;
    if (bHaveWatermark && !detail::parseWatermark(watermark.m_vBytes, &u64Watermark)) {
        inspection.m_eVerdict = PairVerdict::kMalformedWatermark;
        return inspection;
    }
    // 3) 未知将来版本：不猜测语义。
    if (bHaveWatermark && u64Watermark > detail::kActivationWatermark) {
        inspection.m_eVerdict = PairVerdict::kUnsupportedFutureWatermark;
        return inspection;
    }
    // 4) 12 保留：与证明无关，一律先判。
    if (bHaveWatermark && u64Watermark == detail::kReservedWatermark) {
        inspection.m_eVerdict = PairVerdict::kReservedWatermark;
        return inspection;
    }
    // 5) 有证明但水位不是 13（缺省或 ≤11）：优先于 legacy/absent。
    const bool bHaveProof = proof.m_eState == KeyReadState::kPresent;
    const bool bWatermarkIsActivation =
        bHaveWatermark && u64Watermark == detail::kActivationWatermark;
    if (bHaveProof && !bWatermarkIsActivation) {
        inspection.m_eVerdict = PairVerdict::kProofWithoutActivationWatermark;
        return inspection;
    }
    // 6) 13 但无证明。
    if (bWatermarkIsActivation && !bHaveProof) {
        inspection.m_eVerdict = PairVerdict::kActivationWatermarkWithoutProof;
        return inspection;
    }
    // 7) 13 + 证明：**唯一**一次严格解析，成功才返回自有记录。
    if (bWatermarkIsActivation && bHaveProof) {
        std::optional<ActivationRecord> optRecord = detail::parseRecord(proof.m_vBytes);
        if (!optRecord.has_value()) {
            inspection.m_eVerdict = PairVerdict::kMalformedProof;
            return inspection;
        }
        inspection.m_eVerdict = PairVerdict::kActivationPairShapeValid;
        inspection.m_optRecord = std::move(optRecord);
        return inspection;
    }
    // 8) 无激活状态：legacy 或 absent。
    inspection.m_eVerdict =
        bHaveWatermark ? PairVerdict::kLegacyWatermark : PairVerdict::kAbsent;
    return inspection;
}

/** @brief 既有 API：只返回判定，内部走同一次 `inspect`（不重复解析）。 */
inline PairVerdict classify(RawKey proof, RawKey watermark) {
    return inspect(proof, watermark).m_eVerdict;
}

}  // namespace lineage_activation_pair
}  // namespace engine
}  // namespace sp
