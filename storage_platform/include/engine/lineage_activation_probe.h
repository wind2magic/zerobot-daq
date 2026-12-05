#pragma once

/**
 * @file lineage_activation_probe.h
 * @brief P4 **B2.1**：激活前逐成员显式域质询/应答的**纯本地**判据（header-only，无生产调用者）。
 *
 * 本文件只冻结“质询—应答的形状”与“全员是否肯定”这一**纯函数**结论，不改任何生产路径：
 * 不登记 op、不接入提交门控/Raft/apply、不写键、不访问网络/时钟/磁盘、不改 cv 或其广播。
 * 没有生产调用者包含它时，它不改变任何行为。“全员肯定”只是后续阶段发起 append 的必要非充分
 * 条件，本文件**不**激活任何能力。
 *
 * 与冻结 proto 的一一对应（本文件是并行契约定稿；proto 在另一条泳道）：
 * - `ProbeToken`：leader 任期、leader 代际、conf_index 与有序角色集；
 * - `ProbeChallenge`：请求 nonce、期望应答节点 ID、期望令牌；
 * - `ProbeVerdict`：`kUnspecified` / `kAffirmative` / `kUnsupported` / `kInconclusive`；
 * - `ProbeResponse`：结论 + 原样回显的质询 + 应答节点 ID 与实例 incarnation；
 * - `ProbeExchange`：期望质询、可选应答、以及“对端身份已由**将来的**严格 TLS 客户端在同一次
 *   调用中核验”的布尔。
 *
 * 关于 `m_bExpectedPeerIdentityVerified`：它**只能**由将来的严格 TLS 客户端依据真实握手在同一
 * 次调用中置位，绝**不能**来自 proto 或任何对端自报字段。本文件不实现、不校验 TLS；它只是把
 * 这一事实当作输入，并在逻辑上要求为真，见 `allMembersAffirmed`。
 *
 * 本文件是**质询/形状**决策，不是传输方案：TLS/incarnation 的密码学验证、重放防护时钟、
 * 实例安全生产均不在本文件内，也未由此得到证明。
 *
 * 不符合契约的输入返回 false，不留部分状态、无策略缓存/豁免。
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "engine/lineage_cv13.h"  // 复用 ID/角色集的“安全边缘”校验，避免口径分叉。

namespace sp {
namespace engine {
namespace lineage_activation_probe {

namespace line_cv13_detail = lineage_cv13::detail;

/**
 * @brief 期望令牌：一次质询所绑定的领导者身份与成员配置。
 *
 * 默认全零。**驱动判据**要求 `m_u64LeaderTerm != 0` 且 `m_u64LeaderEpoch != 0`（未知不能被
 * 当作与未知相等）；`m_u64ConfIndex` 允许为 0（播种配置是合法已提交身份，夹具据此构造）。
 * 角色集按原始字节字典序**已排序且唯一**、voters 非空、跨角色不交叠、合计 ≤512，ID 走与
 * cv13 编解码同一套安全边缘（合法 UTF-8、1..128 字节、无逗号、无首尾 Unicode 空白，不做任何
 * 规范化）。
 */
struct ProbeToken {
    uint64_t m_u64LeaderTerm = 0;
    uint64_t m_u64LeaderEpoch = 0;
    uint64_t m_u64ConfIndex = 0;
    std::vector<std::string> m_vVoters;
    std::vector<std::string> m_vLearners;
};

/** @brief 质询：请求 nonce、期望应答节点 ID 与期望令牌。 */
struct ProbeChallenge {
    std::string m_strNonce;
    std::string m_strExpectedNodeId;
    ProbeToken m_token;
};

/** @brief 应答结论；`kUnspecified` 是默认无效值，绝不等同肯定。 */
enum class ProbeVerdict {
    kUnspecified = 0,
    kAffirmative,
    kUnsupported,
    kInconclusive,
};

/** @brief 应答：结论 + 原样回显的质询 + 应答节点 ID 与实例 incarnation。 */
struct ProbeResponse {
    ProbeVerdict m_eVerdict = ProbeVerdict::kUnspecified;
    ProbeChallenge m_challenge;
    std::string m_strResponderNodeId;
    std::string m_strResponderIncarnation;
};

