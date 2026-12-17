#pragma once

/**
 * @file qc_worker_readiness_store.h
 * @brief QC Worker 就绪登记与单条心跳的 MetaState 持久化原语（未接线）。
 *
 * 边界：
 *   - 只提供“读当前状态 + 构造未来授权 apply 批次写入”的纯存储函数：读取使用
 *     `MetaStateReadSnapshot`，写入只返回 `MetaState::RawWrite`，**不调用** `applyBatch`、
 *     `putRaw` 或任何直接变更。调用方必须把返回的写集合并入父事务。
 *   - 不做会话/项目权限/管理员校验，也不读时钟：账户必须是非管理员且仍有项目
 *     `data.convert` 的判定、会话与登记主体绑定、可信 `now/term` 都由认证入口或 apply
 *     在此之前完成。本模块只校验结构、边界、代次与节奏。
 *   - 项目级 opt-in 登记最多 16 个唯一账户；登记代次为正且只前进。更新是
 *     expected-generation CAS；完全相同的目标状态按 replay 返回空写集合，供 apply 重放。
 *   - 登记显式持久化 `enabled`。disabled 必须携带空账户列表，且与 enabled 空登记不同；
 *     每次 enable/disable 都会前进代次并删除旧心跳行。disabled 项目的心跳永不写入。
 *   - 每个在册账户持久化至多一条已接受心跳。心跳写入要求当前登记代次且账户在册；
 *     30s（含 30s）最小刷新节奏由本模块在写前检查。跨登记代次或上一 Leader 任期的
 *     单调时刻不可比，因此只对同代次、同任期的心跳做节奏与回退检查；其它情况允许覆盖
 *     旧行，由后续决策核心按任期/代次过滤。
 *   - 调用方/ingress 仍必须在提议前执行同一 30s 检查（可复用本 helper 的返回），不能
 *     只依赖 apply 侧结果限制 Raft 追加；apply 侧重放仍需确定性。
 *   - 每次登记更新删除该项目的全部旧心跳行：代次前进后旧行一律失效；删除数量受既有
 *     有界行数限制，不产生无界增长。
 *   - 记录只保存既有会话摘要（64 位小写十六进制），绝不保存 bearer 原文；心跳只带
 *     服务端已核验的 observed/term、绝对凭据到期与有界能力 JSON。
 */

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "common/jsonutil.h"
#include "engine/metastate.h"
#include "engine/qc_worker_readiness.h"

namespace sp::engine {

/// 本项目登记键前缀；变长项目段使用 `encodeSegment`。
inline constexpr char kQcWorkerReadinessStoreEnrollmentPrefix[] =
    "qc/worker-readiness/enrollment/";
/// 本项目单账户心跳键前缀；项目与账户段均使用 `encodeSegment`。
inline constexpr char kQcWorkerReadinessStoreHeartbeatPrefix[] =
    "qc/worker-readiness/heartbeat/";

inline constexpr char kQcWorkerReadinessStoreEnrollmentSchema[] =
    "sp_qc_worker_readiness_enrollment_v1";
inline constexpr char kQcWorkerReadinessStoreHeartbeatSchema[] =
    "sp_qc_worker_readiness_heartbeat_v1";

/// 与决策核心保持同一条登记账户上限。
inline constexpr std::size_t kQcWorkerReadinessStoreMaxEnrolledAccounts =
    kQcWorkerReadinessMaxEnrolledAccounts;
/// 单条心跳能力声明上限；与 presence 声明上限一致。
inline constexpr std::size_t kQcWorkerReadinessStoreMaxCapabilityBytes = 16 * 1024;
/// 单条持久化记录的防御性字节上限。
inline constexpr std::size_t kQcWorkerReadinessStoreMaxRecordBytes = 32 * 1024;
/// 同一账户两次被接受心跳的最小间隔；恰好 30s 允许接受。
inline constexpr std::int64_t kQcWorkerReadinessStoreMinRefreshMs = 30 * 1000;

/// 存储读/构造结果；`kAbsent` 只表示登记键不存在，与损坏严格区分。
enum class QcWorkerReadinessStoreStatus {
    kOk = 0,
    kAbsent,
    kStored,
    kReplayed,
    kInvalidRequest,
    kConflict,
    kRefreshTooSoon,
    kNotEnrolled,
    kDisabled,
    kGenerationMismatch,
    kCorrupt,
    kReadError,
};

const char *qcWorkerReadinessStoreStatusCode(QcWorkerReadinessStoreStatus eStatus);

/** @brief 登记键；项目非法时返回空串。 */
std::string qcWorkerReadinessEnrollmentKey(const std::string &strProjectId);
/** @brief 本项目心跳键前缀；项目非法时返回空串。 */
std::string qcWorkerReadinessHeartbeatPrefix(const std::string &strProjectId);
/** @brief 单账户心跳键；项目或账户非法时返回空串。 */
std::string qcWorkerReadinessHeartbeatKey(const std::string &strProjectId,
                                          const std::string &strAccountId);

/** @brief 已持久化登记；`m_bEnabled=false` 时账户列表必须为空。 */
struct QcWorkerReadinessStoredEnrollment {
    std::string m_strProjectId;
    bool m_bEnabled = false;
    std::uint64_t m_u64Generation = 0;
    std::vector<std::string> m_vAccountIds;

