#pragma once

/**
 * @file engine_lineage_projection.h
 * @brief CV46 血缘投影运行期命令族（新文件，暂不接入共享 dispatcher）。
 *
 * ## 版本与边界
 *
 * - 本文件**显式保留 CV46**（`kLineageProjectionCommandVersion`）。CV45 的
 *   `atomic_outbox` 是独立既有标记，本模块不读取、不改写它。
 * - 只定义新 op `lineage_projection_v1` 的编码、apply handler、legacy fence helper 与
 *   common-writer mirror helper。共享 `command.h`/`engine_apply.cpp`/`lineage_store.cpp`/
 *   `engine_lineage.cpp` 的接线点见文件末尾注释，当前未修改。
 * - handler 不鉴权：共享 dispatcher 必须先完成与现有血缘写命令相同的授权/会话复核。
 *
 * ## 复用
 *
 * - 复用现有 `lineage/maintenance/<project>/<task_id>` 任务记录与
 *   `GET /v1/admin/lineage/rebuilds/{id}`；不新增 HTTP 表面。
 * - 复用 `lineage_projection.h` 的 selector/job/page/finish/retire builders。
 * - 任务记录只作为 status/progress 镜像；权威 CAS 仍在 selector/job/retirement 记录。
 *
 * ## selector 即 legacy fence
 *
 * 固定 selector 从首次激活起永不删除，只在 rebuild start/finish 中改写 active/building；
 * canonical tag 不在 selector 之外复制。合法状态转换没有删除/离开 selector 的路径，因此
 * 严格 selector 存在性本身即每项目复制围栏：
 *
 * - selector 缺失：尚未激活，旧 cv11/24 rebuild stage 保持历史语义。
 * - selector 存在且严格可解析：旧 rebuild stage 必须拒绝。
 * - selector 损坏/读取失败：失败关闭（按已激活拒绝）。
 *
 * 首次激活重放的身份由 selector + 已持久化 maintenance task（task id / target / tag）
 * 证明；不另存 activation index/fence 记录。
 *
 * 退休任务使用独立 `PROJECTION_RETIRE` kind；旧 cv24 路由只消费 `REBUILD`/`BACKFILL`，
 * 不会把它当成 build task 消费。通用重建在启动判定中只检查 legacy `REBUILD` 与
 * `PROJECTION_REBUILD`，不把 `PROJECTION_RETIRE` 混入在途重建扫描。
 *
 * ## 共享接线点（后续由 parent 释放后落实）
 *
 * 1. `engine_apply.cpp`：对 `op == kLineageProjectionCommandOp` 注入 `apply_index` 并调用
 *    `applyLineageProjectionCommand(*m_meta, u64Index, js)`，把结果映射为 `EngineResult`。
 * 2. `command.h`/`command.cpp`：登记 CV46 与 `lineage_projection_v1`；编码器可复用本文件
 *    或迁入 command.cpp。
 * 3. `lineage_store.cpp::commitBatchWithPlan`：在 plan extras 合并后、`applyBatch` 前，用
 *    **同一个当前快照**调用 `appendLineageProjectionMirrorWrites(snapshot, project,
 *    vWrites, strError)`。
 * 4. `engine_lineage.cpp` conflict-resolution 分支：把 conflict/seq/edge 写入合成
 *    `RawWrite` 后，用同一快照调用 mirror helper，再一次 `applyBatch`。
 * 5. 旧 `lineage_rebuild` / cv24 maintenance 分支：在写任何 canonical 前调用
 *    `lineageProjectionLegacyRebuildBlocked(snapshot, project, reason)`；命中即
 *    409 `lineage_projection_upgrade_required`。严格 selector 存在即围栏，无需额外
 *    activation index。
 * 6. `engine_apply.cpp` 目前只给 maintenance/query 分支注入 `apply_index`；projection
 *    begin 需要把实际 apply index 作为 target 传入。旧 `lineage_rebuild` 仍不需要额外
 *    activation index，因为 selector 存在性就是 fence。
 */

#include <cstdint>
#include <string>
#include <vector>

#include "common/jsonutil.h"
#include "engine/lineage_projection.h"
#include "engine/metastate.h"

namespace sp::engine::lineage_projection {

inline constexpr std::uint64_t kLineageProjectionCommandVersion = 46;
inline constexpr char kLineageProjectionCommandOp[] = "lineage_projection_v1";
inline constexpr char kLineageProjectionMaintenancePrefix[] =
    "lineage/maintenance/";

/** @brief apply handler 结果；共享 dispatcher 负责映射到 EngineResult。 */
struct LineageProjectionApplyResult {
    int m_nStatus = 200;
    Json m_jsBody = Json::object();
    std::string m_strErrorCode;
    std::string m_strMessage;
};

/**
 * @brief 把 final canonical entity/edge put/delete 镜像到当前 selector 的 active/building。
 *
 * 必须传入**当前写入同一事务快照**；helper 不再重新读取 selector。selector 缺失时 no-op；
 * selector 损坏或 mirror builder 失败时返回 false，调用方必须整批拒绝。
 */
bool appendLineageProjectionMirrorWrites(
    const MetaStateReadSnapshot &snapshot, const std::string &strProjectId,
    std::vector<MetaState::RawWrite> &vWrites, std::string &strError);

/**
 * @brief 旧 rebuild stage 的复制围栏：严格 selector 存在即已激活。
 *
 * selector 缺失返回 false；selector 损坏/读取失败或存在返回 true。调用方在写任何
 * canonical 前必须拒绝。没有独立 activation index：Raft apply 顺序与 selector 的原子
 * 首次安装已经给出边界；selector 从不删除，只在 rebuild start/finish 改写 active/building。
 */
bool lineageProjectionLegacyRebuildBlocked(
    const MetaStateReadSnapshot &snapshot, const std::string &strProjectId,
    std::string &strError);

/** @brief CV46 apply handler；调用方已完成鉴权。 */
LineageProjectionApplyResult applyLineageProjectionCommand(
    MetaState &meta, std::uint64_t u64ApplyIndex, const Json &jsCommand);

/** @brief 命令编码器（未带 auth；由现有 commitLineage 注入）。 */
std::string encodeLineageProjectionBegin(
    const std::string &strProjectId, const std::string &strTaskId,
    std::uint64_t u64ExpectedActiveProjectionGeneration,
    std::uint64_t u64CanonicalVisibleGeneration, const std::string &strCreatedAt);
std::string encodeLineageProjectionPage(
    const std::string &strProjectId, const std::string &strTaskId,
    const std::string &strJobId, std::uint64_t u64TargetProjectionGeneration,
    std::uint64_t u64CanonicalVisibleGeneration, std::uint64_t u64ExpectedPageSeq,
    const ProjectionCursor &cursor, std::size_t nMaxRows, std::uint64_t u64MaxBytes,
    const std::string &strNow);
std::string encodeLineageProjectionFinish(
    const std::string &strProjectId, const std::string &strTaskId,
    const std::string &strJobId, std::uint64_t u64TargetProjectionGeneration,
    std::uint64_t u64ExpectedPageSeq, const std::string &strCompletedAt);
std::string encodeLineageProjectionRetire(
    const std::string &strProjectId, const std::string &strTaskId,
    std::uint64_t u64RetiredGeneration, const std::string &strExpectedAfterKey,
    std::size_t nMaxKeys, const std::string &strNow);

}  // namespace sp::engine::lineage_projection
