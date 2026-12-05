#pragma once

/**
 * @file adminqueue.h
 * @brief 离线管理队列的失败诊断与确认处置。
 *
 * 消费器遇到确定性业务失败时保留原条目、落盘 blocked 诊断并停止自动重试。这类条目没有
 * 处置入口时会永久堵住后续入队命令，只能人工删库。本模块提供两个停机窗口入口（用法见
 * `docs/distributed-operations.md` 的离线运维命令清单）：
 *
 *   - `inspect-admin-queue`：只读列出 `admin_queue/<seq>` 的条目（状态、原因码、时间、
 *     是否队首阻塞项），脱敏，支持按状态过滤与 `--json`。
 *   - `ack-admin-queue-failure`：对指定 seq 的 failed/blocked 条目做确认处置：归档失败
 *     结果、移除原条目、移除诊断，三者同一 sync WriteBatch；幂等（重复确认不改首次确认
 *     时间）；pending/applied 拒绝；未知序号明确失败。
 *
 * 约束：
 *   - 两者都必须在停机窗口执行：取与服务同一把实例锁（`STORAGE_ROOT/instance.lock`），
 *     取不到即"未完成"（退出码 2，与 audit-manifests / rebuild-snapshot 同口径）。
 *   - 只操作本节点 Raft 库（`raft/`）里的队列键族：不写 MetaState、不经 Raft、不复制、
 *     不进业务快照。诊断与归档族与队列同库，键布局见 `raftlog.h`。
 *   - 输出脱敏：不打印命令原文、口令、令牌明文或摘要原文；目标里的十六进制标识一律折叠
 *     为 `<redacted>`，只保留状态、原因码、计数与时间。
 *   - 确认处置只表示"确认放弃原失败"，不等于业务成功；要完成失败的动作必须修正条件后用
 *     新的 `admin_op_id` 重新入队（归档里写明该后续要求，不原地改旧载荷）。
 *   - 不实现自动重试：处置后队列由消费器按序继续，失败条目不会被静默重放或丢弃。
 *   - 退出码：0 = 完成，1 = 未完成（数据目录或 Raft 库缺失/损坏、处置被拒、落盘失败），
 *     2 = 未取得实例锁（服务运行中）。
 *
 * `--status` 可取的状态：
 *   - pending：队列条目存在，本节点没有失败诊断（尚未判定）。
 *   - applied：队列条目存在，但本节点状态机已有该 `admin_op_id` 的成功首结果（已施加、
 *     尚未清理；重启后由成功缓存重放删除）。确认处置必须拒绝它。
 *   - failed：队列条目存在 + 诊断 `state=anomaly`（条目/响应无法解析，无法判定业务结果）。
 *   - blocked：队列条目存在 + 诊断 `state=blocked`（确定性业务失败）。
 *   - acked：条目与诊断都已移除、归档存在（人工确认处置完成；归档跨重启保留）。
 */

#include <cstdint>
#include <string>
#include <vector>

#include "common/config.h"
#include "common/jsonutil.h"

namespace sp {
namespace engine {

/** @brief 只读诊断的结果与报告。 */
struct AdminQueueInspection {
    bool m_bComplete = false;  // 扫描是否全部跑完（false 时退出码 1 或 2）
    bool m_bLockHeld = false;  // 是否取得实例锁（停机窗口）；false 时退出码 2
    bool m_bAppliedDetection = false;  // 状态机可读（能区分 applied）；false 时只报队列态
    int m_nExitCode = 1;
    // 报告字段：format、node_id、instance_lock_held、applied_detection、filter、entries、
    // counts、head_blocked_seq（无阻塞项时为 null）、target_redaction、overall。
    //
    // entries 每项：seq、admin_op_id、op、state、code、message、target（已脱敏）、
    // enqueued_at_ms、applied_at_ms、first_seen_ms、updated_at_ms、acked_at_ms、acked_by、
    // head_blocked、redacted；未发生的时刻为 null。
    Json m_jsReport = Json::object();
    std::string m_strError;  // 未完成的直接原因（已写入 overall）
};

/**
 * @brief 只读诊断离线管理队列。
 * @param vStates 为空表示全量；否则只返回状态在该集合内的条目。集合外的取值在参数层
 *                已被拒绝，此处仍按"未知取值 → 什么都不匹配"处理，不把过滤失败当全量。
 * @return 报告与退出码。
 */
AdminQueueInspection inspectOfflineAdminQueue(const Config &config,
                                              const std::vector<std::string> &vStates);

/** @brief 确认处置的结果与报告。 */
struct AdminQueueAck {
    bool m_bComplete = false;   // 处置（含幂等重放）是否完成
    bool m_bLockHeld = false;   // 是否取得实例锁；false 时退出码 2
    bool m_bIdempotent = false; // 该 seq 早已确认过（本次未改动任何键）
    int m_nExitCode = 1;
    // 报告字段：format、status（固定 "ACKED"）、seq、admin_op_id、op、state（固定
    // "acked"）、acked_at_ms、first_acked_at_ms、acked_by、ack_source、idempotent、
    // queue_entry_removed、diagnostic_removed、archive_written、node_id、overall。
    Json m_jsReport = Json::object();
    std::string m_strError;  // 处置被拒/未完成的直接原因
};

/**
 * @brief 确认处置 failed/blocked 条目：归档失败结果、移除条目与诊断。
 * @param u64Seq 队列序号；0 在参数层即被拒绝。
 * @param strAdminOpId 非空时必须是该条目（或既有归档）记录的 admin_op_id，防止 seq 复用
 *                     后确认了另一条命令。
 * @return 处置结果；m_bIdempotent=true 表示该 seq 早已确认、本次未改动任何键。
 */
AdminQueueAck ackOfflineAdminQueueFailure(const Config &config, uint64_t u64Seq,
                                          const std::string &strAdminOpId);

}  // namespace engine
}  // namespace sp
