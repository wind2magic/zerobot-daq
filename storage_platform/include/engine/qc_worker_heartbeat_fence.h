#pragma once

/**
 * @file qc_worker_heartbeat_fence.h
 * @brief Leader 本地 QC Worker 心跳提议前的内存准入保护（header-only，未接线）。
 *
 * 约束：
 *   - 只消费调用方已核验的项目、账户、实际本地 Leader 任期和单调时钟；不读网络/
 *     RocksDB/wall-clock，不认证、不判定持久化资格，也不提交 Raft 命令。
 *   - 调用方必须先完成认证与持久化资格/节奏检查，再在提议前调用本模块；本模块只补充
 *     Leader 本地的突发与重复追加保护，不能替代持久化判定。
 *   - 每个 (project, account) 在 30s（含 30s 边界）内最多准入一次；被拒绝的请求
 *     不消耗令牌，也不改变该账户的准入时刻。
 *   - Leader 全局令牌桶容量 8、每秒补充 4；只在同一任期内有效。首次观测到更高的
 *     实际本地任期时重新起算任期并清空旧记账；更低或相同任期不能重置预算，回退的
 *     单调 tick 也不能重置。
 *   - 只为已准入请求保留记账；记账在 30s 后过期并可回收。行数上限 256；达到上限
 *     时只回收已过期行，绝不驱逐仍在阻断窗口内的活行来放行新请求。
 *   - 准入即预约：提议结果未知/超时时调用方不得假设保护已释放；记账保留到 30s
 *     自然过期。本模块不提供提前释放接口，未知结果保留预约是失败关闭语义。
 *   - 内部互斥量串行化同一 guard 的检查和记账；调用方无需再包一层锁，也不应复制
 *     本对象后分别使用。
 */

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>

namespace sp::engine {

/// 同一 (project, account) 两次准入之间的最小间隔；恰好 30s 允许再次准入。
inline constexpr std::int64_t kQcWorkerHeartbeatFenceMinAdmissionIntervalMs =
    30 * 1000;
/// Leader 全局令牌桶的突发容量（令牌数）。
inline constexpr std::int64_t kQcWorkerHeartbeatFenceBurstTokens = 8;
/// Leader 全局令牌桶的补充速率（令牌/秒）。
inline constexpr std::int64_t kQcWorkerHeartbeatFenceRefillTokensPerSecond = 4;
/// 已准入账户记账的硬上限；超过时只回收已过期行。
inline constexpr std::size_t kQcWorkerHeartbeatFenceMaxTrackedAccounts = 256;
/// 项目/账户标识的防御性字节上限；不声明身份格式。
inline constexpr std::size_t kQcWorkerHeartbeatFenceMaxIdBytes = 256;

/// 提议前准入结果；只有 `kAdmitted` 允许继续提议。
enum class QcWorkerHeartbeatFenceStatus {
    kAdmitted = 0,
    /// 项目/账户/任期/单调时刻不合法。
    kInvalidRequest,
    /// 任期低于当前已观测任期，不能降低当前预算或时钟基线。
    kStaleTerm,
    /// 单调时刻回退到当前 guard 已观测值之前。
    kClockRegressed,
    /// 同账户仍在 30s 最小准入间隔内。
    kRefreshTooSoon,
    /// Leader 全局令牌桶当前没有足够令牌。
    kRateLimited,
    /// 记账已满且没有可回收的过期行。
    kCapacityFull,
};

/// 小结果对象；不携带账户、正文或认证信息。
struct QcWorkerHeartbeatFenceResult {
    QcWorkerHeartbeatFenceStatus m_eStatus =
        QcWorkerHeartbeatFenceStatus::kInvalidRequest;

    bool admitted() const noexcept {
        return m_eStatus == QcWorkerHeartbeatFenceStatus::kAdmitted;
    }
};

/**
 * @brief Leader 本地 QC Worker 心跳提议前的准入与记账。
 *
 * 同一对象被多个提议线程共享；所有公开方法在内部互斥量下执行。任期与单调时刻由
 * 调用方显式传入，便于测试和复用同一可信单调时钟。
 */
class QcWorkerHeartbeatFence {
public:
    QcWorkerHeartbeatFence() = default;
    QcWorkerHeartbeatFence(const QcWorkerHeartbeatFence &) = delete;
    QcWorkerHeartbeatFence &operator=(const QcWorkerHeartbeatFence &) = delete;

