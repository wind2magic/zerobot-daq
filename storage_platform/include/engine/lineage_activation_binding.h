#pragma once

/**
 * @file lineage_activation_binding.h
 * @brief P4 B3.3：把已校验的激活记录绑定到**调用方提供的同一视图**内的日志条目与前置配置。
 *
 * 纯关系判定（header-only）：无 DB/Raft 句柄、无时钟、不读盘、不写状态、无策略位。
 *
 * ## 能证明什么
 *
 * 只证明"调用方交来的三份本地输入彼此一致"：
 * 1. 成对键（证明 + 水位）形状合法（复用 `lineage_activation_pair::inspect`，不重复解析）；
 * 2. 证明里的 `entry_index`/`entry_term` 精确等于给定物理条目，也与历史上下文一致；
 * 3. 给定条目**携带的规范载荷字节**与证明记录的规范载荷逐字节相同；
 * 4. 前置配置是**已提交且早于该条目**的真实配置，且其 `conf_index` 与角色集合与载荷一致。
 *
 * ## 不能证明什么（不得据此声称）
 *
 * - **来源不可验证**：谁写了这些键、是否来自可信来源，本文件无从判断。
 * - **不排除 ABA**：中间出现 pending→rollback→再提交的序列，即使前后状态相同也无法发现。
 * - **不是原子观测**：三份输入是否来自同一时刻，取决于调用方；本函数不加锁、不重读。
 * - 不比对"最新/当前"配置，也不因为目标之后又有更新而拒绝（那不是本函数的口径）。
 *
 * ## 适用调用方
 *
 * 只适合**密封的 scratch 夹具**，或将来经单独评审的"单一静默视图"读取路径。
 * 当前**没有**生产消费者：不进入启动、apply、RPC 或任何运行时判定。
 *
 * @note 前置配置的 `conf_index == 0`（播种夹具）**不**足以在此构成绑定：形状层允许 0，
 *       但绑定要求**正的** `conf_index`，且 `committed_index == conf_index < entry_index`。
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "engine/lineage_activation_pair.h"
#include "engine/lineage_cv13.h"
#include "engine/raftlog.h"

namespace sp {
namespace engine {
namespace lineage_activation_binding {

/** @brief 绑定判定结果。只有 `kMatchesRetainedEntry` 表示三份输入彼此一致。 */
enum class BindingVerdict {
    kMatchesRetainedEntry,   // 全部一致（仍不证明来源/原子性）
    kPairNotShapeValid,      // 成对键本身形状不合法
    kEvidenceUnavailable,   // 读取失败，或条目/上下文缺失（不猜测原因）
    kIndexMismatch,          // 证明/上下文/条目的索引不一致
    kTermMismatch,           // 证明/上下文/条目的任期不一致
    kPayloadMismatch,        // 日志条目携带的规范载荷字节与证明不同（含非规范等价）
    kPredecessorMismatch,    // 前置配置不满足已提交/早于条目/与载荷一致
};

namespace detail {

/** @brief 是否有界（沿用 cv13 的角色/ID 预算，避免无界复制）。 */
inline bool roleSetsWithinBudget(const std::vector<std::string> &vVoters,
                                 const std::vector<std::string> &vLearners) {
    if (vVoters.empty() || vVoters.size() > lineage_cv13::kMaxRoleEntries ||
        vLearners.size() > lineage_cv13::kMaxRoleEntries - vVoters.size()) {
        return false;
    }
    for (const std::vector<std::string> *pRoleSet : {&vVoters, &vLearners}) {
        for (const std::string &strId : *pRoleSet) {
            if (strId.empty() || strId.size() > lineage_cv13::kMaxNodeIdBytes) return false;
        }
    }
    return true;
}

/**
 * @brief 角色集合按**集合相等**比较（顺序无关）。
 *
 * - 只对调用方已证明有界的向量做有界副本排序（≤512 项、每项 ≤128 字节）。
 * - 长度必须先相等：重复项不会因排序而消失，交叉角色也不混比。
 */
inline bool sameRoleSet(const std::vector<std::string> &vLeft,
                        const std::vector<std::string> &vRight) {
    if (vLeft.size() != vRight.size()) return false;
    if (vLeft == vRight) return true;
    std::vector<std::string> vSortedLeft = vLeft;
    std::vector<std::string> vSortedRight = vRight;
    std::sort(vSortedLeft.begin(), vSortedLeft.end());
    std::sort(vSortedRight.begin(), vSortedRight.end());
    return vSortedLeft == vSortedRight;
}

/**
 * @brief 日志条目携带的载荷是否**逐字节**等于记录的规范载荷。
 *
 * 保守口径：只做精确字节比较，**不**重新解析条目载荷（那会对无界数据做解析），
 * 因此"语义等价但非规范"的条目一律判为不匹配。
 */
inline bool entryCarriesCanonicalPayload(const std::string &strEntryPayload,
                                         const std::string &strCanonicalPayload) {
    if (strCanonicalPayload.empty()) return false;
    if (strEntryPayload.size() != strCanonicalPayload.size()) return false;
    return std::string_view(strEntryPayload) == std::string_view(strCanonicalPayload);
}

}  // namespace detail

