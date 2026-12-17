/**
 * @file lineage_report_adoption.cpp
 * @brief CV47 bounded adoption / PURGED candidate page planners.
 */

#include "engine/lineage_report_adoption.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/crypto.h"
#include "common/jsonutil.h"
#include "engine/keycodec.h"
#include "engine/lineage_report_audit.h"
#include "engine/lineage_report_blob.h"
#include "engine/lineage_report_retire.h"
#include "engine/lineage_report_ownership.h"
#include "engine/metastate_internal.h"

namespace sp::engine::lineage_report_adoption {

namespace ownership = lineage_report_ownership;

namespace {

struct HoldRecord {
    uint32_t m_u32Index = 0;
    std::string m_strChunkId;
    uint64_t m_u64Length = 0;
    uint64_t m_u64Generation = 0;
    uint64_t m_u64StageEpoch = 0;
    std::vector<std::string> m_vTargetReplicas;
};

bool readCursor(MetaState &meta, const std::string &strKey, std::string &strAfterKey,
                std::string &strReason) {
    strAfterKey.clear();
    std::optional<std::string> optRaw;
    try {
        optRaw = meta.getGeneric(MetaState::cfMeta(), strKey);
    } catch (const std::exception &) {
        strReason = "cursor_read_failed";
        return false;
    }
    if (!optRaw.has_value()) {
        return true;
    }
    try {
        const Json js = parseJsonStrict(*optRaw, "report blob maintenance cursor");
        checkFields(js, {"schema", "after_key"}, {"schema", "after_key"},
                    "report blob maintenance cursor");
        if (requireUint64(js, "schema", "report blob maintenance cursor") != 1) {
            strReason = "cursor_schema";
            return false;
        }
        strAfterKey = requireString(js, "after_key", 512,
                                    "report blob maintenance cursor");
        return true;
    } catch (const std::exception &) {
        strReason = "cursor_corrupt";
        return false;
    }
}

std::string encodeCursor(const std::string &strAfterKey) {
    return dumpJson({{"schema", 1}, {"after_key", strAfterKey}});
}

std::optional<HoldRecord> decodeHold(std::string_view vRaw) {
    try {
        const Json js = parseJsonStrict(vRaw, "report stage hold");
        const std::vector<std::string> vFields = {
            "index", "chunk_id", "length", "generation", "stage_epoch", "target_replicas"};
        checkFields(js, vFields, vFields, "report stage hold");
        const uint64_t u64Index = requireUint64(js, "index", "report stage hold");
        if (u64Index != 0) {
            return std::nullopt;
        }
        HoldRecord record;
        record.m_u32Index = 0;
        record.m_strChunkId = requireString(js, "chunk_id", 64, "report stage hold");
        record.m_u64Length = requireUint64(js, "length", "report stage hold");
        record.m_u64Generation = requireUint64(js, "generation", "report stage hold");
        record.m_u64StageEpoch = requireUint64(js, "stage_epoch", "report stage hold");
        record.m_vTargetReplicas = ownership::detail::requireStringArray(
            js, "target_replicas", ownership::kMaxReplicasPerBlock,
            ownership::kMaxReplicaIdBytes);
        if (!isHexSha256(record.m_strChunkId) || record.m_u64Length == 0 ||
            record.m_u64Generation == 0 || record.m_u64StageEpoch == 0 ||
            record.m_vTargetReplicas.empty()) {
            return std::nullopt;
        }
        return record;
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

bool validLimit(uint64_t u64Limit) {
    return u64Limit > 0 && u64Limit <= kAdoptionPageLimitMax;
}

bool decodeLegacyChunkRef(std::string_view vRaw, const std::string &strExpectedChunkId,
                          uint64_t u64ExpectedLength) {
    try {
        const Json js = parseJsonStrict(vRaw, "legacy object chunk ref");
        const std::vector<std::string> vFields = {"index", "chunk_id", "length"};
        checkFields(js, vFields, vFields, "legacy object chunk ref");
        const uint64_t u64Index = requireUint64(js, "index", "legacy object chunk ref");
        const std::string strChunkId =
            requireString(js, "chunk_id", 128, "legacy object chunk ref");
        const uint64_t u64Length = requireUint64(js, "length", "legacy object chunk ref");
        return u64Index == 0 && strChunkId == strExpectedChunkId &&
               u64Length == u64ExpectedLength;
    } catch (const std::exception &) {
        return false;
    }
}

bool isV1InlineReport(const Json &jsReport) {
    return !jsReport.contains("report_blob_id") &&
           !jsReport.contains("report_sha256") &&
           lineage_report_audit::detail::exactSchemaVersion(jsReport, 1) &&
           jsReport.contains("report") && jsReport["report"].is_object();
}

bool ownerMatchesReport(std::string_view vOwnerRaw, const std::string &strProjectId,
                        const std::string &strQueryId, const std::string &strBlobId) {
    try {
        const Json js = parseJsonStrict(vOwnerRaw, "report owner");
        if (!js.is_object()) {
            return false;
        }
        return js.value("project_id", std::string()) == strProjectId &&
               js.value("owner_id", std::string()) == strQueryId &&
               js.value("blob_id", std::string()) == strBlobId;
    } catch (const std::exception &) {
        return false;
    }
}

bool legacyChunkGenerationValid(std::string_view vRaw, uint64_t u64ChunkGeneration) {
    try {
        const Json js = parseJsonStrict(vRaw, "ChunkGeneration");
        checkFields(js, {"generation", "last_index", "max_gc"},
                    {"generation", "last_index", "max_gc"}, "ChunkGeneration");
        const uint64_t u64Gen = requireUint64(js, "generation", "ChunkGeneration");
        static_cast<void>(requireUint64(js, "last_index", "ChunkGeneration"));
        const uint64_t u64MaxGc = requireUint64(js, "max_gc", "ChunkGeneration");
        return u64Gen >= u64ChunkGeneration && u64MaxGc < u64ChunkGeneration;
    } catch (const std::exception &) {
        return false;
    }
}

struct PendingOwnerWrite {
    std::string m_strBlobId;
    std::string m_strEncodedOwner;
};

}  // namespace

AdoptionPageResult scanAdoptionPage(MetaState &meta, uint64_t u64Limit) {
    AdoptionPageResult result;
    const auto reject = [&result](AdoptionStatus eStatus, std::string strReason) {
        result.m_eStatus = eStatus;
        result.m_strReason = std::move(strReason);
        result.m_vWrites.clear();
        return result;
    };
    if (!validLimit(u64Limit)) {
        return reject(AdoptionStatus::kInvalidRequest, "adoption_limit_invalid");
    }
    std::string strAfterKey;
    std::string strCursorReason;
    if (!readCursor(meta, kAdoptionCursorKey, strAfterKey, strCursorReason)) {
        return reject(AdoptionStatus::kStorageFailure, strCursorReason);
    }
    MetaStateReadSnapshot snapshot;
    try {
        snapshot = meta.beginReadSnapshot();
    } catch (const std::exception &) {
        return reject(AdoptionStatus::kStorageFailure, "adoption_snapshot_failed");
    }
    if (!snapshot.valid()) {
        return reject(AdoptionStatus::kStorageFailure, "adoption_snapshot_invalid");
    }
    const MetaStateReadSnapshot::Page page = snapshot.scan(
        MetaState::cfMeta(), "lineage/query/", strAfterKey, static_cast<size_t>(u64Limit));
    if (!page.m_bOk) {
        return reject(AdoptionStatus::kStorageFailure, "adoption_scan_failed");
    }
    if (page.m_vEntries.empty() && page.m_bTruncated) {
        return reject(AdoptionStatus::kStorageFailure, "adoption_no_progress");
    }

    std::vector<PendingOwnerWrite> vPendingOwners;
    std::unordered_map<std::string, uint64_t> mapPageLiveBlobRefs;
    for (const MetaStateReadSnapshot::Entry &entry : page.m_vEntries) {
        ++result.m_u64Scanned;
        const lineage_report_audit::RecordKeyFacts facts =
            lineage_report_audit::parseReportRecordKey(entry.m_strKey);
        if (!facts.m_bParsed || !facts.m_bProjectSegmentValid) {
            ++result.m_u64Gaps;
            continue;
        }
        Json jsReport;
        try {
            jsReport = parseJsonStrict(entry.m_strValue, "血缘报告记录");
        } catch (const std::exception &) {
            ++result.m_u64Gaps;
            continue;
        }
        if (!jsReport.is_object() || !jsReport.contains("purged") ||
            !jsReport["purged"].is_boolean()) {
            ++result.m_u64Gaps;
            continue;
        }
        if (jsReport["purged"].get<bool>()) {
            continue;
        }
        if (isV1InlineReport(jsReport)) {
            continue;
        }
        if (!jsReport.contains("report_blob_id") ||
            !jsReport["report_blob_id"].is_string() ||
            !jsReport.contains("report_sha256") ||
            !jsReport["report_sha256"].is_string() ||
            (jsReport.contains("query_id") &&
             (!jsReport["query_id"].is_string() ||
              jsReport["query_id"].get<std::string>() != facts.m_strQueryId))) {
            ++result.m_u64Gaps;
            continue;
        }
        const std::string strBlobId = jsReport["report_blob_id"].get<std::string>();
        const std::string strReportSha = jsReport["report_sha256"].get<std::string>();
        if (!ownership::detail::isHex32(strBlobId) || !isHexSha256(strReportSha)) {
            ++result.m_u64Gaps;
            continue;
        }
        ++mapPageLiveBlobRefs[strBlobId];
        std::optional<std::string> optOwner;
        try {
            optOwner = meta.getGeneric(MetaState::cfMeta(), ownership::ownerKey(strBlobId));
        } catch (const std::exception &) {
            return reject(AdoptionStatus::kStorageFailure, "adoption_owner_read_failed");
        }
        if (optOwner.has_value()) {
            if (!ownerMatchesReport(*optOwner, facts.m_strProjectId, facts.m_strQueryId,
                                    strBlobId)) {
                ++result.m_u64Gaps;
            }
            continue;  // 已有 typed owner：匹配则跳过，冲突则计 gap，不覆盖。
        }
        std::optional<std::string> optStage;
        std::optional<std::string> optRetire;
        try {
            optStage = meta.getGeneric(MetaState::cfMeta(), ownership::stageKey(strBlobId));
            optRetire = meta.getGeneric(MetaState::cfMeta(),
                                        lineage_report_retire::retireKey(strBlobId));
        } catch (const std::exception &) {
            return reject(AdoptionStatus::kStorageFailure, "adoption_stage_read_failed");
        }
        if (optStage.has_value() || optRetire.has_value()) {
            ++result.m_u64Gaps;
            continue;
        }
        std::optional<std::string> optObject;
        std::vector<MetaState::RawEntry> vObjectChunks;
        try {
            optObject = meta.getGeneric(MetaState::cfMeta(), keyObject(strBlobId));
            if (!meta.scanGenericWithKeysChecked(MetaState::cfMeta(),
                                                 keyObjectChunkPrefix(strBlobId),
                                                 vObjectChunks)) {
                return reject(AdoptionStatus::kStorageFailure, "adoption_hold_scan_failed");
            }
        } catch (const std::exception &) {
            return reject(AdoptionStatus::kStorageFailure, "adoption_blob_read_failed");
        }
        if (!optObject.has_value()) {
            ++result.m_u64Gaps;
            continue;
        }
        const std::optional<ObjectRecord> optObjectRecord =
            MetaState::decodeObjectValue(*optObject);
        if (!optObjectRecord.has_value()) {
            ++result.m_u64Gaps;
            continue;
        }
        const ObjectRecord &object = *optObjectRecord;
        if (object.m_strObjectId != strBlobId || object.m_strTenant != facts.m_strProjectId ||
            object.m_eState != ObjectState::kCommitted || object.m_u64Size == 0 ||
            object.m_u64Size > ownership::kReportMaxBytes || object.m_strSha256 != strReportSha ||
            object.m_u32ChunkCount != 1 || object.m_vChunks.size() != 1 ||
            object.m_vChunks[0].m_u32Index != 0 ||
            object.m_vChunks[0].m_strChunkId.empty() ||
            object.m_vChunks[0].m_u64Length != object.m_u64Size) {
            ++result.m_u64Gaps;
            continue;
        }
        if (vObjectChunks.size() > 1 ||
            (vObjectChunks.size() == 1 &&
             vObjectChunks[0].m_strKey != keyObjectChunk(strBlobId, 0))) {
            ++result.m_u64Gaps;
            continue;
        }
        const std::string &strChunkId = object.m_vChunks[0].m_strChunkId;
        uint64_t u64OwnerGeneration = 0;
        bool bHasHold = false;
        if (vObjectChunks.size() == 1) {
            const std::optional<HoldRecord> optHoldRecord =
                decodeHold(vObjectChunks[0].m_strValue);
            if (optHoldRecord.has_value()) {
                bHasHold = true;
                const HoldRecord &hold = *optHoldRecord;
                if (hold.m_strChunkId != strChunkId ||
                    hold.m_u64Length != object.m_u64Size) {
                    ++result.m_u64Gaps;
                    continue;
                }
                std::optional<std::string> optChunk;
                try {
                    optChunk = meta.getGeneric(MetaState::cfChunks(), keyChunk(strChunkId));
                } catch (const std::exception &) {
                    return reject(AdoptionStatus::kStorageFailure,
                                  "adoption_chunk_read_failed");
                }
                if (optChunk.has_value()) {
                    const std::optional<ChunkRecord> optChunkRecord =
                        metastate_detail::decodeChunk(*optChunk);
                    if (!optChunkRecord.has_value() ||
                        optChunkRecord->m_strChunkId != strChunkId ||
                        optChunkRecord->m_eState != ChunkState::kCommitted ||
                        optChunkRecord->m_u64Length != object.m_u64Size ||
                        optChunkRecord->m_strSha256 != object.m_strSha256 ||
                        optChunkRecord->m_u64Generation != hold.m_u64Generation) {
                        ++result.m_u64Gaps;
                        continue;
                    }
                }
                u64OwnerGeneration = hold.m_u64StageEpoch;
            } else if (!decodeLegacyChunkRef(vObjectChunks[0].m_strValue, strChunkId,
                                             object.m_u64Size)) {
                ++result.m_u64Gaps;
                continue;
            }
        }
        if (!bHasHold) {
            // 升级前的旧版 v2 Blob 报告只有 object/ + chunk/ + chunkgen/，没有 6 字段 hold；
            // 用 COMMITTED chunk 记录的有效代际与副本集合接管成保护性 HELD owner。
            std::optional<std::string> optChunk;
            std::optional<std::string> optChunkGen;
            std::optional<std::string> optChunkGc;
            std::vector<MetaState::RawEntry> vPendingGc;
            try {
                optChunk = meta.getGeneric(MetaState::cfChunks(), keyChunk(strChunkId));
                optChunkGen = meta.getGeneric(MetaState::cfChunks(),
                                              MetaState::keyChunkGeneration(strChunkId));
                optChunkGc = meta.getChunkGc(strChunkId);
                if (!meta.scanGenericWithKeysChecked(MetaState::cfChunks(),
                                                     keyChunkGcPendingPrefix(strChunkId),
                                                     vPendingGc)) {
                    return reject(AdoptionStatus::kStorageFailure,
                                  "adoption_chunk_pending_scan_failed");
                }
            } catch (const std::exception &) {
                return reject(AdoptionStatus::kStorageFailure,
                              "adoption_legacy_chunk_read_failed");
            }
            if (!optChunk.has_value() || optChunkGc.has_value() || !vPendingGc.empty()) {
                ++result.m_u64Gaps;
                continue;
            }
            const std::optional<ChunkRecord> optChunkRecord =
                metastate_detail::decodeChunk(*optChunk);
            if (!optChunkRecord.has_value()) {
                ++result.m_u64Gaps;
                continue;
            }
            const ChunkRecord &chunk = *optChunkRecord;
            if (chunk.m_strChunkId != strChunkId || chunk.m_eState != ChunkState::kCommitted ||
                chunk.m_u64Length != object.m_u64Size ||
                chunk.m_strSha256 != object.m_strSha256 ||
                chunk.m_u64Generation == 0 || chunk.m_vReplicaNodes.empty()) {
                ++result.m_u64Gaps;
                continue;
            }
            if (optChunkGen.has_value() &&
                !legacyChunkGenerationValid(*optChunkGen, chunk.m_u64Generation)) {
                ++result.m_u64Gaps;
                continue;
            }
            u64OwnerGeneration = chunk.m_u64Generation;
        }
        ownership::OwnerRecord owner;
        owner.m_strProjectId = facts.m_strProjectId;
        owner.m_strOwnerId = facts.m_strQueryId;
        owner.m_strBlobId = strBlobId;
        owner.m_strReportSha256 = strReportSha;
        owner.m_u64SizeBytes = object.m_u64Size;
        owner.m_u64Generation = u64OwnerGeneration;
        owner.m_strState = ownership::kOwnerStateHeld;
        owner.m_bAdopted = true;
        owner.m_bGcEligible = false;
        owner.m_u64PurgedRevision = 0;
        const std::string strOwnerRaw = ownership::encodeOwnerRecord(owner);
        if (strOwnerRaw.empty()) {
            ++result.m_u64Gaps;
            continue;
        }
        vPendingOwners.push_back({strBlobId, strOwnerRaw});
    }

    for (const PendingOwnerWrite &pending : vPendingOwners) {
        if (mapPageLiveBlobRefs[pending.m_strBlobId] != 1) {
            ++result.m_u64Gaps;
            continue;
        }
        result.m_vWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(), ownership::ownerKey(pending.m_strBlobId),
            pending.m_strEncodedOwner));
        ++result.m_u64Adopted;
    }