/**
 * @brief 单个期望成员的交换。
 *
 * `m_bExpectedPeerIdentityVerified` 只由将来的严格 TLS 客户端在同一次调用中置真；本文件
 * 不实现 TLS，也绝不从 `m_optResponse` 或 proto 中推断该值。
 */
struct ProbeExchange {
    ProbeChallenge m_expected;
    std::optional<ProbeResponse> m_optResponse;
    bool m_bExpectedPeerIdentityVerified = false;
};

namespace detail {

/** @brief 小写十六进制 32 字符（nonce / 实例 incarnation 形状）。不做大小写或其它规范化。 */
inline bool isLowerHex32(std::string_view vText) {
    if (vText.size() != 32) return false;
    for (const char ch : vText) {
        const bool bOk = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
        if (!bOk) return false;
    }
    return true;
}

/** @brief 令牌驱动判据：term/epoch 非零、conf_index 任意、角色集走 cv13 的安全边缘。 */
inline bool isUsableToken(const ProbeToken &token) {
    if (token.m_u64LeaderTerm == 0 || token.m_u64LeaderEpoch == 0) return false;
    return line_cv13_detail::isValidRoleSets(token.m_vVoters, token.m_vLearners);
}

/** @brief 两个令牌的全部字段（含角色集：已排序唯一，故可直接按序比较）逐项相等。 */
inline bool sameToken(const ProbeToken &lhs, const ProbeToken &rhs) {
    return lhs.m_u64LeaderTerm == rhs.m_u64LeaderTerm &&
           lhs.m_u64LeaderEpoch == rhs.m_u64LeaderEpoch &&
           lhs.m_u64ConfIndex == rhs.m_u64ConfIndex && lhs.m_vVoters == rhs.m_vVoters &&
           lhs.m_vLearners == rhs.m_vLearners;
}

/** @brief 质询逐项相等（nonce、期望节点、令牌）。 */
inline bool sameChallenge(const ProbeChallenge &lhs, const ProbeChallenge &rhs) {
    return lhs.m_strNonce == rhs.m_strNonce &&
           lhs.m_strExpectedNodeId == rhs.m_strExpectedNodeId && sameToken(lhs.m_token, rhs.m_token);
}

/**
 * @brief 参与者的规范身份集合（voters ∪ learners），已排序唯一、合计 ≤512。
 * @return 合法时写入 `vOut`（有界副本）；否则 false。
 */
inline bool participantRoster(const ProbeToken &token, std::vector<std::string> *vOut) {
    // 预算先行（安全算术，避免 size 相加溢出）：voters 非空且合计 ≤512 已在 isValidRoleSets 内判。
    if (!line_cv13_detail::isValidRoleSets(token.m_vVoters, token.m_vLearners)) return false;
    vOut->clear();
    vOut->reserve(token.m_vVoters.size() + token.m_vLearners.size());
    vOut->insert(vOut->end(), token.m_vVoters.begin(), token.m_vVoters.end());
    vOut->insert(vOut->end(), token.m_vLearners.begin(), token.m_vLearners.end());
    std::sort(vOut->begin(), vOut->end());
    return true;
}

/** @brief 期望质询自身是否合规：可用令牌、期望节点在名册内、nonce 为 lowercase-hex32。 */
inline bool isWellFormedExpected(const ProbeChallenge &challenge,
                                 const std::vector<std::string> &vRoster) {
    if (!line_cv13_detail::isValidNodeId(challenge.m_strExpectedNodeId)) return false;
    if (std::find(vRoster.begin(), vRoster.end(), challenge.m_strExpectedNodeId) == vRoster.end()) {
        return false;
    }
    return isLowerHex32(challenge.m_strNonce);
}

}  // namespace detail