    /**
     * @brief 尝试为准入记账并取得一次提议许可。
     * @param strProjectId       调用方已认证的项目标识。
     * @param strAccountId       调用方已认证的 program 账户标识。
     * @param u64Term            调用方核验的实际本地 Leader 任期；必须为正。
     * @param i64NowMonotonicMs  同一 Leader 单调时钟上的当前毫秒；不得回退。
     * @return 准入结果；只有 `kAdmitted` 时才应继续构造并提议命令。
     * @note 首次观测某个更高任期时，以本次 `i64NowMonotonicMs` 作为任期起点并重置
     *       全局令牌桶与账户记账；更低/相同任期不会重置任何预算。
     */
    QcWorkerHeartbeatFenceResult tryAdmit(const std::string &strProjectId,
                                          const std::string &strAccountId,
                                          std::uint64_t u64Term,
                                          std::int64_t i64NowMonotonicMs) {
        QcWorkerHeartbeatFenceResult result;
        if (u64Term == 0 || i64NowMonotonicMs < 0 ||
            !validId(strProjectId) || !validId(strAccountId)) {
            result.m_eStatus = QcWorkerHeartbeatFenceStatus::kInvalidRequest;
            return result;
        }

        std::lock_guard<std::mutex> lkGuard(m_mtx);

        if (!m_bTermInitialized) {
            m_u64Term = u64Term;
            m_bTermInitialized = true;
            m_i64TermStartedMonotonicMs = i64NowMonotonicMs;
            m_i64LastObservedMonotonicMs = i64NowMonotonicMs;
            resetTermBudgetLocked(i64NowMonotonicMs);
        } else {
            // 时钟回退不能借换任期重置预算；先拒绝，等调用方给出不回退的时刻。
            if (i64NowMonotonicMs < m_i64LastObservedMonotonicMs) {
                result.m_eStatus = QcWorkerHeartbeatFenceStatus::kClockRegressed;
                return result;
            }
            if (u64Term < m_u64Term) {
                result.m_eStatus = QcWorkerHeartbeatFenceStatus::kStaleTerm;
                return result;
            }
            if (u64Term > m_u64Term) {
                m_u64Term = u64Term;
                m_i64TermStartedMonotonicMs = i64NowMonotonicMs;
                resetTermBudgetLocked(i64NowMonotonicMs);
            }
            m_i64LastObservedMonotonicMs = i64NowMonotonicMs;
        }

        const std::string strKey = makeAccountKey(strProjectId, strAccountId);
        const auto iterAccount = m_mapAdmitted.find(strKey);
        if (iterAccount != m_mapAdmitted.end() &&
            !entryExpired(iterAccount->second, i64NowMonotonicMs)) {
            result.m_eStatus = QcWorkerHeartbeatFenceStatus::kRefreshTooSoon;
            return result;
        }

        // 先回收过期行，再判断容量；活行永不因新请求被驱逐。
        pruneExpiredLocked(i64NowMonotonicMs);
        if (m_mapAdmitted.size() >= kQcWorkerHeartbeatFenceMaxTrackedAccounts) {
            result.m_eStatus = QcWorkerHeartbeatFenceStatus::kCapacityFull;
            return result;
        }

        refillLocked(i64NowMonotonicMs);
        if (m_i64TokensMilli < kAdmissionCostMilliTokens) {
            result.m_eStatus = QcWorkerHeartbeatFenceStatus::kRateLimited;
            return result;
        }
        m_i64TokensMilli -= kAdmissionCostMilliTokens;
        m_mapAdmitted[strKey] = Entry{i64NowMonotonicMs};
        result.m_eStatus = QcWorkerHeartbeatFenceStatus::kAdmitted;
        return result;
    }

    /// 当前已观测任期；尚未观测时为 0。
    std::uint64_t currentTerm() const {
        std::lock_guard<std::mutex> lkGuard(m_mtx);
        return m_u64Term;
    }

    /// 当前任期首次被观测的单调时刻；尚未观测时为 0。
    std::int64_t termStartedMonotonicMs() const {
        std::lock_guard<std::mutex> lkGuard(m_mtx);
        return m_i64TermStartedMonotonicMs;
    }