    const std::string strNextCursor =
        page.m_bTruncated && !page.m_vEntries.empty()
            ? page.m_vEntries.back().m_strKey
            : std::string();
    result.m_bHasMore = page.m_bTruncated;
    result.m_vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), kAdoptionCursorKey, encodeCursor(strNextCursor)));
    result.m_eStatus = AdoptionStatus::kOk;
    result.m_strReason = result.m_bHasMore ? "adoption_page_ready" : "adoption_cycle_complete";
    return result;
}

PurgedCandidatePage scanPurgedCandidatesPage(MetaState &meta, uint64_t u64Limit) {
    PurgedCandidatePage result;
    const auto reject = [&result](AdoptionStatus eStatus, std::string strReason) {
        result.m_eStatus = eStatus;
        result.m_strReason = std::move(strReason);
        result.m_vWrites.clear();
        return result;
    };
    if (!validLimit(u64Limit)) {
        return reject(AdoptionStatus::kInvalidRequest, "retire_scan_limit_invalid");
    }
    std::string strAfterKey;
    std::string strCursorReason;
    if (!readCursor(meta, kRetireCursorKey, strAfterKey, strCursorReason)) {
        return reject(AdoptionStatus::kStorageFailure, strCursorReason);
    }
    MetaStateReadSnapshot snapshot;
    try {
        snapshot = meta.beginReadSnapshot();
    } catch (const std::exception &) {
        return reject(AdoptionStatus::kStorageFailure, "retire_snapshot_failed");
    }
    if (!snapshot.valid()) {
        return reject(AdoptionStatus::kStorageFailure, "retire_snapshot_invalid");
    }
    const MetaStateReadSnapshot::Page page = snapshot.scan(
        MetaState::cfMeta(), std::string(ownership::kOwnerKeyPrefix), strAfterKey,
        static_cast<size_t>(u64Limit));
    if (!page.m_bOk) {
        return reject(AdoptionStatus::kStorageFailure, "retire_scan_failed");
    }
    if (page.m_vEntries.empty() && page.m_bTruncated) {
        return reject(AdoptionStatus::kStorageFailure, "retire_scan_no_progress");
    }
    std::string strResumeAfterKey;
    for (std::size_t nIndex = 0; nIndex < page.m_vEntries.size(); ++nIndex) {
        const MetaStateReadSnapshot::Entry &entry = page.m_vEntries[nIndex];
        ++result.m_u64Scanned;
        std::string strReason;
        const std::optional<ownership::OwnerRecord> optOwner =
            ownership::decodeOwnerRecord(entry.m_strValue, &strReason);
        if (!optOwner.has_value()) {
            ++result.m_u64Gaps;
            continue;
        }
        if (optOwner->m_strState != ownership::kOwnerStatePurged ||
            !optOwner->m_bGcEligible || optOwner->m_bAdopted ||
            optOwner->m_u64PurgedRevision == 0) {
            continue;
        }
        PurgedCandidate candidate;
        candidate.m_strProjectId = optOwner->m_strProjectId;
        candidate.m_strQueryId = optOwner->m_strOwnerId;
        candidate.m_strBlobId = optOwner->m_strBlobId;
        candidate.m_u64OwnerGeneration = optOwner->m_u64Generation;
        result.m_vCandidates.push_back(std::move(candidate));
        // 只返回一个候选：apply 每轮最多一次 planRetire。游标停在该 owner 键之后，
        // 同页剩余行（以及截断页外的行）留待下一轮审查，避免永久失败的首个候选饿死
        // 排在它后面的 exact 候选。
        strResumeAfterKey = entry.m_strKey;
        break;
    }
    std::string strNextCursor;
    if (!result.m_vCandidates.empty()) {
        // 仅当候选之后本页仍有未审查行，或分页被截断（页外还有行）时才停在其后；
        // 候选是本页最后一行且已到 EOF 则直接回绕。
        const bool bUnexaminedRemains =
            result.m_u64Scanned < page.m_vEntries.size() || page.m_bTruncated;
        if (bUnexaminedRemains) {
            strNextCursor = strResumeAfterKey;
        }
    } else if (page.m_bTruncated && !page.m_vEntries.empty()) {
        strNextCursor = page.m_vEntries.back().m_strKey;
    }
    result.m_bHasMore = !strNextCursor.empty();
    result.m_vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), kRetireCursorKey, encodeCursor(strNextCursor)));
    result.m_eStatus = AdoptionStatus::kOk;
    result.m_strReason = result.m_bHasMore ? "retire_candidate_page_ready"
                                           : "retire_candidate_cycle_complete";
    return result;
}

