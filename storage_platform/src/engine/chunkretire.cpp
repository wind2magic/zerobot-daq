/**
 * @file chunkretire.cpp
 * @brief 块回收的三处判定：结果分类、Leader 授权与本地删除决策。
 *
 * 约束：
 *   - 授权按已 apply 的 GC 任务值复核，请求方自称的 Leader 身份不构成授权。
 *   - 判据不满足时一律 RETRY：宁可留垃圾，也不删可能在用的副本。
 *   - trash 与更新标记只在确认旧在线副本存在、且代际可证明时移动或删除。
 */

#include "engine/chunkretire.h"

#include <algorithm>

#include "common/crypto.h"
#include "engine/chunkgctask.h"

namespace sp {
namespace engine {

const char *chunkRetireOutcomeName(ChunkRetireOutcome eOutcome) {
    switch (eOutcome) {
        case ChunkRetireOutcome::kUnknown: return "unknown";
        case ChunkRetireOutcome::kDeleted: return "deleted";
        case ChunkRetireOutcome::kAlreadyAbsent: return "already_absent";
        case ChunkRetireOutcome::kNewerPreserved: return "newer_preserved";
        case ChunkRetireOutcome::kRetry: return "retry";
    }
    return "unknown";
}

bool chunkRetireOutcomeIsConfirmed(ChunkRetireOutcome eOutcome) {
    // 判断结果是否算"在线块目录已清除"。
    //
    // - 覆盖三种：Deleted 已移入 trash、AlreadyAbsent 本就不在、NewerPreserved 新副本受保护。
    // - Retry/Unknown 一律未确认，调用方不得据此把任务记为完成。
    return eOutcome == ChunkRetireOutcome::kDeleted ||
           eOutcome == ChunkRetireOutcome::kAlreadyAbsent ||
           eOutcome == ChunkRetireOutcome::kNewerPreserved;
}

// Leader 请求回收某代副本时，本节点给出授权或拒绝理由。
//
// - 只依据已 apply 的 GC 任务值判定；请求方自称 Leader 不构成授权。
// - 未 apply 或缺键不是"已清除"：返回 NotApplied，调用方按可重试处理。
// - 任务值解不开、chunk_id/代际/摘要不符、本节点不在副本集合、删除 apply 未追上，
// 统一返回 StateConflict。
ChunkRetireGrant chunkRetireGrant(const std::string &strSelfNodeId,
                                  const std::string &strChunkId, uint64_t u64Generation,
                                  const std::string &strTaskDigest,
                                  const std::optional<std::string> &optPendingValue,
                                  uint64_t u64MaxGcGeneration) {
    ChunkRetireGrant grant;
    if (!optPendingValue.has_value()) {
        // 任务尚未 apply（或已完成）：可重试，不能把 RPC 404/缺键当成已清理。
        grant.m_strReason = kChunkRetireReasonNotApplied;
        return grant;
    }
    if (strSelfNodeId.empty() || !isHexSha256(strChunkId) || u64Generation == 0 ||
        strTaskDigest.empty()) {
        grant.m_strReason = kChunkRetireReasonStateConflict;
        return grant;
    }
    const auto optTask = decodeChunkGcTaskValue(*optPendingValue);
    if (!optTask.has_value()) {
        // 坏任务值：不猜副本集合、不猜代际。
        grant.m_strReason = kChunkRetireReasonStateConflict;
        return grant;
    }
    if (optTask->m_strChunkId != strChunkId || optTask->m_u64Generation != u64Generation ||
        chunkGcTaskDigest(*optPendingValue) != strTaskDigest) {
        // 同键不同值或摘要不符：两端看到的不是同一份任务（含 canonical 形式差异）。
        grant.m_strReason = kChunkRetireReasonStateConflict;
        return grant;
    }
    if (std::find(optTask->m_vReplicaNodes.begin(), optTask->m_vReplicaNodes.end(),
                  strSelfNodeId) == optTask->m_vReplicaNodes.end()) {
        // 本节点不在目标副本集合内：没有可删的该代副本，也不代删其他节点的文件。
        grant.m_strReason = kChunkRetireReasonStateConflict;
        return grant;
    }
    if (u64MaxGcGeneration < u64Generation) {
        // 删除元数据的 apply 尚未在本节点落盘：等它追上（可重试），不是已清理。
        grant.m_strReason = kChunkRetireReasonStateConflict;
        return grant;
    }
    grant.m_bGranted = true;
    return grant;
}

// 本地持有待删除副本时，决定删除、保护还是重试。
//
// - 文件不存在只确认"旧在线副本不在"：不动更新标记、不动 trash。
// - 无标记视为代际不可证明，按重试处理，不按旧副本删除。
// - 保护判据是标记严格大于待清理代；"标记 == committed 记录代际"不是必要条件。
// - 记录代际更新而标记不更新时缺一致性证据，既不能删也不能判为受保护副本。
ChunkRetireOutcome chunkRetireLocalDecision(const ChunkRetireLocalState &state,
                                            uint64_t u64Generation, std::string &strReason) {
    strReason.clear();
    if (!state.m_bFileExists) {
        // 只确认旧在线副本不存在：在线文件缺失时没有可判定内容，删标记或 trash 无依据。
        return ChunkRetireOutcome::kAlreadyAbsent;
    }
    if (!state.m_optTag.has_value()) {
        // 有文件无标记：无法证明属于哪一代，按旧副本删除会清掉仍在被引用的数据。
        strReason = kChunkRetireReasonBadMarker;
        return ChunkRetireOutcome::kRetry;
    }
    if (*state.m_optTag > u64Generation) {
        // 新副本保护：标记严格大于待清理代。
        //
        // - 文件已 durable，路径与内容身份由内容寻址决定，更新一次写入就会产生该副本。
        // - 判据是"标记 > 待清理代"，不是"标记 == committed 记录代际"：预约 N 与 apply
        // 分配的 N+1 是合法的差 1。
        return ChunkRetireOutcome::kNewerPreserved;
    }
    if (state.m_optRecordGeneration.has_value() &&
        *state.m_optRecordGeneration > u64Generation) {
        // committed 记录已更新、本地标记未更新（≤ 待清理代），无一致性证据。
        //
        // - 不删：这份文件可能就是新副本。
        // - 不断言 NEWER_PRESERVED：合法差 1 会被判成坏副本。
        // - 返回 RETRY，交给修复流程或下一轮清理。
        strReason = kChunkRetireReasonStateConflict;
        return ChunkRetireOutcome::kRetry;
    }
    // 待清理代及更旧的在线副本，且不存在更新的 committed 记录矛盾：可清理。
    return ChunkRetireOutcome::kDeleted;
}

}  // namespace engine
}  // namespace sp