    /// 仍在跟踪的已准入账户数；包含尚未到 30s 过期的行。
    std::size_t trackedAccountCount() const {
        std::lock_guard<std::mutex> lkGuard(m_mtx);
        return m_mapAdmitted.size();
    }

private:
    friend struct QcWorkerHeartbeatFenceTestPeer;

    struct Entry {
        std::int64_t m_i64LastAdmittedMonotonicMs = 0;
    };

    // 令牌用千分之一令牌为单位，避免浮点误差和“恰好补满”边界抖动。
    static constexpr std::int64_t kTokenScale = 1000;
    static constexpr std::int64_t kAdmissionCostMilliTokens = kTokenScale;
    static constexpr std::int64_t kBurstMilliTokens =
        kQcWorkerHeartbeatFenceBurstTokens * kTokenScale;
    // 4 令牌/秒 = 4 千分之一令牌/毫秒。
    static constexpr std::int64_t kRefillMilliTokensPerMs =
        kQcWorkerHeartbeatFenceRefillTokensPerSecond;

    static bool validId(const std::string &strValue) {
        if (strValue.empty() ||
            strValue.size() > kQcWorkerHeartbeatFenceMaxIdBytes) {
            return false;
        }
        for (unsigned char byValue : strValue) {
            if (byValue < 0x20 || byValue == 0x7F) return false;
        }
        return true;
    }

    static std::string makeAccountKey(const std::string &strProjectId,
                                      const std::string &strAccountId) {
        // 标识已排除控制字符，使用 0x1F 分隔不会与合法 ID 冲突。
        std::string strKey;
        strKey.reserve(strProjectId.size() + 1 + strAccountId.size());
        strKey.append(strProjectId);
        strKey.push_back(static_cast<char>(0x1F));
        strKey.append(strAccountId);
        return strKey;
    }

    static bool entryExpired(const Entry &entry, std::int64_t i64NowMonotonicMs) {
        // 回退的 now 不能让行看起来已过期；保持阻断直到时钟追上。
        return i64NowMonotonicMs >= entry.m_i64LastAdmittedMonotonicMs &&
               i64NowMonotonicMs - entry.m_i64LastAdmittedMonotonicMs >=
                   kQcWorkerHeartbeatFenceMinAdmissionIntervalMs;
    }

    void resetTermBudgetLocked(std::int64_t i64NowMonotonicMs) {
        m_i64TokensMilli = kBurstMilliTokens;
        m_i64LastRefillMonotonicMs = i64NowMonotonicMs;
        m_mapAdmitted.clear();
    }

    void pruneExpiredLocked(std::int64_t i64NowMonotonicMs) {
        for (auto iter = m_mapAdmitted.begin(); iter != m_mapAdmitted.end();) {
            if (entryExpired(iter->second, i64NowMonotonicMs)) {
                iter = m_mapAdmitted.erase(iter);
            } else {
                ++iter;
            }
        }
    }

    void refillLocked(std::int64_t i64NowMonotonicMs) {
        if (i64NowMonotonicMs <= m_i64LastRefillMonotonicMs) return;
        const std::int64_t i64ElapsedMs =
            i64NowMonotonicMs - m_i64LastRefillMonotonicMs;
        const std::int64_t i64MissingMilli =
            kBurstMilliTokens - m_i64TokensMilli;
        if (i64MissingMilli > 0) {
            const std::int64_t i64MsToFull =
                (i64MissingMilli + kRefillMilliTokensPerMs - 1) /
                kRefillMilliTokensPerMs;
            if (i64ElapsedMs >= i64MsToFull) {
                m_i64TokensMilli = kBurstMilliTokens;
            } else {
                // 未补满时 elapsed 必然小于 2000ms，乘 4 不溢出。
                m_i64TokensMilli += i64ElapsedMs * kRefillMilliTokensPerMs;
            }
        }
        m_i64LastRefillMonotonicMs = i64NowMonotonicMs;
    }

    mutable std::mutex m_mtx;
    std::uint64_t m_u64Term = 0;
    bool m_bTermInitialized = false;
    std::int64_t m_i64TermStartedMonotonicMs = 0;
    std::int64_t m_i64LastObservedMonotonicMs = 0;
    std::int64_t m_i64TokensMilli = kBurstMilliTokens;
    std::int64_t m_i64LastRefillMonotonicMs = 0;
    std::unordered_map<std::string, Entry> m_mapAdmitted;
};

}  // namespace sp::engine
