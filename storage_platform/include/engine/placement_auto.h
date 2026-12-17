#pragma once

/**
 * @file placement_auto.h
 * @brief 自动 Placement（P3）的纯确定性容量判定与投影计算。
 *
 * 约束：
 *   - 本文件的函数只由**已复制的输入**（调用方采集并传入的容量样本、块记录）决定结果，
 *     不读本机文件系统、不读时钟、不读配置；同一输入在任意节点得到同一结论。
 *   - CPU 不是副本放置判据。`CapacitySample` 里即便携带 CPU 咨询值也不参与任何判定，
 *     它只是观测/调试字段，绝不改变目标集合或容量阈值。
 *   - 所有算术都做溢出检查；任何溢出、缺样本、身份不符、样本过期、容量为零或可用量
 *     大于容量都 fail-closed（返回不可用），绝不猜测。
 *   - 目标集合由已提交 voter 中当前已用比例严格低于 80% 的节点组成，按节点 ID 升序
 *     去重，保证确定顺序。
 */

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "engine/placement.h"

namespace sp {
namespace engine {

/** @brief 单节点容量样本：由 Leader 从 Membership 响应读出并用单调时钟标记接收时刻。 */
struct CapacitySample {
    std::string m_strNodeId;
    uint64_t m_u64AvailableBytes = 0;
    uint64_t m_u64CapacityBytes = 0;
    bool m_bValid = false;
    /**
     * @brief 数据根所在文件系统的稳定身份（如 Linux st_dev）。
     *
     * 目标节点的该标识必须两两不同；共用同一物理文件系统时，按节点分别比较容量会低估
     * 合计占用，因此 fail-closed。空串视为不可用。
     */
    std::string m_strFilesystemId;
    /**
     * @brief Leader 收到响应的单调时钟毫秒数（不是墙钟）。
     *
     * 每个容量采集阶段开始时记录一次起点，阶段内每个响应都盖同一个来源的单调时刻。
     * 判定时只要 `now - receipt > 5s`、`receipt < phase_start` 或 `receipt > now`
     * 都视为过期/不可信，fail-closed。
     */
    int64_t m_i64ReceiptMonotonicMs = 0;
    /**
     * @brief CPU 咨询值（0..1 或任意量纲），**只用于观测，永不参与放置判定**。
     *
     * 本仓库没有服务端 CPU 遥测契约；该字段的存在只用来在测试中证明"CPU 变化不改变
     * 容量判定结果"。生产采集路径不填充它。
     */
    double m_dCpuUtilizationAdvisory = 0.0;
};

/** @brief 自动放置目标选择结果。 */
struct AutoPlacementDecision {
    bool m_bOk = false;
    /** @brief 失败原因（有界、可诊断；不含凭据）。 */
    std::string m_strReason;
    /** @brief 目标节点：按节点 ID 升序，元素唯一。 */
    std::vector<std::string> m_vTargets;
};

/** @brief 自动放置扫描到的单个 committed 块（只取投影所需字段）。 */
struct ChunkPlacementInput {
    uint32_t m_u32PgId = 0;
    uint64_t m_u64Length = 0;
    std::vector<std::string> m_vReplicaNodes;
};

/**
 * @brief 自动放置的有效带宽：floor(budget * 30 / 100)，再与修复上限取较小值。
 *
 * - 修复上限为 0 表示"不额外限速"，不把 0 当作更严格的 cap。
 * - 乘法按除法拆分，预算最大 2^50 时也不会溢出。
 */
uint64_t effectiveAutoBandwidthBytesPerSec(uint64_t u64BudgetBytesPerSec,
                                           uint64_t u64RepairCapBytesPerSec);

/**
 * @brief 本节点实际采用的自动复制上限：由**冻结计划预算**和**当前非零**修复上限重算。
 *
 * - 计划预算随复制状态冻结（`auto_budget_bytes_per_sec`），不因换主而改变。
 * - 换主后的新 Leader 必须用自己的 `REPAIR_BANDWIDTH_BYTES_PER_SEC` 重新约束；若为 0
 *   表示"不额外限速"，本地 cap 回到 floor(预算*30%)，不能沿用前任更严格的旧 repair
 *   派生值，也不能退化成不限速。
 * - 持久化的 `auto_effective_bandwidth_bytes_per_sec` 仍作为计划时代证据保留并由 apply
 *   校验（>0 且不超过 30% 预算），但不作为新 Leader 的最终本地 cap。
 * - 返回值只用于本节点的限速器/分段取令牌，不写回复制状态。
 */
uint64_t effectiveAutoLocalCap(uint64_t u64FrozenBudgetBytesPerSec,
                               uint64_t u64LiveRepairCapBytesPerSec);

/**
 * @brief 单节点当前已用比例是否严格低于 80%。
 *
 * used = capacity - available；valid=false、capacity=0、available>capacity 或乘法溢出
 * 均返回 false（fail-closed）。79.99% 通过，恰好 80% 与更高都不通过。
 */
bool eligibilityUsedRatioStrictlyBelow80(const CapacitySample &sample);

/** @brief 样本是否可用于放置：有效、容量非零、可用量自洽且已用比例严格 <80%。 */
bool sampleEligibleForPlacement(const CapacitySample &sample);

/** @brief 采集阶段是否在 5 秒窗口内（含边界；任一时刻为负或 end<start 视为失败）。 */
bool collectionWindowWithinFiveSeconds(int64_t i64PhaseStartMonotonicMs,
                                       int64_t i64PhaseEndMonotonicMs);

/** @brief 样本接收时刻是否在同一采集阶段且未超过 5 秒窗口。 */
bool sampleWithinCollectionWindow(const CapacitySample &sample,
                                  int64_t i64PhaseStartMonotonicMs,
                                  int64_t i64PhaseEndMonotonicMs);

/**
 * @brief 由已提交 voter 与容量样本选出自动放置目标集合。
 *
 * - 每个 committed voter 必须恰有一个 node_id 完全一致的样本；缺样本、重复、
 *   身份不符、过期、无效或容量不合法都 fail-closed。
 * - CPU 咨询值不参与判定。
 * - 目标集合是全部合格 voter 的节点 ID 升序列表；少于 `nReplicaCount` 时失败。
 * - 目标节点的 filesystem_id 必须非空且两两不同；共用同一文件系统时 fail-closed。
 */
AutoPlacementDecision evaluateAutoPlacementTargets(
    const std::vector<std::string> &vCommittedVoters,
    const std::vector<CapacitySample> &vSamples, int64_t i64PhaseStartMonotonicMs,
    int64_t i64PhaseEndMonotonicMs, size_t nReplicaCount);

/**
 * @brief 目标节点在计入本次新增字节后是否仍满足放置容量条件。
 *
 * 条件同时满足两个，均按整数/fail-closed 计算：
 *   - projected used = (capacity - available) + incoming 严格 < 80%；
 *   - projected available / capacity >= min_free_ratio（现有 MIN_FREE_RATIO=0.10）。
 *
 * peak 大于 available、任一乘法溢出、样本无效或容量为零都返回 false。
 */
bool projectedTargetCapacityOk(const CapacitySample &sample, uint64_t u64PeakAdditionalBytes,
                               double dMinFreeRatio);

/**
 * @brief 把单块在每个目标副本上的**峰值新增**字节计入投影。
 *
 * 既有迁移 worker 会向目标 PG 的**每个**目标重写一份新文件（含当前已记录的副本），
 * 在 rename 前旧文件仍占用空间。因此按节点分别只计"缺失副本"会低估峰值占用。保守做法
 * 是对目标 PG 的每个目标节点各计一次 `length`：缺失副本是新增，已存在副本是临时覆盖
 * 峰值。记录里的 `replica_nodes` 仍必须存在且唯一（用于 fail-closed 识别坏记录），但
 * 不作为"免费"依据；物理缺失的记录副本也由本次重写覆盖。
 *
 * `pg_id` 超出合法 PG 范围同样失败。失败时 `mapPeak` 可能已被部分修改——调用方必须
 * 丢弃整张投影表，不得继续使用。
 */
bool addChunkPeakBytes(const Placement &target, const ChunkPlacementInput &chunk,
                       std::map<std::string, uint64_t> &mapPeak, std::string &strReason);

/**
 * @brief 自动带宽策略是否合法：预算 >0、生效带宽 >0 且不超过 30% 预算。
 *
 * 预算 1..3 的 floor(30%) 为 0；这种尝试不得启动，也不能退化成"0=不限速"。
 */
bool autoBandwidthPolicyValid(uint64_t u64BudgetBytesPerSec,
                              uint64_t u64EffectiveBytesPerSec);

}  // namespace engine
}  // namespace sp
