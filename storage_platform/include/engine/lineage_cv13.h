#pragma once

/**
 * @file lineage_cv13.h
 * @brief P4 **Stage A**：cv13 激活载荷的纯离线编解码与规范校验（header-only，无消费者）。
 *
 * 依据 `docs/lineage-cv13-protocol-draft.md` §2（Stage A）/§3。本文件不登记 op、不接入
 * 提交门控/Raft/apply、不写键、不出现在能力广播里；没有离线夹具包含它时，它不改变任何行为。
 * Stage A 的编解码通过 ≠ P4 已实现。
 *
 * 载荷（仅当选 Leader 构造）：
 * @code{.json}
 * {"cv":13,"op":"lineage_activate_write_v2","schema_version":1,"domain":"lineage_write_v2",
 *  "request_id":"<ASCII>","configuration":{"conf_index":0,"voters":["a"],"learners":[]}}
 * @endcode
 *
 * - 键集合封闭（顶层 6 个、`configuration` 3 个）；重复键、未知/缺失键一律拒绝。
 * - `cv`/`schema_version`/`conf_index` **必须是 JSON 无符号整数**：`is_number_unsigned()` 读值。
 *   vendored 词法器对任何前导 `-` 都生成有符号类型（lexer.hpp:1015），故 `-0`（含转义键名写法）
 *   自然不是无符号整数而被拒；字符串 `"13"`、浮点、布尔同样拒绝。
 * - 角色数组：元素为合法 UTF-8、1..128 字节、无逗号、无首尾 Unicode 空白；**已按原始字节
 *   字典序排好且唯一**（解码不替调用方排序）；voters 非空、跨角色不交叠、合计 ≤512。
 * - 编码不修改/不规范化入参（不 trim、不改大小写、不做正规化），只对**有界副本**排序；
 *   输出用 `sp::canonicalJson`（严格 UTF-8、键升序、紧凑）且 ≤96 KiB。
 *
 * 解码先做**原始字节上限**与**线性有界深度扫描**（字符串与转义内的括号不计数），再交给
 * `sp::parseJsonStrict` 负责语法/重复键/UTF-8 的权威判定。所有失败返回 `std::nullopt`，
 * 不抛异常、不产生副作用；预算检查一律在复制/排序之前。
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/jsonutil.h"
#include "common/pathcheck.h"

namespace sp {
namespace engine {
namespace lineage_cv13 {

inline constexpr uint64_t kActivationCommandVersion = 13;
inline constexpr char kActivationOp[] = "lineage_activate_write_v2";
inline constexpr uint64_t kActivationSchemaVersion = 1;
inline constexpr char kActivationDomain[] = "lineage_write_v2";

inline constexpr std::size_t kMaxRequestIdBytes = 128;
inline constexpr std::size_t kMaxNodeIdBytes = 128;   // 仅本 schema，不推广为全局 ID 规则
inline constexpr std::size_t kMaxRoleEntries = 512;
inline constexpr std::size_t kMaxEncodedBytes = 96 * 1024;
inline constexpr int kMaxContainerDepth = 3;           // 根对象 → configuration → 角色数组

/** @brief 激活载荷（字段名即共享测试契约；不含 provenance/digest/状态）。 */
struct ActivationPayload {
    std::string m_strRequestId;
    uint64_t m_u64ConfIndex = 0;
    std::vector<std::string> m_vVoters;
    std::vector<std::string> m_vLearners;
};