    bool operator==(const QcWorkerReadinessStoredEnrollment &) const = default;
};

/** @brief 已持久化单账户心跳；不包含任何 bearer 原文。 */
struct QcWorkerReadinessStoredHeartbeat {
    std::string m_strProjectId;
    std::string m_strAccountId;
    std::uint64_t m_u64EnrollmentGeneration = 0;
    std::uint64_t m_u64LeaderTerm = 0;
    std::int64_t m_i64ObservedMonotonicMs = 0;
    std::int64_t m_i64CredentialExpiresWallMs = 0;
    std::string m_strSessionDigest;
    Json m_jsCapabilities;

    bool operator==(const QcWorkerReadinessStoredHeartbeat &) const = default;
};

/** @brief 登记 + 有界心跳行的严格读取结果。 */
struct QcWorkerReadinessStoreReadResult {
    QcWorkerReadinessStoreStatus m_eStatus = QcWorkerReadinessStoreStatus::kReadError;
    QcWorkerReadinessStoredEnrollment m_sEnrollment;
    std::vector<QcWorkerReadinessStoredHeartbeat> m_vHeartbeats;
    std::string m_strMessage;
};

/** @brief 登记更新的 CAS 输入；期望代次 0 表示期望键不存在。 */
struct QcWorkerReadinessEnrollmentUpdateRequest {
    std::string m_strProjectId;
    std::uint64_t m_u64ExpectedGeneration = 0;
    std::uint64_t m_u64NewGeneration = 0;
    bool m_bEnabled = false;
    /// disabled 时必须为空；enabled 时可为空（与 disabled 区分）。
    std::vector<std::string> m_vAccountIds;
};

/**
 * @brief 心跳写入输入。
 *
 * `m_i64ObservedMonotonicMs` 与 `m_u64LeaderTerm` 必须是认证入口/apply 已核验的服务端
 * 观测值；`m_i64NowWallMs` 与 `m_i64CredentialExpiresWallMs` 是同一 wall-clock 下的
 * 当前时刻与绝对凭据到期。能力 JSON 只做对象形状与字节上限校验。
 */
struct QcWorkerReadinessHeartbeatWriteRequest {
    std::string m_strProjectId;
    std::string m_strAccountId;
    std::uint64_t m_u64EnrollmentGeneration = 0;
    std::uint64_t m_u64LeaderTerm = 0;
    std::int64_t m_i64ObservedMonotonicMs = 0;
    std::int64_t m_i64NowWallMs = 0;
    std::int64_t m_i64CredentialExpiresWallMs = 0;
    std::string m_strSessionDigest;
    Json m_jsCapabilities;
};

/** @brief 构造结果；成功只表示写集合已就绪，未落盘。 */
struct QcWorkerReadinessStoreWriteResult {
    QcWorkerReadinessStoreStatus m_eStatus = QcWorkerReadinessStoreStatus::kInvalidRequest;
    std::vector<MetaState::RawWrite> m_vWrites;
    std::string m_strMessage;
};

/** @brief 规范 JSON 编码；记录非法时返回空串。 */
std::string encodeQcWorkerReadinessEnrollmentRecord(
    const QcWorkerReadinessStoredEnrollment &record);
/** @brief 严格解码；项目/schema/字段/账户边界任一不符都失败。 */
bool parseQcWorkerReadinessEnrollmentRecord(
    const std::string &strValue, const std::string &strExpectedProjectId,
    QcWorkerReadinessStoredEnrollment &record, std::string &strMessage);

/** @brief 规范 JSON 编码；记录非法时返回空串。 */
std::string encodeQcWorkerReadinessHeartbeatRecord(
    const QcWorkerReadinessStoredHeartbeat &record);
/** @brief 严格解码；项目/账户/schema/字段/摘要/能力边界任一不符都失败。 */
bool parseQcWorkerReadinessHeartbeatRecord(
    const std::string &strValue, const std::string &strExpectedProjectId,
    const std::string &strExpectedAccountId, QcWorkerReadinessStoredHeartbeat &record,
    std::string &strMessage);

/**
 * @brief 在一致快照内读取一个项目的登记与全部心跳行（最多 16 条）。
 *
 * 登记键缺失且没有任何心跳行 -> `kAbsent`；键存在但损坏、扫描读错、行数超限、键/值
 * 账户不符或心跳账户不在册 -> `kCorrupt`/`kReadError`，绝不回退为“不存在”。返回的
 * 心跳行可能包含旧登记代次或上一任期，调用方/决策核心负责过滤；本函数不做跨主机
 * 单调时间比较。
 */
QcWorkerReadinessStoreReadResult readQcWorkerReadinessStore(
    const MetaStateReadSnapshot &snapshot, const std::string &strProjectId);

/**
 * @brief 构造登记更新写集合。
 *
 * - 完全相同的目标状态（同 enabled/代次/账户）返回 `kReplayed` 且不产生写，供 apply 重放。
 * - 否则要求当前代次等于 `m_u64ExpectedGeneration`，新代次严格更大；违反返回 `kConflict`。
 * - 成功时写一条登记记录，并删除该项目全部既有心跳行（代次已前进，旧行一律失效）。
 * - disabled 必须带空账户列表；enabled 空列表是“已启用但无在册账户”，与 disabled 不同。
 * - 账户列表最多 16 个唯一 ID；账户的管理员/data.convert 资格由调用方/apply 复核。
 */
QcWorkerReadinessStoreWriteResult buildQcWorkerReadinessEnrollmentUpdate(
    const MetaStateReadSnapshot &snapshot,
    const QcWorkerReadinessEnrollmentUpdateRequest &request);

/**
 * @brief 构造一条心跳写入。
 *
 * 要求登记存在且 enabled、请求代次等于当前登记代次、账户在册。已有同代次同任期心跳时：
 * 完全相同的内容返回 `kReplayed`（不写）；同一时刻的不同内容或时间回退返回
 * `kConflict`；间隔小于 30s 返回 `kRefreshTooSoon`。跨代次/跨任期的旧心跳不参与
 * 单调时间比较，直接允许被当前行覆盖。
 *
 * 30s 是 ingress 的提议前约束：调用方必须在提交 Raft 前用同一快照/请求再次调用本函数
 * （可丢弃返回写），不能只靠 apply 侧结果限制追加。apply 侧仍复用本函数做确定性复核。
 */
QcWorkerReadinessStoreWriteResult buildQcWorkerReadinessHeartbeatWrite(
    const MetaStateReadSnapshot &snapshot,
    const QcWorkerReadinessHeartbeatWriteRequest &request);

}  // namespace sp::engine
