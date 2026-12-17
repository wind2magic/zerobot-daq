#pragma once

/**
 * @file qc_worker_readiness.h
 * @brief QC Worker 就绪计数的纯决策核心（header-only，未接线）。
 *
 * 边界：
 *   - 只消费调用方已经解析、项目隔离并固定时点的单条“已接受心跳”和可信时钟；
 *     不读 HTTP/Raft/RocksDB/Blob，不提交命令，不读真实时钟，不写任何注册表。
 *   - 持久化模型是每个在册账户至多一条已接受心跳。调用方按登记账户提供可选的
 *     last row；30s（含 30s 边界）最小刷新节奏由 ingress/adapter 原子执行，本模块
 *     不接受历史列表，也不重建刷新间隔或按报告条数排序。
 *   - 登记是项目级 opt-in：最多 16 个已存在的 program 账户；计数按账户去重。
 *     没有有效登记（未 opt-in/已停用）不能声称已知 0。
 *   - 一次被接受的心跳在 `kQcWorkerReadinessReportTtlMs` 内有效，但不得超过该会话
 *     凭据的绝对到期时刻。报告年龄使用 Leader 单调时钟；凭据到期使用当前 wall-clock。
 *     两个边界都按“恰好到期即失效”处理。
 *   - 先比较登记代次与 Leader 任期，再做单调时钟比较：上一任期的单调 tick 来自
 *     另一台主机，与当前 Leader 的时钟没有可比关系，不能因此永久判为未知。
 *   - 登记代次不符的旧行不计数；上一任期的心跳不计数，并触发换主保护：当前 Leader
 *     任期起点起整整一个 TTL 内保持未知，除非所有在册账户的旧行都被当前任期心跳
 *     替换。旧任期行即使 tick 很大也不会阻止 TTL 到期后的恢复。
 *   - 已知撤销/未授权会话可以确定排除（已知非匹配，不计数）；认证未知仍返回未知。
 *     有效但能力不兼容的声明同样按已知非匹配排除；能力未知返回未知。
 *   - 认证、能力、登记状态或时钟无法解析，以及配置 pause/非法/不匹配时返回未知；
 *     只有对有效登记集合的完整判定才返回已知计数（0..16）。
 *
 * 时钟约定：`m_i64NowMonotonicMs`、心跳的 `m_i64ObservedMonotonicMs` 与
 * `m_i64CurrentTermStartedMonotonicMs` 必须来自同一个 Leader 单调时钟；凭据到期是
 * 绝对 wall-clock（`m_i64NowWallMs` / `m_i64CredentialExpiresWallMs`）。调用方负责
 * 在进入本模块前把会话状态、项目授权与能力匹配解析成 typed 值；本模块不做时间换算。
 */

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace sp::engine {

/// 单条被接受心跳的最大有效期；恰好到期即失效。
inline constexpr std::int64_t kQcWorkerReadinessReportTtlMs = 90 * 1000;
/// 项目 opt-in 登记的最大账户数。
inline constexpr std::size_t kQcWorkerReadinessMaxEnrolledAccounts = 16;
/// 项目/账户标识的防御性字节上限；不声明身份格式。
inline constexpr std::size_t kQcWorkerReadinessMaxIdBytes = 256;

/// 项目 QC 配置的调用方判定；只有有效激活配置可产生已知计数。
enum class QcWorkerReadinessConfigState {
    kActive = 0,
    /// 未 opt-in / 已停用：不能声称“已知 0”。
    kDisabled = 1,
    /// 提交暂停：状态不可用。
    kPaused = 2,
    /// 配置正文非法：状态不可用。
    kInvalid = 3,
    /// 激活/配置或能力要求不一致：状态不可用。
    kMismatch = 4,
};

/// 调用方用现有能力匹配得到的 typed 结果；本模块不重复匹配算法。
enum class QcWorkerReadinessCapability {
    kUnknown = 0,
    kCompatible = 1,
    kIncompatible = 2,
};

/// 调用方对心跳所绑定会话/项目授权的判定。
enum class QcWorkerReadinessAuthState {
    kUnknown = 0,
    kValid = 1,
    /// 已知撤销：确定排除，不使整个结果未知。
    kRevoked = 2,
    /// 已知无项目授权：确定排除，不使整个结果未知。
    kNotGranted = 3,
};

/// 单个在册账户最近一次被接受的心跳（持久化至多一条）。
struct QcWorkerReadinessHeartbeat {
    std::uint64_t m_u64EnrollmentGeneration = 0;
    std::uint64_t m_u64LeaderTerm = 0;
    /// Leader 单调时钟上的受理时刻；仅当前任期需要、且必须不晚于 now。
    std::int64_t m_i64ObservedMonotonicMs = 0;
    /// 凭据绝对到期是否已解析；未解析且 TTL 未到时无法确认可计数。
    bool m_bCredentialExpiryResolved = false;
    /// 凭据绝对到期（wall-clock）；恰好到期即失效。
    std::int64_t m_i64CredentialExpiresWallMs = 0;
    QcWorkerReadinessAuthState m_eAuth = QcWorkerReadinessAuthState::kUnknown;
    QcWorkerReadinessCapability m_eCapability = QcWorkerReadinessCapability::kUnknown;
};

/// 一个已登记 program 账户及其可选 last row；没有心跳表示尚未观察到。
struct QcWorkerReadinessEnrolledAccount {
    std::string m_strAccountId;
    bool m_bHasHeartbeat = false;
    QcWorkerReadinessHeartbeat m_sHeartbeat;
};

/// 一次项目 opt-in 登记；账户列表是唯一的在册集合。
struct QcWorkerReadinessEnrollment {
    std::string m_strProjectId;
    /// 登记代次；必须为正。心跳代次不等即视为旧登记，不计数。
    std::uint64_t m_u64Generation = 0;
    /// 已存在的 program 账户；最多 16 个且不得重复。
    std::vector<QcWorkerReadinessEnrolledAccount> m_vAccounts;
};

/// 纯判定输入；所有字段由调用方在进入本模块前核对。
struct QcWorkerReadinessInput {
    QcWorkerReadinessConfigState m_eConfig = QcWorkerReadinessConfigState::kDisabled;
    QcWorkerReadinessEnrollment m_enrollment;
    /// 当前 Leader 任期；必须为正。
    std::uint64_t m_u64LeaderTerm = 0;
    std::int64_t m_i64NowMonotonicMs = 0;
    std::int64_t m_i64NowWallMs = 0;
    /// 当前任期的单调起始时刻；仅换主保护需要，无上一任期证据时可缺省。
    std::int64_t m_i64CurrentTermStartedMonotonicMs = 0;
};

/// 判定结果；`m_optCompatibleWorkers` 只在 `m_bKnown` 为真时有值。
struct QcWorkerReadinessDecision {
    bool m_bKnown = false;
    std::optional<std::size_t> m_optCompatibleWorkers;
    /// 未知原因稳定码；已知时为空串。
    std::string m_strReason;
};

inline constexpr char kQcWorkerReadinessReasonDisabled[] = "worker_readiness_disabled";
inline constexpr char kQcWorkerReadinessReasonPaused[] = "worker_readiness_paused";
inline constexpr char kQcWorkerReadinessReasonConfigInvalid[] =
    "worker_readiness_config_invalid";
inline constexpr char kQcWorkerReadinessReasonConfigMismatch[] =
    "worker_readiness_config_mismatch";
inline constexpr char kQcWorkerReadinessReasonEnrollmentInvalid[] =
    "worker_readiness_enrollment_invalid";
inline constexpr char kQcWorkerReadinessReasonLeaderUnresolved[] =
    "worker_readiness_leader_unresolved";
inline constexpr char kQcWorkerReadinessReasonClockUnresolved[] =
    "worker_readiness_clock_unresolved";
inline constexpr char kQcWorkerReadinessReasonStateUnresolved[] =
    "worker_readiness_state_unresolved";
inline constexpr char kQcWorkerReadinessReasonTermTransition[] =
    "worker_readiness_term_transition";
inline constexpr char kQcWorkerReadinessReasonAuthUnresolved[] =
    "worker_readiness_auth_unresolved";
inline constexpr char kQcWorkerReadinessReasonCapabilityUnresolved[] =
    "worker_readiness_capability_unresolved";

namespace detail {

inline bool validQcWorkerReadinessId(const std::string &strValue) {
    if (strValue.empty() || strValue.size() > kQcWorkerReadinessMaxIdBytes) return false;
    for (unsigned char byValue : strValue) {
        if (byValue < 0x20 || byValue == 0x7F) return false;
    }
    return true;
}

inline QcWorkerReadinessDecision unknownQcWorkerReadiness(const char *szReason) {
    QcWorkerReadinessDecision decision;
    decision.m_bKnown = false;
    decision.m_optCompatibleWorkers.reset();
    decision.m_strReason = szReason;
    return decision;
}

}  // namespace detail

/**
 * @brief 计算项目 QC Worker 就绪计数。
 *
 * 每个在册账户只读取一条已接受心跳。先按登记代次、再按 Leader 任期过滤并处理换主
 * 保护，只有当前任期的心跳才进入单调时钟/有效期/认证/能力判定；同一账户最多计 1。
 * 已知撤销/未授权和非兼容声明按确定非匹配排除。任何无法可靠解释的输入都失败关闭
 * 为未知，不把“读不到”当成 0，也不让上一任期的单调 tick 污染当前任期。
 */
inline QcWorkerReadinessDecision evaluateQcWorkerReadiness(
    const QcWorkerReadinessInput &input) {
    switch (input.m_eConfig) {
        case QcWorkerReadinessConfigState::kDisabled:
            return detail::unknownQcWorkerReadiness(kQcWorkerReadinessReasonDisabled);
        case QcWorkerReadinessConfigState::kPaused:
            return detail::unknownQcWorkerReadiness(kQcWorkerReadinessReasonPaused);
        case QcWorkerReadinessConfigState::kInvalid:
            return detail::unknownQcWorkerReadiness(kQcWorkerReadinessReasonConfigInvalid);
        case QcWorkerReadinessConfigState::kMismatch:
            return detail::unknownQcWorkerReadiness(kQcWorkerReadinessReasonConfigMismatch);
        case QcWorkerReadinessConfigState::kActive:
            break;
        default:
            return detail::unknownQcWorkerReadiness(kQcWorkerReadinessReasonStateUnresolved);
    }

    if (input.m_i64NowMonotonicMs <= 0) {
        return detail::unknownQcWorkerReadiness(
            kQcWorkerReadinessReasonClockUnresolved);
    }
    if (input.m_u64LeaderTerm == 0) {
        return detail::unknownQcWorkerReadiness(
            kQcWorkerReadinessReasonLeaderUnresolved);
    }

    const QcWorkerReadinessEnrollment &enrollment = input.m_enrollment;
    if (!detail::validQcWorkerReadinessId(enrollment.m_strProjectId) ||
        enrollment.m_u64Generation == 0 ||
        enrollment.m_vAccounts.size() > kQcWorkerReadinessMaxEnrolledAccounts) {
        return detail::unknownQcWorkerReadiness(
            kQcWorkerReadinessReasonEnrollmentInvalid);
    }
    for (std::size_t nIndex = 0; nIndex < enrollment.m_vAccounts.size(); ++nIndex) {
        const std::string &strAccountId = enrollment.m_vAccounts[nIndex].m_strAccountId;
        if (!detail::validQcWorkerReadinessId(strAccountId)) {
            return detail::unknownQcWorkerReadiness(
                kQcWorkerReadinessReasonEnrollmentInvalid);
        }
        for (std::size_t nPrevious = 0; nPrevious < nIndex; ++nPrevious) {
            if (enrollment.m_vAccounts[nPrevious].m_strAccountId == strAccountId) {
                return detail::unknownQcWorkerReadiness(
                    kQcWorkerReadinessReasonEnrollmentInvalid);
            }
        }
    }

    const std::int64_t i64NowMonotonicMs = input.m_i64NowMonotonicMs;
    std::size_t nCompatibleWorkers = 0;
    bool bPreviousTermEvidence = false;

    for (const QcWorkerReadinessEnrolledAccount &account : enrollment.m_vAccounts) {
        if (!account.m_bHasHeartbeat) continue;
        const QcWorkerReadinessHeartbeat &heartbeat = account.m_sHeartbeat;

        // 代次优先于任何 tick 比较：旧登记行与当前登记无关。
        if (heartbeat.m_u64EnrollmentGeneration != enrollment.m_u64Generation) continue;

        // 任期次之：上一任期的单调 tick 来自别的主机，不能与当前 now 比较。
        if (heartbeat.m_u64LeaderTerm > input.m_u64LeaderTerm) {
            return detail::unknownQcWorkerReadiness(
                kQcWorkerReadinessReasonStateUnresolved);
        }
        if (heartbeat.m_u64LeaderTerm < input.m_u64LeaderTerm) {
            bPreviousTermEvidence = true;
            continue;
        }

        // 只有当前任期的心跳才可使用当前 Leader 的单调时钟。
        if (heartbeat.m_i64ObservedMonotonicMs <= 0 ||
            heartbeat.m_i64ObservedMonotonicMs > i64NowMonotonicMs) {
            return detail::unknownQcWorkerReadiness(
                kQcWorkerReadinessReasonClockUnresolved);
        }
        // 年龄恰好达到 TTL 即失效；过期心跳的认证/能力状态不再影响判定。
        if (i64NowMonotonicMs - heartbeat.m_i64ObservedMonotonicMs >=
            kQcWorkerReadinessReportTtlMs) {
            continue;
        }

        // 已解析且已到期的凭据使心跳直接失效；无需再据其认证/能力状态判未知。
        if (heartbeat.m_bCredentialExpiryResolved &&
            heartbeat.m_i64CredentialExpiresWallMs > 0 &&
            input.m_i64NowWallMs > 0 &&
            input.m_i64NowWallMs >= heartbeat.m_i64CredentialExpiresWallMs) {
            continue;
        }

        // 已知撤销/未授权是确定排除；认证未知才是未知。
        switch (heartbeat.m_eAuth) {
            case QcWorkerReadinessAuthState::kValid:
                break;
            case QcWorkerReadinessAuthState::kRevoked:
            case QcWorkerReadinessAuthState::kNotGranted:
                continue;
            case QcWorkerReadinessAuthState::kUnknown:
                return detail::unknownQcWorkerReadiness(
                    kQcWorkerReadinessReasonAuthUnresolved);
            default:
                return detail::unknownQcWorkerReadiness(
                    kQcWorkerReadinessReasonStateUnresolved);
        }

        // 有效认证下的非兼容声明是已知非匹配；能力未知才是未知。
        switch (heartbeat.m_eCapability) {
            case QcWorkerReadinessCapability::kCompatible:
                break;
            case QcWorkerReadinessCapability::kIncompatible:
                continue;
            case QcWorkerReadinessCapability::kUnknown:
                return detail::unknownQcWorkerReadiness(
                    kQcWorkerReadinessReasonCapabilityUnresolved);
            default:
                return detail::unknownQcWorkerReadiness(
                    kQcWorkerReadinessReasonStateUnresolved);
        }

        // 可计数心跳必须有已解析的未来凭据到期和当前 wall-clock。
        if (!heartbeat.m_bCredentialExpiryResolved ||
            heartbeat.m_i64CredentialExpiresWallMs <= 0) {
            return detail::unknownQcWorkerReadiness(
                kQcWorkerReadinessReasonStateUnresolved);
        }
        if (input.m_i64NowWallMs <= 0) {
            return detail::unknownQcWorkerReadiness(
                kQcWorkerReadinessReasonClockUnresolved);
        }
        ++nCompatibleWorkers;
    }

    if (bPreviousTermEvidence) {
        const std::int64_t i64TermStartedMs =
            input.m_i64CurrentTermStartedMonotonicMs;
        if (i64TermStartedMs <= 0 || i64TermStartedMs > i64NowMonotonicMs) {
            return detail::unknownQcWorkerReadiness(
                kQcWorkerReadinessReasonClockUnresolved);
        }
        // 换主保护：当前任期整整一个 TTL 过去前保持未知；旧 tick 不参与比较。
        if (i64NowMonotonicMs - i64TermStartedMs <
            kQcWorkerReadinessReportTtlMs) {
            return detail::unknownQcWorkerReadiness(
                kQcWorkerReadinessReasonTermTransition);
        }
    }

    QcWorkerReadinessDecision decision;
    decision.m_bKnown = true;
    decision.m_optCompatibleWorkers = nCompatibleWorkers;
    return decision;
}

}  // namespace sp::engine