namespace detail {

/** @brief Unicode White_Space（不依赖 locale）。 */
inline bool isWhiteSpace(char32_t u32CodePoint) {
    if (u32CodePoint >= 0x2000 && u32CodePoint <= 0x200A) return true;  // EN QUAD … HAIR SPACE
    switch (u32CodePoint) {
        case 0x09: case 0x0A: case 0x0B: case 0x0C: case 0x0D: case 0x20:
        case 0x85: case 0xA0: case 0x1680: case 0x2028: case 0x2029:
        case 0x202F: case 0x205F: case 0x3000:
            return true;
        default:
            return false;
    }
}

/**
 * @brief 解码从 nOffset 起的一个 UTF-8 码点；返回其字节长度，0 表示非法。
 * @note 调用前已通过 `isValidUtf8`，此处只做最小解码（不做多余合法性重判）。
 */
inline std::size_t decodeScalar(std::string_view vText, std::size_t nOffset, char32_t *pOut) {
    if (nOffset >= vText.size()) return 0;
    const unsigned char u8First = static_cast<unsigned char>(vText[nOffset]);
    std::size_t nLen = 1;
    char32_t u32Value = u8First;
    if ((u8First & 0xE0U) == 0xC0U) { nLen = 2; u32Value = u8First & 0x1FU; }
    else if ((u8First & 0xF0U) == 0xE0U) { nLen = 3; u32Value = u8First & 0x0FU; }
    else if ((u8First & 0xF8U) == 0xF0U) { nLen = 4; u32Value = u8First & 0x07U; }
    else if ((u8First & 0x80U) != 0) return 0;
    if (nOffset + nLen > vText.size()) return 0;
    for (std::size_t nIndex = 1; nIndex < nLen; ++nIndex) {
        const unsigned char u8Next = static_cast<unsigned char>(vText[nOffset + nIndex]);
        if ((u8Next & 0xC0U) != 0x80U) return 0;
        u32Value = (u32Value << 6U) | (u8Next & 0x3FU);
    }
    *pOut = u32Value;
    return nLen;
}

/** @brief 尾部码点的起始偏移（从末尾回退最多 4 字节）；失败返回 npos。 */
inline std::size_t lastScalarOffset(std::string_view vText) {
    if (vText.empty()) return std::string_view::npos;
    std::size_t nBegin = vText.size() - 1;
    for (int nStep = 0; nStep < 3 && nBegin > 0 &&
                        (static_cast<unsigned char>(vText[nBegin]) & 0xC0U) == 0x80U;
         ++nStep) {
        --nBegin;
    }
    return nBegin;
}

/** @brief 线性有界深度扫描：只数字符串/转义之外的 `{`/`[`。 */
inline bool withinContainerDepth(std::string_view vText, int nMaxDepth) {
    bool bInString = false;
    bool bEscaped = false;
    int nDepth = 0;
    for (const char ch : vText) {
        if (bInString) {
            if (bEscaped) bEscaped = false;
            else if (ch == '\\') bEscaped = true;
            else if (ch == '"') bInString = false;
            continue;
        }
        if (ch == '"') bInString = true;
        else if (ch == '{' || ch == '[') {
            if (++nDepth > nMaxDepth) return false;
        } else if ((ch == '}' || ch == ']') && nDepth > 0) {
            --nDepth;
        }
    }
    return true;
}

/** @brief `request_id`：`[A-Za-z0-9._:-]`，1..128 字节。 */
inline bool isValidRequestId(std::string_view vValue) {
    if (vValue.empty() || vValue.size() > kMaxRequestIdBytes) return false;
    for (const char ch : vValue) {
        const bool bOk = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                         (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' || ch == ':' ||
                         ch == '-';
        if (!bOk) return false;
    }
    return true;
}

/** @brief 单个节点 ID：合法 UTF-8、1..128 字节、无逗号、无首尾 Unicode 空白。不修改入参。 */
inline bool isValidNodeId(const std::string &strId) {
    if (strId.empty() || strId.size() > kMaxNodeIdBytes) return false;
    if (strId.find(',') != std::string::npos) return false;
    const std::string_view vId(strId);
    if (!isValidUtf8(vId)) return false;
    char32_t u32Scalar = 0;
    if (decodeScalar(vId, 0, &u32Scalar) == 0 || isWhiteSpace(u32Scalar)) return false;
    const std::size_t nLast = lastScalarOffset(vId);
    if (nLast == std::string_view::npos || decodeScalar(vId, nLast, &u32Scalar) == 0 ||
        isWhiteSpace(u32Scalar)) {
        return false;
    }
    return true;
}

/**
 * @brief 角色集合判据（预算先行）：voters 非空、合计 ≤512、元素合法、**已排序唯一**、不交叠。
 * @note 排序性用 `std::adjacent_find` 与 `is_sorted` 判定，不拷贝元素。
 */
inline bool isValidRoleSets(const std::vector<std::string> &vVoters,
                            const std::vector<std::string> &vLearners) {
    if (vVoters.empty() || vVoters.size() > kMaxRoleEntries ||
        vLearners.size() > kMaxRoleEntries - vVoters.size()) {
        return false;
    }
    for (const std::vector<std::string> *pRoleSet : {&vVoters, &vLearners}) {
        // 先整体判严格递增（同时排除重复与未排序），再逐项做预算内的 ID 判定。
        if (!std::is_sorted(pRoleSet->begin(), pRoleSet->end()) ||
            std::adjacent_find(pRoleSet->begin(), pRoleSet->end()) != pRoleSet->end()) {
            return false;
        }
        for (const std::string &strId : *pRoleSet) {
            if (!isValidNodeId(strId)) return false;
        }
    }
    // 两段均已排序：线性归并判交叠。
    auto iterVoter = vVoters.begin();
    auto iterLearner = vLearners.begin();
    while (iterVoter != vVoters.end() && iterLearner != vLearners.end()) {
        if (*iterVoter == *iterLearner) return false;
        if (*iterVoter < *iterLearner) ++iterVoter;
        else ++iterLearner;
    }
    return true;
}

/** @brief 无符号整数：只接受 `is_number_unsigned()`（任何 `-` 前缀都落到有符号类型，故 `-0` 被拒）。 */
inline bool readUnsigned(const Json &jsValue, uint64_t *pOut) {
    if (!jsValue.is_number_unsigned()) return false;
    *pOut = jsValue.get<uint64_t>();
    return true;
}

/**
 * @brief 角色数组：先判每个元素类型与 ID 字节（const 引用，不拷贝），全部通过后才复制。
 * @return 合法时写入 `pOut`；任何不合法都不留下部分结果。
 */
inline bool readRoleArray(const Json &jsArray, std::vector<std::string> *pOut) {
    if (!jsArray.is_array() || jsArray.size() > kMaxRoleEntries) return false;
    for (const Json &jsItem : jsArray) {
        if (!jsItem.is_string()) return false;
        if (!isValidNodeId(jsItem.get_ref<const std::string &>())) return false;
    }
    pOut->clear();
    pOut->reserve(jsArray.size());
    for (const Json &jsItem : jsArray) {
        pOut->push_back(jsItem.get_ref<const std::string &>());
    }
    return true;
}

/** @brief 对象键集合封闭（已知键全部存在且元素个数精确）。 */
inline bool hasExactKeys(const Json &jsObject, std::initializer_list<const char *> knownKeys) {
    if (!jsObject.is_object() || jsObject.size() != knownKeys.size()) return false;
    for (const char *szKey : knownKeys) {
        if (!jsObject.contains(szKey)) return false;
    }
    return true;
}

}  // namespace detail

/**
 * @brief 编码为规范字节（`sp::canonicalJson`：严格 UTF-8、键升序、紧凑）。
 *
 * 校验顺序：预算 → 不合法 ID（不改入参）→ 有界副本排序 → 排序后唯一/交叠 →
 * 序列化（非法 UTF-8 抛异常即 nullopt）→ 96 KiB 上限。
 */
inline std::optional<std::string> encodeActivationPayload(const ActivationPayload &payload) {
    if (!detail::isValidRequestId(payload.m_strRequestId)) return std::nullopt;
    if (payload.m_vVoters.empty() || payload.m_vVoters.size() > kMaxRoleEntries ||
        payload.m_vLearners.size() > kMaxRoleEntries - payload.m_vVoters.size()) {
        return std::nullopt;
    }
    // 复制之前先逐个校验 ID（长度/UTF-8/逗号/首尾空白），避免为坏输入做排序或复制。
    for (const std::vector<std::string> *pRoleSet : {&payload.m_vVoters, &payload.m_vLearners}) {
        for (const std::string &strId : *pRoleSet) {
            if (!detail::isValidNodeId(strId)) return std::nullopt;
        }
    }
    std::vector<std::string> vSortedVoters = payload.m_vVoters;
    std::vector<std::string> vSortedLearners = payload.m_vLearners;
    std::sort(vSortedVoters.begin(), vSortedVoters.end());
    std::sort(vSortedLearners.begin(), vSortedLearners.end());
    // 排序后复用同一套集合判据，确认唯一与跨角色不交叠（幂等重判 ID，代价恒定且可接受）。
    if (!detail::isValidRoleSets(vSortedVoters, vSortedLearners)) return std::nullopt;
    Json jsVoters = Json::array();
    for (const std::string &strId : vSortedVoters) jsVoters.push_back(strId);
    Json jsLearners = Json::array();
    for (const std::string &strId : vSortedLearners) jsLearners.push_back(strId);
    const Json jsEnvelope = {
        {"cv", kActivationCommandVersion},
        {"op", kActivationOp},
        {"schema_version", kActivationSchemaVersion},
        {"domain", kActivationDomain},
        {"request_id", payload.m_strRequestId},
        {"configuration",
         {{"conf_index", payload.m_u64ConfIndex}, {"voters", jsVoters}, {"learners", jsLearners}}}};
    std::string strEncoded;
    try {
        strEncoded = canonicalJson(jsEnvelope);
    } catch (const std::exception &) {
        return std::nullopt;  // 含非法 UTF-8：严格序列化失败即不合法输入。
    }
    if (strEncoded.size() > kMaxEncodedBytes) return std::nullopt;
    return strEncoded;
}

/**
 * @brief 解码规范字节。
 *
 * 顺序：字节上限 → 内嵌原始 NUL 拒绝 → 有界深度扫描 → `parseJsonStrict`（语法/重复键/UTF-8
 * 权威）→ 封闭键集合 → 无符号整数与精确常量 → request_id → 角色数组（不拷贝即校验）。
 */
inline std::optional<ActivationPayload> decodeActivationPayload(std::string_view vRaw) {
    if (vRaw.empty() || vRaw.size() > kMaxEncodedBytes) return std::nullopt;
    // JSON 不允许裸 NUL；部分解析器会把它当输入结束，故在任何解析之前直接拒绝。
    if (vRaw.find('\0') != std::string_view::npos) return std::nullopt;
    if (!detail::withinContainerDepth(vRaw, kMaxContainerDepth)) return std::nullopt;
    Json jsRoot;
    try {
        jsRoot = parseJsonStrict(vRaw, "lineage activation payload");
    } catch (const std::exception &) {
        return std::nullopt;
    }
    if (!detail::hasExactKeys(jsRoot, {"cv", "op", "schema_version", "domain", "request_id",
                                      "configuration"})) {
        return std::nullopt;
    }
    uint64_t u64Cv = 0;
    uint64_t u64Schema = 0;
    uint64_t u64ConfIndex = 0;
    if (!detail::readUnsigned(jsRoot.at("cv"), &u64Cv) ||
        u64Cv != kActivationCommandVersion ||
        !detail::readUnsigned(jsRoot.at("schema_version"), &u64Schema) ||
        u64Schema != kActivationSchemaVersion) {
        return std::nullopt;
    }
    const Json &jsOp = jsRoot.at("op");
    const Json &jsDomain = jsRoot.at("domain");
    const Json &jsRequestId = jsRoot.at("request_id");
    if (!jsOp.is_string() || jsOp.get_ref<const std::string &>() != kActivationOp ||
        !jsDomain.is_string() || jsDomain.get_ref<const std::string &>() != kActivationDomain ||
        !jsRequestId.is_string()) {
        return std::nullopt;
    }
    const std::string &strRequestId = jsRequestId.get_ref<const std::string &>();
    if (!detail::isValidRequestId(strRequestId)) return std::nullopt;
    const Json &jsConfiguration = jsRoot.at("configuration");
    if (!detail::hasExactKeys(jsConfiguration, {"conf_index", "voters", "learners"})) {
        return std::nullopt;
    }
    // conf_index：无符号整数（0 与 UINT64_MAX 均保留）。
    if (!detail::readUnsigned(jsConfiguration.at("conf_index"), &u64ConfIndex)) {
        return std::nullopt;
    }
    ActivationPayload payload;
    payload.m_strRequestId = strRequestId;
    payload.m_u64ConfIndex = u64ConfIndex;
    // 角色数组：预算先判（合计 ≤512），元素在复制前逐个校验。
    const Json &jsVoters = jsConfiguration.at("voters");
    const Json &jsLearners = jsConfiguration.at("learners");
    if (!jsVoters.is_array() || !jsLearners.is_array() || jsVoters.empty() ||
        jsVoters.size() > kMaxRoleEntries ||
        jsLearners.size() > kMaxRoleEntries - jsVoters.size()) {
        return std::nullopt;
    }
    if (!detail::readRoleArray(jsVoters, &payload.m_vVoters) ||
        !detail::readRoleArray(jsLearners, &payload.m_vLearners)) {
        return std::nullopt;
    }
    if (!detail::isValidRoleSets(payload.m_vVoters, payload.m_vLearners)) return std::nullopt;
    return payload;
}

}  // namespace lineage_cv13
}  // namespace engine
}  // namespace sp