/**
 * @brief 全成员是否**都**对该次激活质询给出绑定有效的肯定（纯本地 fail-closed 判据）。
 *
 * 判定顺序（任一项不满足即 false，无策略豁免、无时钟/网络/磁盘）：
 * 1. `tokenNow` 驱动判据（term/epoch 非零、conf_index 任意、角色集安全边缘）。
 * 2. `vExchanges` 数量**恰等于**参与人数（voters+learners，≤512）；每个名册成员**恰好出现一次**
 *    （含本节点自身：自身同样需一条独立交换，本函数不提供“可信自身”捷径）。
 * 3. 每条交换：期望质询合规且**与 `tokenNow` 令牌完全一致**（角色集已排序唯一，按序比较）；
 *    `m_bExpectedPeerIdentityVerified` 为真（仅由将来的严格 TLS 客户端置位）；应答存在。
 * 4. 应答：`kAffirmative`；**完整回显**与期望质询逐项相等（nonce/期望节点/令牌）；应答节点 ID
 *    精确等于期望节点；incarnation 为 lowercase-hex32。
 * 5. 队列内 nonce 两两不同（同一次发起的成员请求复用 nonce 视为重放风险，整体拒绝）。
 *
 * 全程只做有界比较（名册 ≤512、ID/nonce/incarnation 已有字节上限，来自 cv13 的安全边缘
 * 与固定 32 字节），不做排序/复制之外的昂贵操作，输入过大即按预算判失败。
 *
 * @note 通过本函数**只**说明“形状与绑定成立”，不表示 TLS/incarnation 已被本文件验证，
 *       也不表示会话已被接受或能力已激活。
 */
inline bool allMembersAffirmed(const ProbeToken &tokenNow,
                               const std::vector<ProbeExchange> &vExchanges) {
    if (!detail::isUsableToken(tokenNow)) return false;
    std::vector<std::string> vRoster;
    if (!detail::participantRoster(tokenNow, &vRoster)) return false;
    // 交换数必须恰好等于参与人数（不多不少）：预先判，避免后续按成员查找时做任何放大。
    if (vExchanges.size() != vRoster.size()) return false;

    // 每个成员恰好一次：按名册顺序逐一在交换里查找唯一匹配的期望节点。名册已排序唯一，
    // 交换数 == 名册数，因此“每个成员存在且每个交换都归属名册内成员且不重复”等价于双射。
    std::vector<bool> vMatched(vExchanges.size(), false);
    for (const std::string &strMember : vRoster) {
        std::size_t nFound = 0;
        std::size_t nAt = 0;
        for (std::size_t nIndex = 0; nIndex < vExchanges.size(); ++nIndex) {
            if (vExchanges[nIndex].m_expected.m_strExpectedNodeId == strMember) {
                ++nFound;
                nAt = nIndex;
            }
        }
        if (nFound != 1) return false;  // 缺失或重复（>1）即拒绝
        vMatched[nAt] = true;
    }
    for (const bool bMatched : vMatched) {
        if (!bMatched) return false;  // 出现名册外的期望节点（交换数相同但成员不匹配）
    }

    // 逐交换：期望合规、令牌绑定当前、身份已由将来的严格 TLS 客户端核验、应答肯定且回显精确。
    std::vector<std::string> vNonces;
    vNonces.reserve(vExchanges.size());
    for (const ProbeExchange &exchange : vExchanges) {
        const ProbeChallenge &expected = exchange.m_expected;
        if (!detail::isWellFormedExpected(expected, vRoster)) return false;
        if (!detail::sameToken(expected.m_token, tokenNow)) return false;
        if (!exchange.m_bExpectedPeerIdentityVerified) return false;
        if (!exchange.m_optResponse.has_value()) return false;
        const ProbeResponse &response = *exchange.m_optResponse;
        if (response.m_eVerdict != ProbeVerdict::kAffirmative) return false;
        if (!detail::sameChallenge(response.m_challenge, expected)) return false;
        if (response.m_strResponderNodeId != expected.m_strExpectedNodeId) return false;
        if (!detail::isLowerHex32(response.m_strResponderIncarnation)) return false;
        vNonces.push_back(expected.m_strNonce);
    }
    // 队列内 nonce 两两不同（同一次发起不应复用 nonce）。
    std::sort(vNonces.begin(), vNonces.end());
    if (std::adjacent_find(vNonces.begin(), vNonces.end()) != vNonces.end()) return false;
    return true;
}

}  // namespace lineage_activation_probe
}  // namespace engine
}  // namespace sp