CommandApplyOutcome applyAdoptScanCommand(MetaState &meta, const Json &jsCmd,
                                          uint64_t u64ApplyIndex) {
    CommandApplyOutcome outcome;
    bool bMatched = false;
    std::string strCheckpointErr;
    if (!lineage_report_retire::readApplyCheckpoint(
            meta, kAdoptionLastApplyKey, u64ApplyIndex, bMatched, outcome.m_jsResponse,
            strCheckpointErr)) {
        outcome.m_bStorageFailure = true;
        outcome.m_strCode = "database_unavailable";
        outcome.m_strMessage = strCheckpointErr;
        return outcome;
    }
    if (bMatched) {
        outcome.m_bOk = true;
        return outcome;
    }
    bool bGateOk = true;
    const bool bGateEnabled = lineage_report_blob::readReportBlobGate(meta, &bGateOk);
    if (!bGateOk) {
        outcome.m_bStorageFailure = true;
        outcome.m_strCode = "database_unavailable";
        outcome.m_strMessage = "Phase A gate read failed";
        return outcome;
    }
    if (!bGateEnabled) {
        outcome.m_strCode = "report_blob_gate_disabled";
        outcome.m_strMessage = "Phase A gate not enabled";
        return outcome;
    }
    const uint64_t u64Limit = jsCmd.value("limit", kAdoptionPageLimit);
    AdoptionPageResult page = scanAdoptionPage(meta, u64Limit);
    outcome.m_jsResponse = {{"scanned", page.m_u64Scanned},
                            {"adopted", page.m_u64Adopted},
                            {"gaps", page.m_u64Gaps},
                            {"has_more", page.m_bHasMore},
                            {"reason", page.m_strReason}};
    if (page.m_eStatus != AdoptionStatus::kOk) {
        if (page.m_eStatus == AdoptionStatus::kStorageFailure) {
            outcome.m_bStorageFailure = true;
            outcome.m_strCode = "database_unavailable";
        } else {
            outcome.m_strCode = "adoption_scan_failed";
        }
        outcome.m_strMessage = page.m_strReason;
        return outcome;
    }
    if (u64ApplyIndex > 0) {
        page.m_vWrites.push_back(lineage_report_retire::makeApplyCheckpointWrite(
            kAdoptionLastApplyKey, u64ApplyIndex, outcome.m_jsResponse));
    }
    if (!meta.applyBatch(page.m_vWrites)) {
        outcome.m_bStorageFailure = true;
        outcome.m_strCode = "database_unavailable";
        outcome.m_strMessage = "adoption apply failed";
        return outcome;
    }
    outcome.m_bOk = true;
    return outcome;
}