/**
 * @brief 把已校验的成对键绑定到给定日志条目与历史前瞻上下文（纯关系判定）。
 *
 * 判定顺序（先命中者胜）：
 * 1. `inspect(proof, watermark)` 报读取失败时返回 `kEvidenceUnavailable`；其它非形状有效的结果
 *    返回 `kPairNotShapeValid`。
 * 2. `pEntry`/`pContext` 任一为空 ⇒ `kEvidenceUnavailable`（不猜测是哪一个缺席）。
 * 3. 证明、物理条目、上下文的 `index`/`term` 必须三者相等 ⇒ 否则 `kIndexMismatch` /
 *    `kTermMismatch`。
 * 4. 条目载荷必须逐字节等于记录的规范载荷 ⇒ 否则 `kPayloadMismatch`。
 * 5. 前置配置：已播种、`0 < conf_index == committed_index < entry_index`、
 *    载荷 `conf_index` 与之相等、角色集合（voters/learners 分别）集合相等 ⇒
 *    否则 `kPredecessorMismatch`。
 *
 * @return 全部一致时 `kMatchesRetainedEntry`；任何不一致失败关闭。
 * @note 参数只读且不持有；`pEntry`/`pContext` 的生存期由调用方保证。
 */
inline BindingVerdict verify(lineage_activation_pair::RawKey proof,
                             lineage_activation_pair::RawKey watermark, const LogEntry *pEntry,
                             const RaftLog::HistoricalApplyContext *pContext) {
    // 1) 成对键形状：与 B3.1 同一次解析，成功才有记录。
    const lineage_activation_pair::PairInspection inspection =
        lineage_activation_pair::inspect(proof, watermark);
    if (inspection.m_eVerdict == lineage_activation_pair::PairVerdict::kReadError) {
        return BindingVerdict::kEvidenceUnavailable;
    }
    if (inspection.m_eVerdict != lineage_activation_pair::PairVerdict::kActivationPairShapeValid ||
        !inspection.m_optRecord.has_value()) {
        return BindingVerdict::kPairNotShapeValid;
    }
    const lineage_activation_pair::ActivationRecord &record = *inspection.m_optRecord;
    // 2) 证据存在性：缺失即通用不可用。
    if (pEntry == nullptr || pContext == nullptr) {
        return BindingVerdict::kEvidenceUnavailable;
    }
    // 3) 索引/任期三方一致（证明的索引/任期已在形状层保证非零）。
    if (record.m_u64EntryIndex != pEntry->m_u64Index ||
        record.m_u64EntryIndex != pContext->m_u64EntryIndex) {
        return BindingVerdict::kIndexMismatch;
    }
    if (record.m_u64EntryTerm != pEntry->m_u64Term ||
        record.m_u64EntryTerm != pContext->m_u64EntryTerm) {
        return BindingVerdict::kTermMismatch;
    }
    // 4) 条目载荷必须**精确**等于记录的规范载荷（不重新解析条目内容）。
    if (!detail::entryCarriesCanonicalPayload(pEntry->m_strPayload,
                                              record.m_strCanonicalPayload)) {
        return BindingVerdict::kPayloadMismatch;
    }
    // 5) 前置配置：已提交、为正、早于条目、与载荷的配置身份/角色集一致。
    const RaftConfState &predecessor = pContext->m_predecessorConf;
    if (!predecessor.m_bSeeded || predecessor.m_u64ConfIndex == 0 ||
        predecessor.m_u64CommittedIndex != predecessor.m_u64ConfIndex ||
        predecessor.m_u64ConfIndex >= record.m_u64EntryIndex) {
        return BindingVerdict::kPredecessorMismatch;
    }
    if (record.m_payload.m_u64ConfIndex != predecessor.m_u64ConfIndex) {
        return BindingVerdict::kPredecessorMismatch;
    }
    // 预算先行：超限即不匹配（不为坏配置做无界复制/排序）。
    if (!detail::roleSetsWithinBudget(predecessor.m_vVoters, predecessor.m_vLearners) ||
        !detail::roleSetsWithinBudget(record.m_payload.m_vVoters,
                                      record.m_payload.m_vLearners)) {
        return BindingVerdict::kPredecessorMismatch;
    }
    if (!detail::sameRoleSet(predecessor.m_vVoters, record.m_payload.m_vVoters) ||
        !detail::sameRoleSet(predecessor.m_vLearners, record.m_payload.m_vLearners)) {
        return BindingVerdict::kPredecessorMismatch;
    }
    return BindingVerdict::kMatchesRetainedEntry;
}

}  // namespace lineage_activation_binding
}  // namespace engine
}  // namespace sp
