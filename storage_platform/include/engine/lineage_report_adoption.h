#pragma once

/**
 * @file lineage_report_adoption.h
 * @brief CV47 bounded legacy report-Blow protection-only adoption and PURGED candidate scan.
 *
 * - Adoption only writes typed owner `HELD/adopted=true/gc_eligible=false` when report record,
 *   object tenant/COMMITTED/digest/size, single chunk and own stage hold are all exact.
 * - Ambiguous/corrupt/missing rows are gaps: no owner write, bytes retained.
 * - Cursor is durable in meta; each call processes a bounded page and writes the next cursor in
 *   the same batch as adopted owners.
 * - PURGED candidate scan is read-only except the durable cursor; it emits at most one candidate
 *   for the fixed CV47 retire command. It never deletes or retires itself.
 * - The retire cursor always resumes after the attempted candidate's owner key while any row in
 *   the page (or beyond a truncated page) is still unexamined. A permanently blocked candidate
 *   therefore cannot starve an exact eligible candidate that sorts after it; the scan wraps only
 *   after the tail has been reached.
 */

#include <cstdint>
#include <string>
#include <vector>

#include "engine/metastate.h"

namespace sp::engine::lineage_report_adoption {

inline constexpr char kAdoptionCursorKey[] = "lineage/report-adopt-cursor";
inline constexpr char kRetireCursorKey[] = "lineage/report-retire-cursor";
inline constexpr char kAdoptionLastApplyKey[] = "lineage/report-adopt-apply";
inline constexpr char kRetireLastApplyKey[] = "lineage/report-retire-apply";
inline constexpr uint64_t kAdoptionPageLimit = 64;
inline constexpr uint64_t kAdoptionPageLimitMax = 256;

enum class AdoptionStatus {
    kOk,
    kInvalidRequest,
    kStorageFailure,
    kInternalError,
};

struct AdoptionPageResult {
    AdoptionStatus m_eStatus = AdoptionStatus::kInvalidRequest;
    std::string m_strReason;
    std::vector<MetaState::RawWrite> m_vWrites;
    uint64_t m_u64Scanned = 0;
    uint64_t m_u64Adopted = 0;
    uint64_t m_u64Gaps = 0;
    bool m_bHasMore = false;
};

/** @brief 处理一页 lineage/query/；同批写 adopted owners + 下一 cursor。 */
AdoptionPageResult scanAdoptionPage(MetaState &meta, uint64_t u64Limit);

struct PurgedCandidate {
    std::string m_strProjectId;
    std::string m_strQueryId;
    std::string m_strBlobId;
    uint64_t m_u64OwnerGeneration = 0;
};

struct PurgedCandidatePage {
    AdoptionStatus m_eStatus = AdoptionStatus::kInvalidRequest;
    std::string m_strReason;
    std::vector<MetaState::RawWrite> m_vWrites;  // cursor only
    std::vector<PurgedCandidate> m_vCandidates;
    uint64_t m_u64Scanned = 0;
    uint64_t m_u64Gaps = 0;
    bool m_bHasMore = false;
};

/**
 * @brief 处理一页 lineage/report-owner/；最多返回一个 PURGED/gc_eligible/非 adopted 候选。
 *
 * 游标落在返回候选的 owner 键之后，前提是仍有未审查行（同页剩余或分页被截断）；否则在
 * 页尾回绕。这样 apply 每轮只尝试一个候选，被永久拒绝的更早候选不会饿死其后的 exact 候选。
 */
PurgedCandidatePage scanPurgedCandidatesPage(MetaState &meta, uint64_t u64Limit);

/** @brief apply 分支的无状态结果；applyLineageCommand 负责 auth/idempotency/watermark。 */
struct CommandApplyOutcome {
    bool m_bOk = false;
    bool m_bStorageFailure = false;
    std::string m_strCode;
    std::string m_strMessage;
    Json m_jsResponse = Json::object();
};

CommandApplyOutcome applyAdoptScanCommand(MetaState &meta, const Json &jsCmd,
                                          uint64_t u64ApplyIndex);
CommandApplyOutcome applyRetireScanCommand(MetaState &meta, const Json &jsCmd,
                                           uint64_t u64ApplyIndex);

}  // namespace sp::engine::lineage_report_adoption