CommandApplyOutcome applyRetireScanCommand(MetaState &meta, const Json &jsCmd,
                                           uint64_t u64ApplyIndex) {
    CommandApplyOutcome outcome;
    bool bMatched = false;
    std::string strCheckpointErr;
    if (!lineage_report_retire::readApplyCheckpoint(
            meta, kRetireLastApplyKey, u64ApplyIndex, bMatched, outcome.m_jsResponse,
            strCheckpointErr)) {
        outcome.m_bStorageFailure = true;
        outcome.m_strCode = "database_unavailable";
        outcome.m_strMessage = strCheckpointErr;
        return outcome;
    }
    if (bMatched) {
        outcome.m_bOk = true;
        return outcome;
    }
    bool bGateOk = true;
    const bool bGateEnabled = lineage_report_blob::readReportBlobGate(meta, &bGateOk);
    if (!bGateOk) {
        outcome.m_bStorageFailure = true;
        outcome.m_strCode = "database_unavailable";
        outcome.m_strMessage = "Phase A gate read failed";
        return outcome;
    }
    if (!bGateEnabled) {
        outcome.m_strCode = "report_blob_gate_disabled";
        outcome.m_strMessage = "Phase A gate not enabled";
        return outcome;
    }
    bool bRetireGateOk = true;
    const bool bRetireGateEnabled =
        lineage_report_retire::readReportBlobRetireGate(meta, &bRetireGateOk);
    if (!bRetireGateOk) {
        outcome.m_bStorageFailure = true;
        outcome.m_strCode = "database_unavailable";
        outcome.m_strMessage = "Phase B gate read failed";
        return outcome;
    }
    if (!bRetireGateEnabled) {
        outcome.m_strCode = "report_blob_retire_gate_disabled";
        outcome.m_strMessage = "Phase B gate not enabled";
        return outcome;
    }
    if (!meta.chunkGcV2Enabled()) {
        outcome.m_strCode = "chunk_gc_v2_disabled";
        outcome.m_strMessage = "chunk_gc_v2 required for Phase B";
        return outcome;
    }
    const uint64_t u64Limit = jsCmd.value("limit", 16);
    PurgedCandidatePage page = scanPurgedCandidatesPage(meta, u64Limit);
    outcome.m_jsResponse = {{"scanned", page.m_u64Scanned},
                            {"candidates", page.m_vCandidates.size()},
                            {"gaps", page.m_u64Gaps},
                            {"has_more", page.m_bHasMore},
                            {"reason", page.m_strReason}};
    if (page.m_eStatus != AdoptionStatus::kOk) {
        if (page.m_eStatus == AdoptionStatus::kStorageFailure) {
            outcome.m_bStorageFailure = true;
            outcome.m_strCode = "database_unavailable";
        } else {
            outcome.m_strCode = "retire_scan_failed";
        }
        outcome.m_strMessage = page.m_strReason;
        return outcome;
    }
    uint64_t u64Retired = 0;
    uint64_t u64Retained = 0;
    std::vector<MetaState::RawWrite> vWrites = page.m_vWrites;
    const int64_t i64NowMs = jsCmd.value("now_ms", int64_t{0});
    // 每轮最多尝试一个候选：scan 只返回一个，且游标已停在它之后；planRetire 内部要做
    // 权威引用扫描，apply 必须保持有界。被拒绝的候选不会占住游标，下一轮从它之后继续；
    // 但若发生存储故障则立即中止，决不推进游标或 lastApplied。
    if (!page.m_vCandidates.empty()) {
        const PurgedCandidate &candidate = page.m_vCandidates.front();
        std::optional<std::string> optOwner;
        try {
            optOwner = meta.getGeneric(
                MetaState::cfMeta(), ownership::ownerKey(candidate.m_strBlobId));
        } catch (const std::exception &) {
            outcome.m_bStorageFailure = true;
            outcome.m_strCode = "database_unavailable";
            outcome.m_strMessage = "retire candidate owner read failed";
            return outcome;
        }
        if (!optOwner.has_value()) {
            ++u64Retained;
        } else {
            lineage_report_retire::RetireRequest request;
            request.m_strProjectId = candidate.m_strProjectId;
            request.m_strQueryId = candidate.m_strQueryId;
            request.m_strBlobId = candidate.m_strBlobId;
            request.m_u64ApplyIndex = u64ApplyIndex;
            request.m_i64NowMs = i64NowMs;
            request.m_strExpectedOwnerValue = *optOwner;
            request.m_auth.m_strProjectId = candidate.m_strProjectId;
            request.m_auth.m_bCanWrite = true;
            const lineage_report_retire::RetireOutcome plan =
                lineage_report_retire::planRetire(meta, request);
            if (plan.m_eStatus == lineage_report_retire::RetireStatus::kStorageFailure) {
                outcome.m_bStorageFailure = true;
                outcome.m_strCode = "database_unavailable";
                outcome.m_strMessage = plan.m_strReason;
                return outcome;
            }
            if (plan.m_eStatus != lineage_report_retire::RetireStatus::kOk) {
                ++u64Retained;
            } else {
                vWrites.insert(vWrites.end(), plan.m_vWrites.begin(),
                               plan.m_vWrites.end());
                ++u64Retired;
            }
        }
    }
    outcome.m_jsResponse["retired"] = u64Retired;
    outcome.m_jsResponse["retained"] = u64Retained;
    if (u64ApplyIndex > 0) {
        vWrites.push_back(lineage_report_retire::makeApplyCheckpointWrite(
            kRetireLastApplyKey, u64ApplyIndex, outcome.m_jsResponse));
    }
    if (!meta.applyBatch(vWrites)) {
        outcome.m_bStorageFailure = true;
        outcome.m_strCode = "database_unavailable";
        outcome.m_strMessage = "retire scan apply failed";
        return outcome;
    }
    outcome.m_bOk = true;
    return outcome;
}

}  // namespace sp::engine::lineage_report_adoption
