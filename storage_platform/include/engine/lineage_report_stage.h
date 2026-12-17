#pragma once

/**
 * @file lineage_report_stage.h
 * @brief STAGE 的纯规划层：从已读状态构造 checked RawWrite 集，不写文件、不落盘。
 *
 * 未来 versioned authenticated apply 在单线程 apply 内调用本层：
 *   - 输入是已校验的 stage 身份、单块 hold、Raft 索引、精确 report 配额与 gate fence；
 *   - 输出是同一批写入的 stage 行、object/<blob>/chunk/0 权威 hold、（索引启用时）反向
 *     索引、chunkgen 预约与 report-staging 计数；
 *   - 本层只读 MetaState，不调用 applyBatch，不创建对象/块记录，不写文件。
 *
 * 不在本层定义 PUBLISH/PURGE/GC；也不分配 stage generation。stage generation 由未来
 * apply 在项目内单调分配后作为输入传入。
 */

#include <cstdint>
#include <string>
#include <vector>

#include "engine/lineage_report_ownership.h"
#include "engine/metastate.h"

namespace sp::engine::lineage_report_stage {

/** @brief 每项目未清理报告上限；STAGE 只读检查，不递增。 */
inline constexpr uint64_t kMaxReportsPerProject = 10000;

enum class StageBuildStatus {
    kReady,
    kReplayExisting,
    kAlreadyReceived,
    kAlreadyPurged,
    kGateDisabled,
    kQuotaExceeded,
    kStagingCountExceeded,
    kStagingBytesExceeded,
    kReportTooLarge,
    kStageConflict,
    kObjectCollision,
    kOwnerCollision,
    kHoldCollision,
    kQueryConflict,
    kRecordCorrupt,
    kCounterCorrupt,
    kGenerationConflict,
    kGenerationExhausted,
    kInvalidRequest,
    kStorageFailure,
    kInternalError,
};

struct StageBuildRequest {
    lineage_report_ownership::StageIdentity m_identity;
    /** @brief 单块 hold；`m_u64Reservation` 必须为 0，由本层填入实际预约。 */
    lineage_report_ownership::BlockHold m_block;
    /** @brief 当前 Raft 日志索引；写入 chunkgen.last_index 并用于重放判定。 */
    uint64_t m_u64ApplyIndex = 0;
    /** @brief 调用方在 apply 内读到的精确 `reports` 计数；本层不读本地配置。 */
    uint64_t m_u64ProjectReports = 0;
    /** @brief 调用方在 apply 内读到的精确 report_blob_gate fence。 */
    bool m_bGateEnabled = false;
};

struct StageBuildResult {
    StageBuildStatus m_eStatus = StageBuildStatus::kInvalidRequest;
    std::string m_strReason;
    std::vector<MetaState::RawWrite> m_vWrites;
    /** @brief kReady 时为待落盘记录；kReplayExisting 时为既有记录（冻结的副本/预约）。 */
    lineage_report_ownership::StageRecord m_stage;
};

/**
 * @brief 构造 STAGE 的 checked RawWrite 集。
 *
 * 失败路径不返回任何写入；成功路径只包含 stage 行、对象块 hold、可选反向索引、chunkgen
 * 预约与 staging 计数，不包含对象记录、块记录、owner、报告记录或配额写入。
 */
StageBuildResult buildStageWrites(MetaState &meta, const StageBuildRequest &request);

}  // namespace sp::engine::lineage_report_stage
