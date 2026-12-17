/**
 * @file lineage_report_retire.cpp
 * @brief §13.3.1 Phase B 报告 Blob 退役/完成的有界实现。
 */

#include "engine/lineage_report_retire.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "common/crypto.h"
#include "common/pathcheck.h"
#include "engine/chunkgctask.h"
#include "engine/keycodec.h"
#include "engine/lineage_report_blob.h"
#include "engine/lineage_report_ownership.h"
#include "engine/metastate_internal.h"

namespace sp::engine::lineage_report_retire {

namespace ownership = lineage_report_ownership;

namespace {

constexpr std::size_t kMaxTargetReplicas = ownership::kMaxReplicasPerBlock;

/** @brief RETIRING/RETIRED owner 形状；共享 ownership 只认 HELD/PURGED。 */
struct RetireOwnerRecord {
    std::string m_strProjectId;
    std::string m_strOwnerId;
    std::string m_strBlobId;
    std::string m_strReportSha256;
    uint64_t m_u64SizeBytes = 0;
    uint64_t m_u64Generation = 0;
    std::string m_strState;
    bool m_bAdopted = false;
    bool m_bGcEligible = false;
    uint64_t m_u64PurgedRevision = 0;
};

struct HoldRecord {
    uint32_t m_u32Index = 0;
    std::string m_strChunkId;
    uint64_t m_u64Length = 0;
    uint64_t m_u64Generation = 0;
    uint64_t m_u64StageEpoch = 0;
    std::vector<std::string> m_vTargetReplicas;
};

struct ChunkGenerationRecord {
    uint64_t m_u64Generation = 0;
    uint64_t m_u64LastIndex = 0;
    uint64_t m_u64MaxGc = 0;
};

struct ReportFacts {
    bool m_bPurged = false;
    uint64_t m_u64Revision = 0;
    std::string m_strReportSha256;
    std::string m_strBlobId;
};

std::string keyChunkGcTombstone(const std::string &strChunkId) {
    return std::string(kPrefixChunkGc) + strChunkId;
}

std::string reportRecordKey(const std::string &strProjectId, const std::string &strQueryId) {
    return "lineage/query/" + encodeSegment(strProjectId) + "/" + strQueryId;
}

bool validRetireOwnerShape(const RetireOwnerRecord &record, std::string &strReason) {
    if (!ownership::detail::isHex32(record.m_strProjectId)) {
        strReason = "owner_project_invalid";
        return false;
    }
    if (!ownership::detail::isHex32(record.m_strOwnerId)) {
        strReason = "owner_owner_id_invalid";
        return false;
    }
    if (!ownership::detail::isHex32(record.m_strBlobId)) {
        strReason = "owner_blob_id_invalid";
        return false;
    }
    if (!isHexSha256(record.m_strReportSha256)) {
        strReason = "owner_report_sha_invalid";
        return false;
    }
    if (record.m_u64SizeBytes == 0 || record.m_u64SizeBytes > ownership::kReportMaxBytes) {
        strReason = "owner_size_invalid";
        return false;
    }
    if (record.m_u64Generation == 0) {
        strReason = "owner_generation_invalid";
        return false;
    }
    const bool bHeld = record.m_strState == ownership::kOwnerStateHeld;
    const bool bPurged = record.m_strState == ownership::kOwnerStatePurged;
    const bool bRetiring = record.m_strState == kOwnerStateRetiring;
    const bool bRetired = record.m_strState == kOwnerStateRetired;
    if (!bHeld && !bPurged && !bRetiring && !bRetired) {
        strReason = "owner_state_invalid";
        return false;
    }
    if (record.m_bAdopted && record.m_bGcEligible) {
        strReason = "owner_adopted_gc_eligible";
        return false;
    }
    if (record.m_bAdopted && (bRetiring || bRetired)) {
        strReason = "owner_adopted_retire_state";
        return false;
    }
    if (bHeld && record.m_u64PurgedRevision != 0) {
        strReason = "owner_held_purged_revision";
        return false;
    }
    if (!bHeld && record.m_u64PurgedRevision == 0) {
        strReason = "owner_purged_missing_revision";
        return false;
    }
    return true;
}

std::string encodeRetireOwnerRecord(const RetireOwnerRecord &record) {
    std::string strReason;
    if (!validRetireOwnerShape(record, strReason)) {
        return std::string();
    }
    return dumpJson({{"schema", ownership::kOwnerSchemaVersion},
                     {"owner_kind", ownership::kOwnerKindReport},
                     {"project_id", record.m_strProjectId},
                     {"owner_id", record.m_strOwnerId},
                     {"blob_id", record.m_strBlobId},
                     {"report_sha256", record.m_strReportSha256},
                     {"size_bytes", record.m_u64SizeBytes},
                     {"generation", record.m_u64Generation},
                     {"state", record.m_strState},
                     {"adopted", record.m_bAdopted},
                     {"gc_eligible", record.m_bGcEligible},
                     {"purged_revision", record.m_u64PurgedRevision}});
}

std::optional<RetireOwnerRecord> decodeRetireOwnerRecord(std::string_view vRaw,
                                                         std::string *pstrReason) {
    if (pstrReason != nullptr) {
        pstrReason->clear();
    }
    Json js;
    try {
        js = parseJsonStrict(vRaw, "report retire owner");
    } catch (const std::exception &) {
        if (pstrReason != nullptr) {
            *pstrReason = "retire_owner_unparsable";
        }
        return std::nullopt;
    }
    try {
        const std::vector<std::string> vFields = {
            "schema", "owner_kind", "project_id", "owner_id", "blob_id",
            "report_sha256", "size_bytes", "generation", "state", "adopted",
            "gc_eligible", "purged_revision"};
        checkFields(js, vFields, vFields, "report retire owner");
        if (requireUint64(js, "schema", "report retire owner") !=
            ownership::kOwnerSchemaVersion) {
            if (pstrReason != nullptr) {
                *pstrReason = "retire_owner_schema";
            }
            return std::nullopt;
        }
        if (requireString(js, "owner_kind", 16, "report retire owner") !=
            ownership::kOwnerKindReport) {
            if (pstrReason != nullptr) {
                *pstrReason = "retire_owner_kind";
            }
            return std::nullopt;
        }
        RetireOwnerRecord record;
        record.m_strProjectId = requireString(js, "project_id", 32, "report retire owner");
        record.m_strOwnerId = requireString(js, "owner_id", 32, "report retire owner");
        record.m_strBlobId = requireString(js, "blob_id", 32, "report retire owner");
        record.m_strReportSha256 =
            requireString(js, "report_sha256", 64, "report retire owner");
        record.m_u64SizeBytes = requireUint64(js, "size_bytes", "report retire owner");
        record.m_u64Generation = requireUint64(js, "generation", "report retire owner");
        record.m_strState = requireString(js, "state", 16, "report retire owner");
        record.m_bAdopted = js["adopted"].get<bool>();
        record.m_bGcEligible = js["gc_eligible"].get<bool>();
        record.m_u64PurgedRevision =
            requireUint64(js, "purged_revision", "report retire owner");
        std::string strReason;
        if (!validRetireOwnerShape(record, strReason)) {
            if (pstrReason != nullptr) {
                *pstrReason = strReason;
            }
            return std::nullopt;
        }
        return record;
    } catch (const std::exception &) {
        if (pstrReason != nullptr) {
            *pstrReason = "retire_owner_shape";
        }
        return std::nullopt;
    }
}

bool validRetireRecord(const RetireRecord &record, std::string &strReason) {
    if (!ownership::detail::isHex32(record.m_strProjectId) ||
        !ownership::detail::isHex32(record.m_strQueryId) ||
        !ownership::detail::isHex32(record.m_strBlobId) ||
        !isHexSha256(record.m_strReportSha256) || record.m_u64SizeBytes == 0 ||
        record.m_u64SizeBytes > ownership::kReportMaxBytes ||
        record.m_u64OwnerGeneration == 0 || record.m_u64PurgedRevision == 0 ||
        !isHexSha256(record.m_strChunkId) || record.m_u64ChunkGeneration == 0 ||
        record.m_u64ChunkLength == 0 || record.m_vTargetReplicas.empty() ||
        record.m_vTargetReplicas.size() > kMaxTargetReplicas ||
        (record.m_strState != kOwnerStateRetiring &&
         record.m_strState != kOwnerStateRetired)) {
        strReason = "retire_record_shape";
        return false;
    }
    for (std::size_t nIndex = 0; nIndex < record.m_vTargetReplicas.size(); ++nIndex) {
        if (!ownership::detail::isBoundedText(record.m_vTargetReplicas[nIndex],
                                              ownership::kMaxReplicaIdBytes) ||
            std::find(record.m_vTargetReplicas.begin(),
                      record.m_vTargetReplicas.begin() +
                          static_cast<std::ptrdiff_t>(nIndex),
                      record.m_vTargetReplicas[nIndex]) !=
                record.m_vTargetReplicas.begin() + static_cast<std::ptrdiff_t>(nIndex)) {
            strReason = "retire_record_targets_invalid";
            return false;
        }
    }
    return true;
}

std::optional<HoldRecord> decodeHold(std::string_view vRaw, std::string &strReason) {
    strReason.clear();
    Json js;
    try {
        js = parseJsonStrict(vRaw, "report stage hold");
    } catch (const std::exception &) {
        strReason = "hold_unparsable";
        return std::nullopt;
    }
    try {
        const std::vector<std::string> vFields = {
            "index", "chunk_id", "length", "generation", "stage_epoch", "target_replicas"};
        checkFields(js, vFields, vFields, "report stage hold");
        HoldRecord record;
        const uint64_t u64Index = requireUint64(js, "index", "report stage hold");
        if (u64Index > 0) {
            strReason = "hold_index";
            return std::nullopt;
        }
        record.m_u32Index = 0;
        record.m_strChunkId = requireString(js, "chunk_id", 64, "report stage hold");
        record.m_u64Length = requireUint64(js, "length", "report stage hold");
        record.m_u64Generation = requireUint64(js, "generation", "report stage hold");
        record.m_u64StageEpoch = requireUint64(js, "stage_epoch", "report stage hold");
        record.m_vTargetReplicas = ownership::detail::requireStringArray(
            js, "target_replicas", kMaxTargetReplicas, ownership::kMaxReplicaIdBytes);
        if (!isHexSha256(record.m_strChunkId) || record.m_u64Length == 0 ||
            record.m_u64Generation == 0 || record.m_u64StageEpoch == 0 ||
            record.m_vTargetReplicas.empty()) {
            strReason = "hold_shape";
            return std::nullopt;
        }
        return record;
    } catch (const std::exception &) {
        strReason = "hold_shape";
        return std::nullopt;
    }
}

std::optional<ChunkGenerationRecord> decodeChunkGeneration(std::string_view vRaw,
                                                           std::string &strReason) {
    strReason.clear();
    Json js;
    try {
        js = parseJsonStrict(vRaw, "ChunkGeneration");
    } catch (const std::exception &) {
        strReason = "chunk_generation_unparsable";
        return std::nullopt;
    }
    try {
        checkFields(js, {"generation", "last_index", "max_gc"},
                    {"generation", "last_index", "max_gc"}, "ChunkGeneration");
        ChunkGenerationRecord record;
        record.m_u64Generation = requireUint64(js, "generation", "ChunkGeneration");
        record.m_u64LastIndex = requireUint64(js, "last_index", "ChunkGeneration");
        record.m_u64MaxGc = requireUint64(js, "max_gc", "ChunkGeneration");
        return record;
    } catch (const std::exception &) {
        strReason = "chunk_generation_shape";
        return std::nullopt;
    }
}

std::optional<ReportFacts> decodeReport(std::string_view vRaw, std::string &strReason) {
    strReason.clear();
    Json js;
    try {
        js = parseJsonStrict(vRaw, "血缘报告记录");
    } catch (const std::exception &) {
        strReason = "report_unparsable";
        return std::nullopt;
    }
    if (!js.is_object() || !js.contains("purged") || !js["purged"].is_boolean()) {
        strReason = "report_shape";
        return std::nullopt;
    }
    ReportFacts facts;
    facts.m_bPurged = js["purged"].get<bool>();
    if (!facts.m_bPurged) {
        return facts;
    }
    // 现有 purge 墓碑是轻量的：可能只含 revision/purged，不保证保留 sha/blob。
    // Phase B 的报告身份以 typed owner 为准；这里只在字段存在时做一致性核对。
    if (js.contains("report_sha256")) {
        if (!js["report_sha256"].is_string()) {
            strReason = "report_sha_invalid";
            return std::nullopt;
        }
        facts.m_strReportSha256 = js["report_sha256"].get<std::string>();
        if (!facts.m_strReportSha256.empty() && !isHexSha256(facts.m_strReportSha256)) {
            strReason = "report_sha_invalid";
            return std::nullopt;
        }
    }
    if (js.contains("report_blob_id") && js["report_blob_id"].is_string()) {
        facts.m_strBlobId = js["report_blob_id"].get<std::string>();
    }
    if (js.contains("revision")) {
        if (js["revision"].is_number_unsigned()) {
            facts.m_u64Revision = js["revision"].get<uint64_t>();
        } else if (js["revision"].is_number_integer() &&
                   js["revision"].get<int64_t>() >= 0) {
            facts.m_u64Revision = static_cast<uint64_t>(js["revision"].get<int64_t>());
        } else {
            strReason = "report_revision_invalid";
            return std::nullopt;
        }
    } else {
        facts.m_u64Revision = 1;
    }
    return facts;
}

std::string encodeGeneration(uint64_t u64Generation, uint64_t u64LastIndex,
                             uint64_t u64MaxGc) {
    return dumpJson({{"generation", u64Generation},
                     {"last_index", u64LastIndex},
                     {"max_gc", u64MaxGc}});
}

/** @brief chunk.record 的 durable 副本集：规范升序、冻结计划子集、满足 quorum。 */
bool canonicalDurableSubset(const std::vector<std::string> &vNodes,
                            const std::vector<std::string> &vFrozenTargets) {
    const std::size_t nRequired =
        std::min<std::size_t>(static_cast<std::size_t>(kMinDurableReplicas),
                              vFrozenTargets.size());
    if (vNodes.empty() || vNodes.size() < nRequired ||
        vNodes.size() > vFrozenTargets.size()) {
        return false;
    }
    for (std::size_t nIndex = 0; nIndex < vNodes.size(); ++nIndex) {
        if (nIndex > 0 && !(vNodes[nIndex - 1] < vNodes[nIndex])) {
            return false;
        }
        if (std::find(vFrozenTargets.begin(), vFrozenTargets.end(), vNodes[nIndex]) ==
            vFrozenTargets.end()) {
            return false;
        }
    }
    return true;
}

bool proofMatchesTarget(const FreshReplicaProof &proof, const HoldRecord &hold,
                        std::string &strReason) {
    if (!ownership::detail::isBoundedText(proof.m_strReplica,
                                          ownership::kMaxReplicaIdBytes)) {
        strReason = "fresh_replica_invalid";
        return false;
    }
    if (proof.m_strChunkId != hold.m_strChunkId ||
        proof.m_u64Generation != hold.m_u64Generation ||
        proof.m_u64Length != hold.m_u64Length) {
        strReason = "fresh_proof_not_stage_exact";
        return false;
    }
    if (!proof.m_bObservedUnderPhysicalLock ||
        !proof.m_bNoExistingFileOrTagBeforeCreate || !proof.m_bFreshCreate ||
        !proof.m_bBytesVerified) {
        strReason = "fresh_proof_incomplete";
        return false;
    }
    return true;
}

/**
 * @brief 在 MetaState 上确定性枚举其它权威块引用；只排除本报告自己的精确位置。
 *
 * 覆盖 object/ 族（对象 manifest + 独立 hold）、OPEN/ASSEMBLING 上传会话、以及其它
 * 精确 stage reservation。任一记录不可读/不可解码都 fail closed。共享 owner 的
 * `collectAuthoritativeChunkRefs` 不可直接调用（private），这里复用同一套键族与解码规则。
 */
bool collectOtherChunkRefs(MetaState &meta, const std::string &strOwnBlob,
                           const std::string &strOwnChunk, uint64_t u64OwnGeneration,
                           uint64_t u64MaxEntries, uint64_t u64PageSize,
                           std::vector<std::string> &vOtherRefs,
                           std::string &strReason, bool &bStorageFailure) {
    vOtherRefs.clear();
    strReason.clear();
    bStorageFailure = false;
    if (u64MaxEntries == 0 || u64MaxEntries > 1000000 || u64PageSize == 0 ||
        u64PageSize > 4096) {
        strReason = "authority_budget_invalid";
        return false;
    }
    MetaStateReadSnapshot snapshot;
    try {
        snapshot = meta.beginReadSnapshot();
    } catch (const std::exception &) {
        bStorageFailure = true;
        strReason = "authority_snapshot_failed";
        return false;
    }
    if (!snapshot.valid()) {
        bStorageFailure = true;
        strReason = "authority_snapshot_invalid";
        return false;
    }
    uint64_t u64Scanned = 0;
    const size_t nPageSize = static_cast<size_t>(u64PageSize);
    const auto fnBudget = [&]() {
        if (++u64Scanned > u64MaxEntries) {
            strReason = "authority_budget_exhausted";
            return false;
        }
        return true;
    };

    // object/ 族：对象 manifest + 独立 hold。逐页扫描，不把全前缀 materialize 到内存。
    {
        std::string strAfterKey;
        while (true) {
            const MetaStateReadSnapshot::Page page = snapshot.scan(
                MetaState::cfMeta(), std::string(kPrefixObject), strAfterKey, nPageSize);
            if (!page.m_bOk) {
                bStorageFailure = true;
                strReason = "object_authority_scan_failed";
                return false;
            }
            if (page.m_vEntries.empty()) {
                if (page.m_bTruncated) {
                    bStorageFailure = true;
                    strReason = "object_authority_no_progress";
                    return false;
                }
                break;
            }
            for (const MetaStateReadSnapshot::Entry &entry : page.m_vEntries) {
                if (!fnBudget()) {
                    return false;
                }
                if (entry.m_strKey.find("/chunk/") != std::string::npos) {
                    std::string strObjectId;
                    uint32_t u32Index = 0;
                    if (!decodeObjectChunkKey(entry.m_strKey, strObjectId, u32Index)) {
                        strReason = "object_chunk_key_bad";
                        return false;
                    }
                    Json js;
                    try {
                        js = parseJsonStrict(entry.m_strValue, "ChunkRef");
                    } catch (const std::exception &) {
                        strReason = "object_chunk_value_unparsable";
                        return false;
                    }
                    const std::string strChunkId =
                        js.value("chunk_id", std::string());
                    if (strChunkId.empty()) {
                        strReason = "object_chunk_value_without_chunk_id";
                        return false;
                    }
                    if (strChunkId != strOwnChunk) {
                        continue;
                    }
                    bool bHasGeneration = false;
                    uint64_t u64Generation = 0;
                    if (js.contains("generation")) {
                        if (!js["generation"].is_number_unsigned()) {
                            strReason = "object_chunk_generation_invalid";
                            return false;
                        }
                        u64Generation = js["generation"].get<uint64_t>();
                        bHasGeneration = true;
                    }
                    const bool bOwnExact =
                        strObjectId == strOwnBlob && u32Index == 0 &&
                        bHasGeneration && u64Generation == u64OwnGeneration;
                    if (!bOwnExact) {
                        vOtherRefs.push_back("object_chunk:" + strObjectId + ":" +
                                             std::to_string(u32Index));
                    }
                    continue;
                }
                const std::optional<ObjectRecord> optObject =
                    MetaState::decodeObjectValue(entry.m_strValue);
                if (!optObject.has_value()) {
                    strReason = "object_manifest_undecodable";
                    return false;
                }
                std::string strObjectId = optObject->m_strObjectId;
                if (strObjectId.empty()) {
                    static_cast<void>(decodeObjectKey(entry.m_strKey, strObjectId));
                }
                if (strObjectId.empty()) {
                    strReason = "object_manifest_without_id";
                    return false;
                }
                for (const ChunkRef &ref : optObject->m_vChunks) {
                    if (ref.m_strChunkId != strOwnChunk) {
                        continue;
                    }
                    const bool bOwnExact =
                        strObjectId == strOwnBlob && ref.m_u32Index == 0;
                    if (!bOwnExact) {
                        vOtherRefs.push_back("object_manifest:" + strObjectId + ":" +
                                             std::to_string(ref.m_u32Index));
                    }
                }
            }
            strAfterKey = page.m_vEntries.back().m_strKey;
            if (!page.m_bTruncated) {
                break;
            }
        }
    }

    // OPEN/ASSEMBLING 上传会话。终态会话不读 parts；坏 JSON/坏 parts fail closed。
    {
        std::string strAfterKey;
        while (true) {
            const MetaStateReadSnapshot::Page page = snapshot.scan(
                MetaState::cfMeta(), std::string(kPrefixUploadSession), strAfterKey,
                nPageSize);
            if (!page.m_bOk) {
                bStorageFailure = true;
                strReason = "session_authority_scan_failed";
                return false;
            }
            if (page.m_vEntries.empty()) {
                if (page.m_bTruncated) {
                    bStorageFailure = true;
                    strReason = "session_authority_no_progress";
                    return false;
                }
                break;
            }
            for (const MetaStateReadSnapshot::Entry &entry : page.m_vEntries) {
                if (!fnBudget()) {
                    return false;
                }
                Json js;
                try {
                    js = parseJsonStrict(entry.m_strValue, "UploadState");
                } catch (const std::exception &) {
                    strReason = "session_value_unparsable";
                    return false;
                }
                const std::string strState = js.value("state", std::string());
                if (strState != "OPEN" && strState != "ASSEMBLING") {
                    continue;
                }
                if (!js.contains("parts") || !js["parts"].is_array()) {
                    strReason = "session_parts_missing";
                    return false;
                }
                for (const Json &jsPart : js["parts"]) {
                    if (!jsPart.is_object() || !jsPart.contains("sha256") ||
                        !jsPart["sha256"].is_string()) {
                        strReason = "session_part_invalid";
                        return false;
                    }
                    if (jsPart["sha256"].get<std::string>() == strOwnChunk) {
                        vOtherRefs.push_back("session:" + entry.m_strKey);
                    }
                }
            }
            strAfterKey = page.m_vEntries.back().m_strKey;
            if (!page.m_bTruncated) {
                break;
            }
        }
    }

    // 其它精确 stage reservation。只排除本报告自己的 (blob,index=0,chunk,reservation)。
    {
        std::string strAfterKey;
        while (true) {
            const MetaStateReadSnapshot::Page page = snapshot.scan(
                MetaState::cfMeta(), std::string(ownership::kStageKeyPrefix), strAfterKey,
                nPageSize);
            if (!page.m_bOk) {
                bStorageFailure = true;
                strReason = "stage_authority_scan_failed";
                return false;
            }
            if (page.m_vEntries.empty()) {
                if (page.m_bTruncated) {
                    bStorageFailure = true;
                    strReason = "stage_authority_no_progress";
                    return false;
                }
                break;
            }
            for (const MetaStateReadSnapshot::Entry &entry : page.m_vEntries) {
                if (!fnBudget()) {
                    return false;
                }
                std::string strDecodeReason;
                const std::optional<ownership::StageRecord> optStage =
                    ownership::decodeStageRecord(entry.m_strValue, &strDecodeReason);
                if (!optStage.has_value()) {
                    strReason = "stage_authority_undecodable";
                    return false;
                }
                if (optStage->m_block.m_strChunkId != strOwnChunk) {
                    continue;
                }
                const bool bOwnExact =
                    optStage->m_identity.m_strBlobId == strOwnBlob &&
                    optStage->m_block.m_u32Index == 0 &&
                    optStage->m_block.m_u64Reservation == u64OwnGeneration;
                if (!bOwnExact) {
                    vOtherRefs.push_back("stage:" + optStage->m_identity.m_strBlobId);
                }
            }
            strAfterKey = page.m_vEntries.back().m_strKey;
            if (!page.m_bTruncated) {
                break;
            }
        }
    }
    return true;
}
}  // namespace

std::string retireKey(const std::string &strBlobId) {
    return std::string(kRetireKeyPrefix) + encodeSegment(strBlobId);
}

std::string retireByChunkKey(const std::string &strChunkId, uint64_t u64Generation) {
    return std::string(kRetireByChunkKeyPrefix) + strChunkId + "/" +
           encodeUint64(u64Generation);
}

bool readReportBlobRetireGateState(MetaState &meta, RetireGateState &state,
                                   std::string &strError) {
    state = RetireGateState();
    strError.clear();
    std::optional<std::string> optRaw;
    try {
        optRaw = meta.getGeneric(MetaState::cfMeta(), kReportBlobRetireGateFeatureKey);
    } catch (const std::exception &) {
        strError = "report_blob_retire_gate_read_failed";
        return false;
    }
    if (!optRaw.has_value()) {
        return true;
    }
    state.m_bPresent = true;
    state.m_strRaw = *optRaw;
    try {
        const Json js = parseJsonStrict(*optRaw, "report_blob_retire_gate");
        if (!js.is_object() || !js.contains("schema") || !js["schema"].is_number_unsigned() ||
            !js.contains("enabled") || !js["enabled"].is_boolean() ||
            !js.contains("activated_at_ms") || !js["activated_at_ms"].is_number_integer()) {
            strError = "report_blob_retire_gate_corrupt";
            return false;
        }
        state.m_u64Schema = js["schema"].get<uint64_t>();
        state.m_bEnabled = js["enabled"].get<bool>();
        state.m_i64ActivatedAtMs = js["activated_at_ms"].get<int64_t>();
        if (state.m_u64Schema != 1 || state.m_i64ActivatedAtMs < 0) {
            strError = "report_blob_retire_gate_corrupt";
            return false;
        }
        if (js.contains("activation_id")) {
            if (!js["activation_id"].is_string()) {
                strError = "report_blob_retire_gate_corrupt";
                return false;
            }
            state.m_strActivationId = js["activation_id"].get<std::string>();
        }
        if (js.contains("fingerprint")) {
            if (!js["fingerprint"].is_string()) {
                strError = "report_blob_retire_gate_corrupt";
                return false;
            }
            state.m_strFingerprint = js["fingerprint"].get<std::string>();
        }
        if (!state.m_bEnabled || state.m_strActivationId.size() != 32 ||
            state.m_strFingerprint.size() != 64) {
            strError = "report_blob_retire_gate_corrupt";
            return false;
        }
        return true;
    } catch (const std::exception &) {
        strError = "report_blob_retire_gate_corrupt";
        return false;
    }
}

std::string encodeReportBlobRetireGateMarker(int64_t i64ActivatedAtMs,
                                             const std::string &strActivationId,
                                             const std::string &strFingerprint) {
    return dumpJson({{"schema", 1},
                     {"enabled", true},
                     {"activated_at_ms", i64ActivatedAtMs},
                     {"activation_id", strActivationId},
                     {"fingerprint", strFingerprint}});
}

bool readReportBlobRetireGate(MetaState &meta, bool *pbOk) {
    if (pbOk != nullptr) {
        *pbOk = true;
    }
    RetireGateState state;
    std::string strError;
    if (!readReportBlobRetireGateState(meta, state, strError)) {
        if (pbOk != nullptr) {
            *pbOk = false;
        }
        return false;
    }
    return state.m_bPresent && state.m_bEnabled;
}

std::string freshProofKey(const std::string &strBlobId, uint64_t u64Generation,
                          const std::string &strReplica) {
    return std::string(kFreshProofKeyPrefix) + encodeSegment(strBlobId) + "/" +
           encodeUint64(u64Generation) + "/" + encodeSegment(strReplica);
}

std::string encodeFreshReplicaProof(const FreshReplicaProof &proof) {
    if (!ownership::detail::isHex32(proof.m_strProjectId) ||
        !ownership::detail::isHex32(proof.m_strQueryId) ||
        !ownership::detail::isHex32(proof.m_strBlobId) ||
        !ownership::detail::isBoundedText(proof.m_strReplica,
                                          ownership::kMaxReplicaIdBytes) ||
        !isHexSha256(proof.m_strChunkId) || proof.m_u64StageGeneration == 0 ||
        proof.m_u64Generation == 0 || proof.m_u64Length == 0) {
        return std::string();
    }
    return dumpJson({{"schema", kFreshProofSchema},
                     {"project_id", proof.m_strProjectId},
                     {"query_id", proof.m_strQueryId},
                     {"blob_id", proof.m_strBlobId},
                     {"replica", proof.m_strReplica},
                     {"chunk_id", proof.m_strChunkId},
                     {"stage_generation", proof.m_u64StageGeneration},
                     {"generation", proof.m_u64Generation},
                     {"length", proof.m_u64Length},
                     {"observed_under_physical_lock",
                      proof.m_bObservedUnderPhysicalLock},
                     {"no_existing_file_or_tag_before_create",
                      proof.m_bNoExistingFileOrTagBeforeCreate},
                     {"fresh_create", proof.m_bFreshCreate},
                     {"bytes_verified", proof.m_bBytesVerified}});
}

std::optional<FreshReplicaProof> decodeFreshReplicaProof(std::string_view vRaw,
                                                         std::string *pstrReason) {
    if (pstrReason != nullptr) {
        pstrReason->clear();
    }
    Json js;
    try {
        js = parseJsonStrict(vRaw, "report fresh proof");
    } catch (const std::exception &) {
        if (pstrReason != nullptr) {
            *pstrReason = "fresh_proof_unparsable";
        }
        return std::nullopt;
    }
    try {
        const std::vector<std::string> vFields = {
            "schema", "project_id", "query_id", "blob_id", "replica", "chunk_id",
            "stage_generation", "generation", "length",
            "observed_under_physical_lock", "no_existing_file_or_tag_before_create",
            "fresh_create", "bytes_verified"};
        checkFields(js, vFields, vFields, "report fresh proof");
        if (requireUint64(js, "schema", "report fresh proof") != kFreshProofSchema) {
            if (pstrReason != nullptr) {
                *pstrReason = "fresh_proof_schema";
            }
            return std::nullopt;
        }
        FreshReplicaProof proof;
        proof.m_strProjectId = requireString(js, "project_id", 32, "report fresh proof");
        proof.m_strQueryId = requireString(js, "query_id", 32, "report fresh proof");
        proof.m_strBlobId = requireString(js, "blob_id", 32, "report fresh proof");
        proof.m_strReplica = requireString(js, "replica", ownership::kMaxReplicaIdBytes,
                                           "report fresh proof");
        proof.m_strChunkId = requireString(js, "chunk_id", 64, "report fresh proof");
        proof.m_u64StageGeneration =
            requireUint64(js, "stage_generation", "report fresh proof");
        proof.m_u64Generation = requireUint64(js, "generation", "report fresh proof");
        proof.m_u64Length = requireUint64(js, "length", "report fresh proof");
        const auto fnBool = [&js](const char *szKey) {
            return js[szKey].get<bool>();
        };
        proof.m_bObservedUnderPhysicalLock =
            fnBool("observed_under_physical_lock");
        proof.m_bNoExistingFileOrTagBeforeCreate =
            fnBool("no_existing_file_or_tag_before_create");
        proof.m_bFreshCreate = fnBool("fresh_create");
        proof.m_bBytesVerified = fnBool("bytes_verified");
        if (encodeFreshReplicaProof(proof).empty()) {
            if (pstrReason != nullptr) {
                *pstrReason = "fresh_proof_shape";
            }
            return std::nullopt;
        }
        return proof;
    } catch (const std::exception &) {
        if (pstrReason != nullptr) {
            *pstrReason = "fresh_proof_shape";
        }
        return std::nullopt;
    }
}

MetaState::RawWrite buildFreshReplicaProofWrite(const FreshReplicaProof &proof) {
    const std::string strValue = encodeFreshReplicaProof(proof);
    if (strValue.empty()) {
        return MetaState::RawWrite{};
    }
    return MetaState::rawPut(
        MetaState::cfMeta(),
        freshProofKey(proof.m_strBlobId, proof.m_u64Generation, proof.m_strReplica),
        strValue);
}

FreshProofWriteOutcome planFreshProofWrite(MetaState &meta,
                                          const FreshReplicaProof &proof) {
    FreshProofWriteOutcome outcome;
    const std::string strValue = encodeFreshReplicaProof(proof);
    if (strValue.empty()) {
        outcome.m_strReason = "fresh_proof_shape";
        return outcome;
    }
    const std::string strKey =
        freshProofKey(proof.m_strBlobId, proof.m_u64Generation, proof.m_strReplica);
    std::optional<std::string> optExisting;
    try {
        optExisting = meta.getGeneric(MetaState::cfMeta(), strKey);
    } catch (const std::exception &) {
        outcome.m_eStatus = FreshProofWriteStatus::kStorageFailure;
        outcome.m_strReason = "fresh_proof_read_failed";
        return outcome;
    }
    if (optExisting.has_value()) {
        if (*optExisting == strValue) {
            outcome.m_eStatus = FreshProofWriteStatus::kExistingSame;
            outcome.m_strReason = "fresh_proof_idempotent";
            return outcome;
        }
        outcome.m_strReason = "fresh_proof_value_conflict";
        return outcome;
    }
    outcome.m_eStatus = FreshProofWriteStatus::kReady;
    outcome.m_strReason = "fresh_proof_ready";
    outcome.m_write =
        MetaState::rawPut(MetaState::cfMeta(), strKey, strValue);
    return outcome;
}

std::string encodeRetireRecord(const RetireRecord &record) {
    std::string strReason;
    if (!validRetireRecord(record, strReason)) {
        return std::string();
    }
    return dumpJson({{"schema", kRetireSchema},
                     {"project_id", record.m_strProjectId},
                     {"query_id", record.m_strQueryId},
                     {"blob_id", record.m_strBlobId},
                     {"report_sha256", record.m_strReportSha256},
                     {"size_bytes", record.m_u64SizeBytes},
                     {"owner_generation", record.m_u64OwnerGeneration},
                     {"purged_revision", record.m_u64PurgedRevision},
                     {"chunk_id", record.m_strChunkId},
                     {"chunk_generation", record.m_u64ChunkGeneration},
                     {"chunk_length", record.m_u64ChunkLength},
                     {"deleted_at_ms", record.m_i64DeletedAtMs},
                     {"target_replicas", record.m_vTargetReplicas},
                     {"state", record.m_strState}});
}

std::optional<RetireRecord> decodeRetireRecord(std::string_view vRaw,
                                               std::string *pstrReason) {
    if (pstrReason != nullptr) {
        pstrReason->clear();
    }
    Json js;
    try {
        js = parseJsonStrict(vRaw, "report retire record");
    } catch (const std::exception &) {
        if (pstrReason != nullptr) {
            *pstrReason = "retire_record_unparsable";
        }
        return std::nullopt;
    }
    try {
        const std::vector<std::string> vFields = {
            "schema", "project_id", "query_id", "blob_id", "report_sha256",
            "size_bytes", "owner_generation", "purged_revision", "chunk_id",
            "chunk_generation", "chunk_length", "deleted_at_ms",
            "target_replicas", "state"};
        checkFields(js, vFields, vFields, "report retire record");
        if (requireUint64(js, "schema", "report retire record") != kRetireSchema) {
            if (pstrReason != nullptr) {
                *pstrReason = "retire_record_schema";
            }
            return std::nullopt;
        }
        RetireRecord record;
        record.m_strProjectId = requireString(js, "project_id", 32, "report retire record");
        record.m_strQueryId = requireString(js, "query_id", 32, "report retire record");
        record.m_strBlobId = requireString(js, "blob_id", 32, "report retire record");
        record.m_strReportSha256 =
            requireString(js, "report_sha256", 64, "report retire record");
        record.m_u64SizeBytes = requireUint64(js, "size_bytes", "report retire record");
        record.m_u64OwnerGeneration =
            requireUint64(js, "owner_generation", "report retire record");
        record.m_u64PurgedRevision =
            requireUint64(js, "purged_revision", "report retire record");
        record.m_strChunkId = requireString(js, "chunk_id", 64, "report retire record");
        record.m_u64ChunkGeneration =
            requireUint64(js, "chunk_generation", "report retire record");
        record.m_u64ChunkLength =
            requireUint64(js, "chunk_length", "report retire record");
        record.m_i64DeletedAtMs = static_cast<int64_t>(
            requireUint64(js, "deleted_at_ms", "report retire record"));
        record.m_vTargetReplicas = ownership::detail::requireStringArray(
            js, "target_replicas", kMaxTargetReplicas, ownership::kMaxReplicaIdBytes);
        record.m_strState = requireString(js, "state", 16, "report retire record");
        std::string strReason;
        if (!validRetireRecord(record, strReason)) {
            if (pstrReason != nullptr) {
                *pstrReason = strReason;
            }
            return std::nullopt;
        }
        return record;
    } catch (const std::exception &) {
        if (pstrReason != nullptr) {
            *pstrReason = "retire_record_shape";
        }
        return std::nullopt;
    }
}

RetireOutcome planRetire(MetaState &meta, const RetireRequest &request) {
    RetireOutcome outcome;
    const auto reject = [&outcome](RetireStatus eStatus, std::string strReason) {
        outcome.m_eStatus = eStatus;
        outcome.m_strReason = std::move(strReason);
        outcome.m_vWrites.clear();
        outcome.m_record = RetireRecord();
        return outcome;
    };
    if (!request.m_auth.m_bCanWrite ||
        request.m_auth.m_strProjectId != request.m_strProjectId) {
        return reject(RetireStatus::kInvalidRequest, "unauthorized");
    }
    if (!ownership::detail::isHex32(request.m_strProjectId) ||
        !ownership::detail::isHex32(request.m_strQueryId) ||
        !ownership::detail::isHex32(request.m_strBlobId) || request.m_u64ApplyIndex == 0 ||
        request.m_i64NowMs < 0) {
        return reject(RetireStatus::kInvalidRequest, "retire_invalid");
    }
    bool bGateOk = true;
    const bool bGateEnabled = lineage_report_blob::readReportBlobGate(meta, &bGateOk);
    if (!bGateOk) {
        return reject(RetireStatus::kStorageFailure, "cv47_report_blob_gate_read_failed");
    }
    if (!bGateEnabled) {
        return reject(RetireStatus::kNotEligible, "cv47_report_blob_gate_disabled");
    }
    bool bRetireGateOk = true;
    const bool bRetireGateEnabled = readReportBlobRetireGate(meta, &bRetireGateOk);
    if (!bRetireGateOk) {
        return reject(RetireStatus::kStorageFailure, "cv47_retire_gate_read_failed");
    }
    if (!bRetireGateEnabled) {
        return reject(RetireStatus::kNotEligible, "cv47_retire_gate_disabled");
    }
    if (!meta.chunkGcV2Enabled()) {
        return reject(RetireStatus::kGcV2Disabled, "chunk_gc_v2_disabled");
    }

    std::optional<std::string> optOwner;
    try {
        optOwner = meta.getGeneric(MetaState::cfMeta(), ownership::ownerKey(request.m_strBlobId));
    } catch (const std::exception &) {
        return reject(RetireStatus::kStorageFailure, "owner_read_failed");
    }
    if (!optOwner.has_value()) {
        return reject(RetireStatus::kNotEligible, "owner_missing");
    }
    std::string strOwnerReason;
    const std::optional<RetireOwnerRecord> optOwnerRecord =
        decodeRetireOwnerRecord(*optOwner, &strOwnerReason);
    if (!optOwnerRecord.has_value()) {
        return reject(RetireStatus::kOwnerConflict,
                      strOwnerReason.empty() ? "owner_corrupt" : strOwnerReason);
    }
    const RetireOwnerRecord &owner = *optOwnerRecord;
    if (request.m_strExpectedOwnerValue.empty() ||
        request.m_strExpectedOwnerValue != *optOwner) {
        return reject(RetireStatus::kOwnerConflict, "owner_value_cas_mismatch");
    }
    if (owner.m_strProjectId != request.m_strProjectId ||
        owner.m_strOwnerId != request.m_strQueryId ||
        owner.m_strBlobId != request.m_strBlobId) {
        return reject(RetireStatus::kOwnerConflict, "owner_identity_mismatch");
    }
    if (owner.m_strState != ownership::kOwnerStatePurged || !owner.m_bGcEligible ||
        owner.m_bAdopted || owner.m_u64PurgedRevision == 0) {
        return reject(RetireStatus::kNotEligible, "owner_not_gc_candidate");
    }

    Json jsReport;
    std::optional<std::string> optReportRaw;
    try {
        optReportRaw = meta.getGeneric(
            MetaState::cfMeta(), reportRecordKey(request.m_strProjectId, request.m_strQueryId));
    } catch (const std::exception &) {
        return reject(RetireStatus::kStorageFailure, "report_read_failed");
    }
    if (!optReportRaw.has_value()) {
        return reject(RetireStatus::kTombstoneConflict, "report_tombstone_missing");
    }
    try {
        jsReport = parseJsonStrict(*optReportRaw, "血缘报告记录");
    } catch (const std::exception &) {
        return reject(RetireStatus::kTombstoneConflict, "report_corrupt");
    }
    std::string strDecodeReportReason;
    const std::optional<ReportFacts> optFacts = decodeReport(dumpJson(jsReport),
                                                             strDecodeReportReason);
    if (!optFacts.has_value()) {
        return reject(RetireStatus::kTombstoneConflict,
                      strDecodeReportReason.empty() ? "report_corrupt"
                                                    : strDecodeReportReason);
    }
    if (!optFacts->m_bPurged ||
        optFacts->m_u64Revision != owner.m_u64PurgedRevision ||
        (!optFacts->m_strReportSha256.empty() &&
         optFacts->m_strReportSha256 != owner.m_strReportSha256) ||
        (!optFacts->m_strBlobId.empty() &&
         optFacts->m_strBlobId != request.m_strBlobId)) {
        return reject(RetireStatus::kTombstoneConflict, "report_tombstone_mismatch");
    }

    std::optional<std::string> optHold;
    try {
        optHold = meta.getGeneric(MetaState::cfMeta(),
                                  keyObjectChunk(request.m_strBlobId, 0));
    } catch (const std::exception &) {
        return reject(RetireStatus::kStorageFailure, "hold_read_failed");
    }
    if (!optHold.has_value()) {
        return reject(RetireStatus::kHoldConflict, "hold_missing");
    }
    std::string strHoldReason;
    const std::optional<HoldRecord> optHoldRecord = decodeHold(*optHold, strHoldReason);
    if (!optHoldRecord.has_value()) {
        return reject(RetireStatus::kHoldConflict,
                      strHoldReason.empty() ? "hold_corrupt" : strHoldReason);
    }
    const HoldRecord &hold = *optHoldRecord;
    if (hold.m_u64Length != owner.m_u64SizeBytes ||
        hold.m_u64StageEpoch != owner.m_u64Generation) {
        return reject(RetireStatus::kHoldConflict, "hold_not_owner_exact");
    }
    try {
        std::vector<MetaState::RawEntry> vHolds;
        if (!meta.scanGenericWithKeysChecked(MetaState::cfMeta(),
                                             keyObjectChunkPrefix(request.m_strBlobId),
                                             vHolds)) {
            return reject(RetireStatus::kStorageFailure, "hold_scan_failed");
        }
        if (vHolds.size() != 1 ||
            vHolds[0].m_strKey != keyObjectChunk(request.m_strBlobId, 0)) {
            return reject(RetireStatus::kHoldConflict, "extra_object_holds");
        }
    } catch (const std::exception &) {
        return reject(RetireStatus::kStorageFailure, "hold_scan_exception");
    }

    std::optional<std::string> optObject;
    try {
        optObject = meta.getGeneric(MetaState::cfMeta(), keyObject(request.m_strBlobId));
    } catch (const std::exception &) {
        return reject(RetireStatus::kStorageFailure, "object_read_failed");
    }
    if (!optObject.has_value()) {
        return reject(RetireStatus::kObjectConflict, "object_missing");
    }
    const std::optional<ObjectRecord> optObjectRecord =
        MetaState::decodeObjectValue(*optObject);
    if (!optObjectRecord.has_value()) {
        return reject(RetireStatus::kObjectConflict, "object_corrupt");
    }
    const ObjectRecord &object = *optObjectRecord;
    if (object.m_strObjectId != request.m_strBlobId ||
        object.m_strTenant != request.m_strProjectId ||
        object.m_u64Size != owner.m_u64SizeBytes ||
        object.m_u32ChunkCount != 1 || object.m_vChunks.size() != 1 ||
        object.m_vChunks[0].m_u32Index != 0 ||
        object.m_vChunks[0].m_strChunkId != hold.m_strChunkId ||
        object.m_vChunks[0].m_u64Length != hold.m_u64Length ||
        object.m_strSha256 != hold.m_strChunkId ||
        object.m_eState != ObjectState::kCommitted) {
        return reject(RetireStatus::kObjectConflict, "object_not_exact");
    }

    std::optional<std::string> optChunk;
    try {
        optChunk = meta.getGeneric(MetaState::cfChunks(), keyChunk(hold.m_strChunkId));
    } catch (const std::exception &) {
        return reject(RetireStatus::kStorageFailure, "chunk_read_failed");
    }
    if (!optChunk.has_value()) {
        return reject(RetireStatus::kChunkConflict, "chunk_record_missing");
    }
    const std::optional<ChunkRecord> optChunkRecord =
        metastate_detail::decodeChunk(*optChunk);
    if (!optChunkRecord.has_value()) {
        return reject(RetireStatus::kChunkConflict, "chunk_record_corrupt");
    }
    const ChunkRecord &chunk = *optChunkRecord;
    if (chunk.m_strChunkId != hold.m_strChunkId ||
        chunk.m_u64Length != hold.m_u64Length ||
        chunk.m_strSha256 != hold.m_strChunkId ||
        chunk.m_u64Generation != hold.m_u64Generation ||
        !canonicalDurableSubset(chunk.m_vReplicaNodes, hold.m_vTargetReplicas) ||
        chunk.m_eState != ChunkState::kCommitted) {
        return reject(RetireStatus::kChunkConflict, "chunk_record_not_exact");
    }

    std::optional<std::string> optChunkGen;
    try {
        optChunkGen = meta.getGeneric(MetaState::cfChunks(),
                                      MetaState::keyChunkGeneration(hold.m_strChunkId));
    } catch (const std::exception &) {
        return reject(RetireStatus::kStorageFailure, "chunk_generation_read_failed");
    }
    if (!optChunkGen.has_value()) {
        return reject(RetireStatus::kChunkGenerationConflict, "chunk_generation_missing");
    }
    std::string strGenerationReason;
    const std::optional<ChunkGenerationRecord> optGeneration =
        decodeChunkGeneration(*optChunkGen, strGenerationReason);
    if (!optGeneration.has_value()) {
        return reject(RetireStatus::kChunkGenerationConflict,
                      strGenerationReason.empty() ? "chunk_generation_corrupt"
                                                  : strGenerationReason);
    }
    if (optGeneration->m_u64Generation != hold.m_u64Generation ||
        optGeneration->m_u64MaxGc >= hold.m_u64Generation) {
        return reject(RetireStatus::kChunkGenerationConflict, "chunk_generation_mismatch");
    }

    // 确定性权威引用证明：在 planner 内直接扫描 object/ 族、会话与其它 stage，绝不信任
    // 调用方布尔值。只排除本报告自己的精确 (blob,index=0,chunk,generation)。
    std::vector<std::string> vOtherRefs;
    std::string strAuthorityReason;
    bool bAuthorityStorageFailure = false;
    if (!collectOtherChunkRefs(meta, request.m_strBlobId, hold.m_strChunkId,
                               hold.m_u64Generation, request.m_u64AuthorityMaxEntries,
                               request.m_u64AuthorityPageSize, vOtherRefs,
                               strAuthorityReason, bAuthorityStorageFailure)) {
        return reject(bAuthorityStorageFailure ? RetireStatus::kStorageFailure
                                               : RetireStatus::kAuthorityIncomplete,
                      strAuthorityReason);
    }
    if (!vOtherRefs.empty()) {
        return reject(RetireStatus::kChunkRefConflict, "other_authoritative_ref");
    }

    bool bStagePresent = false;
    std::optional<std::string> optStage;
    try {
        optStage = meta.getGeneric(MetaState::cfMeta(),
                                   ownership::stageKey(request.m_strBlobId));
    } catch (const std::exception &) {
        return reject(RetireStatus::kStorageFailure, "stage_read_failed");
    }
    if (optStage.has_value()) {
        bStagePresent = true;
        std::string strStageReason;
        const std::optional<ownership::StageRecord> optStageRecord =
            ownership::decodeStageRecord(*optStage, &strStageReason);
        if (!optStageRecord.has_value()) {
            return reject(RetireStatus::kStageConflict, "stage_corrupt");
        }
        if (!ownership::sameStageIdentity(optStageRecord->m_identity,
                                          ownership::StageIdentity{
                                              owner.m_strProjectId, owner.m_strOwnerId,
                                              owner.m_strBlobId, owner.m_strReportSha256,
                                              owner.m_u64SizeBytes,
                                              owner.m_u64Generation}) ||
            optStageRecord->m_block.m_strChunkId != hold.m_strChunkId ||
            optStageRecord->m_block.m_u64Length != hold.m_u64Length ||
            optStageRecord->m_block.m_u64Reservation != hold.m_u64Generation) {
            return reject(RetireStatus::kStageConflict, "stage_not_owner_exact");
        }
    }

    bool bFencePresent = false;
    lineage_report_blob::StageFenceRecord fenceRecord;
    try {
        const std::optional<std::string> optFence = meta.getGeneric(
            MetaState::cfMeta(), lineage_report_blob::stageFenceKey(request.m_strBlobId));
        if (optFence.has_value()) {
            bFencePresent = true;
            std::string strFenceReason;
            const std::optional<lineage_report_blob::StageFenceRecord> optFenceRecord =
                lineage_report_blob::decodeStageFenceRecord(*optFence, &strFenceReason);
            if (!optFenceRecord.has_value()) {
                return reject(RetireStatus::kStageConflict, "stage_fence_corrupt");
            }
            fenceRecord = *optFenceRecord;
            if (fenceRecord.m_strProjectId != owner.m_strProjectId ||
                fenceRecord.m_strQueryId != owner.m_strOwnerId ||
                fenceRecord.m_strBlobId != owner.m_strBlobId ||
                fenceRecord.m_strReportSha256 != owner.m_strReportSha256 ||
                fenceRecord.m_u64SizeBytes != owner.m_u64SizeBytes ||
                fenceRecord.m_u64StageGeneration != owner.m_u64Generation ||
                fenceRecord.m_vFrozenTargets != hold.m_vTargetReplicas) {
                return reject(RetireStatus::kStageConflict, "stage_fence_not_owner_exact");
            }
        }
    } catch (const std::exception &) {
        return reject(RetireStatus::kStorageFailure, "stage_fence_read_failed");
    }
    if (bFencePresent &&
        chunk.m_u64PlacementEpoch != fenceRecord.m_u64PlacementEpoch) {
        return reject(RetireStatus::kStageConflict, "chunk_placement_epoch_changed");
    }

    bool bOwnChunkRef = false;
    try {
        std::vector<MetaState::RawEntry> vRefs;
        if (!meta.scanGenericWithKeysChecked(MetaState::cfChunkRefs(),
                                             keyChunkRefPrefix(hold.m_strChunkId), vRefs)) {
            return reject(RetireStatus::kStorageFailure, "chunkref_scan_failed");
        }
        const std::string strOwnKey =
            keyChunkRefObject(hold.m_strChunkId, request.m_strBlobId, 0);
        for (const MetaState::RawEntry &entry : vRefs) {
            if (entry.m_strKey != strOwnKey) {
                return reject(RetireStatus::kChunkRefConflict, "other_chunkref");
            }
        }
        bOwnChunkRef = !vRefs.empty();
    } catch (const std::exception &) {
        return reject(RetireStatus::kStorageFailure, "chunkref_scan_exception");
    }

    std::vector<std::string> vSortedTargets;
    if (!normalizeChunkGcReplicaNodes(hold.m_vTargetReplicas, vSortedTargets) ||
        vSortedTargets.empty()) {
        return reject(RetireStatus::kChunkConflict, "target_replicas_invalid");
    }
    ChunkGcTask task;
    task.m_strChunkId = hold.m_strChunkId;
    task.m_u64Generation = hold.m_u64Generation;
    task.m_vReplicaNodes = vSortedTargets;
    task.m_i64DeletedAtMs = request.m_i64NowMs;
    const std::string strPending = encodeChunkGcTaskValue(task);
    const std::string strTombstone = encodeChunkGcTombstoneValue(task);
    if (strPending.empty() || strTombstone.empty()) {
        return reject(RetireStatus::kInvalidRequest, "chunk_gc_task_shape");
    }

    try {
        std::vector<MetaState::RawEntry> vPending;
        if (!meta.scanGenericWithKeysChecked(
                MetaState::cfChunks(), keyChunkGcPendingPrefix(hold.m_strChunkId),
                vPending)) {
            return reject(RetireStatus::kStorageFailure, "pending_scan_failed");
        }
        for (const MetaState::RawEntry &entry : vPending) {
            if (entry.m_strKey !=
                    keyChunkGcPending(hold.m_strChunkId, hold.m_u64Generation) ||
                entry.m_strValue != strPending) {
                return reject(RetireStatus::kPendingConflict, "other_pending_generation");
            }
        }
        if (const std::optional<std::string> optExistingTombstone =
                meta.getChunkGc(hold.m_strChunkId);
            optExistingTombstone.has_value()) {
            Json jsTombstone;
            try {
                jsTombstone = parseJsonStrict(*optExistingTombstone, "ChunkGc");
            } catch (const std::exception &) {
                return reject(RetireStatus::kPendingConflict, "existing_tombstone_corrupt");
            }
            ChunkGcTask existingTask;
            std::string strProjectionReason;
            if (!chunkGcTombstoneProjection(jsTombstone, existingTask,
                                            &strProjectionReason) ||
                existingTask.m_strChunkId != hold.m_strChunkId ||
                existingTask.m_u64Generation != hold.m_u64Generation ||
                existingTask.m_vReplicaNodes != vSortedTargets ||
                existingTask.m_i64DeletedAtMs != request.m_i64NowMs) {
                return reject(RetireStatus::kPendingConflict, "existing_tombstone_conflict");
            }
        }
        if (const std::optional<std::string> optPending =
                meta.getChunkGcPending(hold.m_strChunkId, hold.m_u64Generation);
            optPending.has_value() && *optPending != strPending) {
            return reject(RetireStatus::kPendingConflict, "existing_pending_conflict");
        }
    } catch (const std::exception &) {
        return reject(RetireStatus::kStorageFailure, "gc_task_read_failed");
    }

    // 只读取 stage-scope 持久 fresh 证明；不从调用方入参、也不在重试时通过 fresh RPC 重建。
    std::vector<std::string> vProofKeys;
    vProofKeys.reserve(hold.m_vTargetReplicas.size());
    for (const std::string &strReplica : hold.m_vTargetReplicas) {
        const std::string strProofKey =
            freshProofKey(request.m_strBlobId, hold.m_u64Generation, strReplica);
        std::optional<std::string> optProof;
        try {
            optProof = meta.getGeneric(MetaState::cfMeta(), strProofKey);
        } catch (const std::exception &) {
            return reject(RetireStatus::kStorageFailure, "fresh_proof_read_failed");
        }
        if (!optProof.has_value()) {
            return reject(RetireStatus::kFreshProofMissing, "fresh_proof_missing");
        }
        std::string strProofReason;
        const std::optional<FreshReplicaProof> optFresh =
            decodeFreshReplicaProof(*optProof, &strProofReason);
        if (!optFresh.has_value()) {
            return reject(RetireStatus::kFreshProofConflict,
                          strProofReason.empty() ? "fresh_proof_corrupt"
                                                 : strProofReason);
        }
        if (optFresh->m_strProjectId != owner.m_strProjectId ||
            optFresh->m_strQueryId != owner.m_strOwnerId ||
            optFresh->m_strBlobId != owner.m_strBlobId ||
            optFresh->m_strReplica != strReplica ||
            optFresh->m_u64StageGeneration != owner.m_u64Generation ||
            optFresh->m_strChunkId != hold.m_strChunkId ||
            optFresh->m_u64Generation != hold.m_u64Generation ||
            optFresh->m_u64Length != hold.m_u64Length) {
            return reject(RetireStatus::kFreshProofConflict, "fresh_proof_not_stage_scope");
        }
        std::string strProofShapeReason;
        if (!proofMatchesTarget(*optFresh, hold, strProofShapeReason) ||
            !optFresh->m_bObservedUnderPhysicalLock ||
            !optFresh->m_bNoExistingFileOrTagBeforeCreate ||
            !optFresh->m_bFreshCreate || !optFresh->m_bBytesVerified) {
            return reject(RetireStatus::kFreshProofConflict,
                          strProofShapeReason.empty() ? "fresh_proof_incomplete"
                                                      : strProofShapeReason);
        }
        vProofKeys.push_back(strProofKey);
    }

    // exact (chunk,generation) -> retire identity point index：completion 不再全前缀扫描。
    const std::string strIdentityKey =
        retireByChunkKey(hold.m_strChunkId, hold.m_u64Generation);
    std::optional<std::string> optIdentity;
    try {
        optIdentity = meta.getGeneric(MetaState::cfMeta(), strIdentityKey);
    } catch (const std::exception &) {
        return reject(RetireStatus::kStorageFailure, "retire_identity_read_failed");
    }
    if (optIdentity.has_value()) {
        try {
            const Json jsIdentity = parseJsonStrict(*optIdentity, "retire identity");
            if (jsIdentity.value("project_id", std::string()) != owner.m_strProjectId ||
                jsIdentity.value("blob_id", std::string()) != owner.m_strBlobId ||
                jsIdentity.value("owner_generation", uint64_t{0}) !=
                    owner.m_u64Generation) {
                return reject(RetireStatus::kOwnerConflict,
                              "chunk_generation_retire_identity_conflict");
            }
        } catch (const std::exception &) {
            return reject(RetireStatus::kOwnerConflict, "retire_identity_corrupt");
        }
    }
    const Json jsIdentity = {{"schema", 1},
                             {"project_id", owner.m_strProjectId},
                             {"blob_id", owner.m_strBlobId},
                             {"owner_generation", owner.m_u64Generation},
                             {"chunk_id", hold.m_strChunkId},
                             {"chunk_generation", hold.m_u64Generation}};
    RetireRecord record;
    record.m_strProjectId = owner.m_strProjectId;
    record.m_strQueryId = owner.m_strOwnerId;
    record.m_strBlobId = owner.m_strBlobId;
    record.m_strReportSha256 = owner.m_strReportSha256;
    record.m_u64SizeBytes = owner.m_u64SizeBytes;
    record.m_u64OwnerGeneration = owner.m_u64Generation;
    record.m_u64PurgedRevision = owner.m_u64PurgedRevision;
    record.m_strChunkId = hold.m_strChunkId;
    record.m_u64ChunkGeneration = hold.m_u64Generation;
    record.m_u64ChunkLength = hold.m_u64Length;
    record.m_i64DeletedAtMs = request.m_i64NowMs;
    record.m_vTargetReplicas = hold.m_vTargetReplicas;
    record.m_strState = kOwnerStateRetiring;
    const std::string strRecordRaw = encodeRetireRecord(record);
    if (strRecordRaw.empty()) {
        return reject(RetireStatus::kInvalidRequest, "retire_record_encode");
    }

    RetireOwnerRecord retiringOwner = owner;
    retiringOwner.m_strState = kOwnerStateRetiring;
    retiringOwner.m_bGcEligible = true;
    retiringOwner.m_bAdopted = false;
    const std::string strOwnerRaw = encodeRetireOwnerRecord(retiringOwner);
    if (strOwnerRaw.empty()) {
        return reject(RetireStatus::kOwnerConflict, "retiring_owner_encode");
    }

    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(MetaState::cfChunks(),
                                        keyChunkGcTombstone(hold.m_strChunkId), strTombstone));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfChunks(), MetaState::keyChunkGeneration(hold.m_strChunkId),
        encodeGeneration(optGeneration->m_u64Generation, optGeneration->m_u64LastIndex,
                         std::max(optGeneration->m_u64MaxGc, hold.m_u64Generation))));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfChunks(),
        keyChunkGcPending(hold.m_strChunkId, hold.m_u64Generation), strPending));
    for (const std::string &strProofKey : vProofKeys) {
        vWrites.push_back(MetaState::rawDelete(MetaState::cfMeta(), strProofKey));
    }
    vWrites.push_back(
        MetaState::rawDelete(MetaState::cfChunks(), keyChunk(hold.m_strChunkId)));
    vWrites.push_back(
        MetaState::rawDelete(MetaState::cfMeta(), keyObject(request.m_strBlobId)));
    vWrites.push_back(
        MetaState::rawDelete(MetaState::cfMeta(), keyObjectChunk(request.m_strBlobId, 0)));
    if (bOwnChunkRef) {
        vWrites.push_back(MetaState::rawDelete(
            MetaState::cfChunkRefs(),
            keyChunkRefObject(hold.m_strChunkId, request.m_strBlobId, 0)));
    }
    if (bStagePresent) {
        vWrites.push_back(MetaState::rawDelete(
            MetaState::cfMeta(), ownership::stageKey(request.m_strBlobId)));
    }
    if (bFencePresent) {
        vWrites.push_back(MetaState::rawDelete(
            MetaState::cfMeta(), lineage_report_blob::stageFenceKey(request.m_strBlobId)));
    }
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), strIdentityKey, dumpJson(jsIdentity)));
    vWrites.push_back(
        MetaState::rawPut(MetaState::cfMeta(), retireKey(request.m_strBlobId), strRecordRaw));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ownership::ownerKey(request.m_strBlobId), strOwnerRaw));

    outcome.m_eStatus = RetireStatus::kOk;
    outcome.m_strReason = "retire_ready";
    outcome.m_record = record;
    outcome.m_vWrites = std::move(vWrites);
    return outcome;
}

RetireOutcome retire(MetaState &meta, const RetireRequest &request) {
    RetireOutcome outcome = planRetire(meta, request);
    if (outcome.m_eStatus != RetireStatus::kOk) {
        return outcome;
    }
    if (!meta.applyBatch(outcome.m_vWrites)) {
        outcome.m_eStatus = RetireStatus::kStorageFailure;
        outcome.m_strReason = "retire_apply_failed";
        return outcome;
    }
    return outcome;
}

RetireCompletionOutcome planRetireCompletion(MetaState &meta,
                                             const RetireCompletionRequest &request) {
    RetireCompletionOutcome outcome;
    const auto reject = [&outcome](RetireStatus eStatus, std::string strReason) {
        outcome.m_eStatus = eStatus;
        outcome.m_strReason = std::move(strReason);
        outcome.m_vWrites.clear();
        return outcome;
    };
    if (!ownership::detail::isHex32(request.m_strProjectId) ||
        !ownership::detail::isHex32(request.m_strBlobId) ||
        request.m_u64OwnerGeneration == 0) {
        return reject(RetireStatus::kInvalidRequest, "completion_invalid");
    }

    std::optional<std::string> optRetire;
    try {
        optRetire = meta.getGeneric(MetaState::cfMeta(), retireKey(request.m_strBlobId));
    } catch (const std::exception &) {
        return reject(RetireStatus::kStorageFailure, "retire_record_read_failed");
    }
    if (!optRetire.has_value()) {
        return reject(RetireStatus::kNotEligible, "retire_record_missing");
    }
    std::string strRecordReason;
    const std::optional<RetireRecord> optRecord =
        decodeRetireRecord(*optRetire, &strRecordReason);
    if (!optRecord.has_value()) {
        return reject(RetireStatus::kOwnerConflict,
                      strRecordReason.empty() ? "retire_record_corrupt" : strRecordReason);
    }
    RetireRecord record = *optRecord;
    if (record.m_strProjectId != request.m_strProjectId ||
        record.m_strBlobId != request.m_strBlobId ||
        record.m_u64OwnerGeneration != request.m_u64OwnerGeneration) {
        return reject(RetireStatus::kOwnerConflict, "retire_record_identity_mismatch");
    }
    if (request.m_strExpectedRetireValue.empty() ||
        request.m_strExpectedRetireValue != *optRetire) {
        return reject(RetireStatus::kOwnerConflict, "retire_record_value_cas_mismatch");
    }

    bool bGateOk = true;
    const bool bGateEnabled = lineage_report_blob::readReportBlobGate(meta, &bGateOk);
    if (!bGateOk) {
        return reject(RetireStatus::kStorageFailure, "cv47_report_blob_gate_read_failed");
    }
    if (!bGateEnabled) {
        return reject(RetireStatus::kNotEligible, "cv47_report_blob_gate_disabled");
    }
    bool bRetireGateOk = true;
    const bool bRetireGateEnabled = readReportBlobRetireGate(meta, &bRetireGateOk);
    if (!bRetireGateOk) {
        return reject(RetireStatus::kStorageFailure, "cv47_retire_gate_read_failed");
    }
    if (!bRetireGateEnabled) {
        return reject(RetireStatus::kNotEligible, "cv47_retire_gate_disabled");
    }
    if (!meta.chunkGcV2Enabled()) {
        return reject(RetireStatus::kGcV2Disabled, "chunk_gc_v2_disabled");
    }

    std::optional<std::string> optOwner;
    try {
        optOwner = meta.getGeneric(MetaState::cfMeta(),
                                   ownership::ownerKey(request.m_strBlobId));
    } catch (const std::exception &) {
        return reject(RetireStatus::kStorageFailure, "owner_read_failed");
    }
    if (!optOwner.has_value()) {
        return reject(RetireStatus::kOwnerConflict, "owner_missing");
    }
    std::string strOwnerReason;
    const std::optional<RetireOwnerRecord> optOwnerRecord =
        decodeRetireOwnerRecord(*optOwner, &strOwnerReason);
    if (!optOwnerRecord.has_value()) {
        return reject(RetireStatus::kOwnerConflict,
                      strOwnerReason.empty() ? "owner_corrupt" : strOwnerReason);
    }
    if (request.m_strExpectedOwnerValue.empty() ||
        request.m_strExpectedOwnerValue != *optOwner) {
        return reject(RetireStatus::kOwnerConflict, "owner_value_cas_mismatch");
    }
    if (optOwnerRecord->m_strProjectId != request.m_strProjectId ||
        optOwnerRecord->m_strBlobId != request.m_strBlobId ||
        optOwnerRecord->m_u64Generation != request.m_u64OwnerGeneration) {
        return reject(RetireStatus::kOwnerConflict, "owner_identity_mismatch");
    }
    if (record.m_strState == kOwnerStateRetired &&
        optOwnerRecord->m_strState == kOwnerStateRetired) {
        // 已完成重试：CAS 已匹配，幂等成功且不写。
        outcome.m_eStatus = RetireStatus::kOk;
        outcome.m_strReason = "retire_already_complete";
        return outcome;
    }
    if (record.m_strState != kOwnerStateRetiring ||
        optOwnerRecord->m_strState != kOwnerStateRetiring) {
        return reject(RetireStatus::kOwnerConflict, "owner_not_retiring_exact");
    }

    // exact (chunk,generation) -> retire identity point index；无全前缀扫描。
    if (request.m_strChunkId != record.m_strChunkId ||
        request.m_u64ChunkGeneration != record.m_u64ChunkGeneration) {
        return reject(RetireStatus::kOwnerConflict, "completion_chunk_generation_mismatch");
    }
    const std::string strIdentityKey =
        retireByChunkKey(record.m_strChunkId, record.m_u64ChunkGeneration);
    std::optional<std::string> optIdentity;
    try {
        optIdentity = meta.getGeneric(MetaState::cfMeta(), strIdentityKey);
    } catch (const std::exception &) {
        return reject(RetireStatus::kStorageFailure, "retire_identity_read_failed");
    }
    if (!optIdentity.has_value()) {
        return reject(RetireStatus::kOwnerConflict, "retire_identity_missing");
    }
    try {
        const Json jsIdentity = parseJsonStrict(*optIdentity, "retire identity");
        if (jsIdentity.value("project_id", std::string()) != record.m_strProjectId ||
            jsIdentity.value("blob_id", std::string()) != request.m_strBlobId ||
            jsIdentity.value("owner_generation", uint64_t{0}) !=
                request.m_u64OwnerGeneration) {
            return reject(RetireStatus::kOwnerConflict,
                          "retire_identity_owner_mismatch");
        }
    } catch (const std::exception &) {
        return reject(RetireStatus::kOwnerConflict, "retire_identity_corrupt");
    }

    std::vector<MetaState::RawEntry> vPending;
    try {
        if (!meta.scanGenericWithKeysChecked(
                MetaState::cfChunks(), keyChunkGcPendingPrefix(record.m_strChunkId),
                vPending)) {
            return reject(RetireStatus::kStorageFailure, "pending_scan_failed");
        }
    } catch (const std::exception &) {
        return reject(RetireStatus::kStorageFailure, "pending_read_failed");
    }
    std::vector<std::string> vSortedTargets;
    if (!normalizeChunkGcReplicaNodes(record.m_vTargetReplicas, vSortedTargets) ||
        vSortedTargets.empty()) {
        return reject(RetireStatus::kCompletionProofMissing,
                      "retire_record_targets_invalid");
    }
    ChunkGcTask task;
    task.m_strChunkId = record.m_strChunkId;
    task.m_u64Generation = record.m_u64ChunkGeneration;
    task.m_vReplicaNodes = vSortedTargets;
    task.m_i64DeletedAtMs = record.m_i64DeletedAtMs;
    const std::string strExpectedPending = encodeChunkGcTaskValue(task);
    if (strExpectedPending.empty()) {
        return reject(RetireStatus::kInvalidRequest, "pending_task_shape");
    }
    bool bDeletePending = false;
    const std::string strOwnPendingKey =
        keyChunkGcPending(record.m_strChunkId, record.m_u64ChunkGeneration);
    for (const MetaState::RawEntry &entry : vPending) {
        if (entry.m_strKey != strOwnPendingKey || entry.m_strValue != strExpectedPending) {
            return reject(RetireStatus::kPendingConflict, "pending_value_conflict");
        }
        bDeletePending = true;
    }

    if (request.m_vReplicaOutcomes.size() != record.m_vTargetReplicas.size()) {
        return reject(RetireStatus::kCompletionProofMissing, "completion_outcome_count");
    }
    std::vector<std::string> vSeen;
    for (const ReplicaRetireOutcome &completion : request.m_vReplicaOutcomes) {
        if (std::find(record.m_vTargetReplicas.begin(), record.m_vTargetReplicas.end(),
                      completion.m_strReplica) == record.m_vTargetReplicas.end()) {
            return reject(RetireStatus::kCompletionProofMissing,
                          "completion_extra_replica");
        }
        if (std::find(vSeen.begin(), vSeen.end(), completion.m_strReplica) != vSeen.end()) {
            return reject(RetireStatus::kCompletionProofMissing,
                          "completion_duplicate_replica");
        }
        vSeen.push_back(completion.m_strReplica);
        if (completion.m_u64Generation != record.m_u64ChunkGeneration) {
            return reject(RetireStatus::kCompletionProofMissing,
                          "completion_generation_mismatch");
        }
        if (!chunkRetireOutcomeIsConfirmed(completion.m_eOutcome)) {
            return reject(RetireStatus::kCompletionProofMissing,
                          "completion_not_confirmed");
        }
    }

    record.m_strState = kOwnerStateRetired;
    const std::string strRecordRaw = encodeRetireRecord(record);
    RetireOwnerRecord retiredOwner = *optOwnerRecord;
    retiredOwner.m_strState = kOwnerStateRetired;
    const std::string strOwnerRaw = encodeRetireOwnerRecord(retiredOwner);
    if (strRecordRaw.empty() || strOwnerRaw.empty()) {
        return reject(RetireStatus::kInvalidRequest, "retired_encode_failed");
    }
    outcome.m_vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), retireKey(request.m_strBlobId), strRecordRaw));
    outcome.m_vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ownership::ownerKey(request.m_strBlobId), strOwnerRaw));
    outcome.m_vWrites.push_back(
        MetaState::rawDelete(MetaState::cfMeta(), strIdentityKey));
    if (bDeletePending) {
        // 与 owner/retire 记录同一批删除 pending：crash 后即使 generic pending 已删，
        // 也能凭 owner RETIRING + 完整 retire 记录 + 已确认 outcomes 完成，不依赖
        // “pending absent”作为唯一证明。
        outcome.m_vWrites.push_back(
            MetaState::rawDelete(MetaState::cfChunks(), strOwnPendingKey));
    }
    outcome.m_eStatus = RetireStatus::kOk;
    outcome.m_strReason = "retire_complete_ready";
    return outcome;
}

RetireCompletionOutcome completeRetire(MetaState &meta,
                                       const RetireCompletionRequest &request) {
    RetireCompletionOutcome outcome = planRetireCompletion(meta, request);
    if (outcome.m_eStatus != RetireStatus::kOk) {
        return outcome;
    }
    if (!meta.applyBatch(outcome.m_vWrites)) {
        outcome.m_eStatus = RetireStatus::kStorageFailure;
        outcome.m_strReason = "retire_complete_apply_failed";
        return outcome;
    }
    return outcome;
}

bool readApplyCheckpoint(MetaState &meta, const std::string &strKey,
                         uint64_t u64ApplyIndex, bool &bMatched,
                         Json &jsCachedResponse, std::string &strError) {
    bMatched = false;
    if (u64ApplyIndex == 0) {
        return true;
    }
    std::optional<std::string> optRaw;
    try {
        optRaw = meta.getGeneric(MetaState::cfMeta(), strKey);
    } catch (const std::exception &) {
        strError = "apply_checkpoint_read_failed";
        return false;
    }
    if (!optRaw.has_value()) {
        return true;
    }
    try {
        const Json js = parseJsonStrict(*optRaw, "report blob apply checkpoint");
        checkFields(js, {"schema", "apply_index", "response"},
                    {"schema", "apply_index", "response"},
                    "report blob apply checkpoint");
        if (requireUint64(js, "schema", "report blob apply checkpoint") != 1 ||
            !js["response"].is_object()) {
            strError = "apply_checkpoint_corrupt";
            return false;
        }
        if (requireUint64(js, "apply_index", "report blob apply checkpoint") ==
            u64ApplyIndex) {
            bMatched = true;
            jsCachedResponse = js["response"];
        }
        return true;
    } catch (const std::exception &) {
        strError = "apply_checkpoint_corrupt";
        return false;
    }
}

MetaState::RawWrite makeApplyCheckpointWrite(const std::string &strKey,
                                             uint64_t u64ApplyIndex,
                                             const Json &jsResponse) {
    return MetaState::rawPut(
        MetaState::cfMeta(), strKey,
        dumpJson({{"schema", 1}, {"apply_index", u64ApplyIndex}, {"response", jsResponse}}));
}

CommandApplyOutcome applyRetireCommand(MetaState &meta, const Json &jsCmd,
                                       uint64_t u64ApplyIndex) {
    CommandApplyOutcome outcome;
    bool bMatched = false;
    std::string strCheckpointErr;
    if (!readApplyCheckpoint(meta, kRetireCmdLastApplyKey, u64ApplyIndex, bMatched,
                             outcome.m_jsResponse, strCheckpointErr)) {
        outcome.m_bStorageFailure = true;
        outcome.m_strCode = "database_unavailable";
        outcome.m_strMessage = strCheckpointErr;
        return outcome;
    }
    if (bMatched) {
        outcome.m_bOk = true;
        return outcome;
    }
    const std::string strProjectId = jsCmd.value("project_id", std::string());
    const std::string strQueryId = jsCmd.value("query_id", std::string());
    const std::string strBlobId = jsCmd.value("blob_id", std::string());
    const int64_t i64NowMs = jsCmd.value("now_ms", int64_t{0});
    std::optional<std::string> optOwner;
    try {
        optOwner = meta.getGeneric(MetaState::cfMeta(), ownership::ownerKey(strBlobId));
    } catch (const std::exception &) {
        outcome.m_bStorageFailure = true;
        outcome.m_strCode = "database_unavailable";
        outcome.m_strMessage = "owner read failed";
        return outcome;
    }
    RetireRequest request;
    request.m_strProjectId = strProjectId;
    request.m_strQueryId = strQueryId;
    request.m_strBlobId = strBlobId;
    request.m_u64ApplyIndex = u64ApplyIndex;
    request.m_i64NowMs = i64NowMs;
    request.m_strExpectedOwnerValue = optOwner.value_or(std::string());
    request.m_auth.m_strProjectId = strProjectId;
    request.m_auth.m_bCanWrite = true;
    RetireOutcome plan = planRetire(meta, request);
    outcome.m_jsResponse = {{"retired", plan.m_eStatus == RetireStatus::kOk},
                            {"reason", plan.m_strReason}};
    if (plan.m_eStatus != RetireStatus::kOk) {
        if (plan.m_eStatus == RetireStatus::kStorageFailure) {
            outcome.m_bStorageFailure = true;
            outcome.m_strCode = "database_unavailable";
        } else {
            outcome.m_strCode = plan.m_eStatus == RetireStatus::kFreshProofMissing
                                    ? "fresh_proof_missing"
                                    : "report_retire_refused";
        }
        outcome.m_strMessage = plan.m_strReason;
        return outcome;
    }
    if (u64ApplyIndex > 0) {
        plan.m_vWrites.push_back(makeApplyCheckpointWrite(
            kRetireCmdLastApplyKey, u64ApplyIndex, outcome.m_jsResponse));
    }
    if (!meta.applyBatch(plan.m_vWrites)) {
        outcome.m_bStorageFailure = true;
        outcome.m_strCode = "database_unavailable";
        outcome.m_strMessage = "retire apply failed";
        return outcome;
    }
    outcome.m_bOk = true;
    return outcome;
}

CommandApplyOutcome applyRetireCompletionCommand(MetaState &meta, const Json &jsCmd,
                                                 uint64_t u64ApplyIndex) {
    CommandApplyOutcome outcome;
    bool bMatched = false;
    std::string strCheckpointErr;
    if (!readApplyCheckpoint(meta, kRetireCompleteLastApplyKey, u64ApplyIndex, bMatched,
                             outcome.m_jsResponse, strCheckpointErr)) {
        outcome.m_bStorageFailure = true;
        outcome.m_strCode = "database_unavailable";
        outcome.m_strMessage = strCheckpointErr;
        return outcome;
    }
    if (bMatched) {
        outcome.m_bOk = true;
        return outcome;
    }
    RetireCompletionRequest request;
    request.m_strProjectId = jsCmd.value("project_id", std::string());
    request.m_strBlobId = jsCmd.value("blob_id", std::string());
    request.m_strChunkId = jsCmd.value("chunk_id", std::string());
    request.m_u64ChunkGeneration =
        jsCmd.value("chunk_generation", uint64_t{0});
    request.m_u64OwnerGeneration =
        jsCmd.value("owner_generation", uint64_t{0});
    request.m_strExpectedRetireValue =
        jsCmd.value("expected_retire_value", std::string());
    request.m_strExpectedOwnerValue =
        jsCmd.value("expected_owner_value", std::string());
    if (!jsCmd.contains("replica_outcomes") ||
        !jsCmd["replica_outcomes"].is_array()) {
        outcome.m_strCode = "invalid_request";
        outcome.m_strMessage = "replica_outcomes missing";
        return outcome;
    }
    for (const Json &jsOutcome : jsCmd["replica_outcomes"]) {
        if (!jsOutcome.is_object()) {
            outcome.m_strCode = "invalid_request";
            outcome.m_strMessage = "replica_outcome shape";
            return outcome;
        }
        ReplicaRetireOutcome replica;
        replica.m_strReplica = jsOutcome.value("replica", std::string());
        replica.m_u64Generation = jsOutcome.value("generation", uint64_t{0});
        const int nOutcome = jsOutcome.value("outcome", 0);
        if (nOutcome < 0 || nOutcome > 4) {
            outcome.m_strCode = "invalid_request";
            outcome.m_strMessage = "replica_outcome enum";
            return outcome;
        }
        replica.m_eOutcome = static_cast<ChunkRetireOutcome>(nOutcome);
        request.m_vReplicaOutcomes.push_back(std::move(replica));
    }
    RetireCompletionOutcome plan = planRetireCompletion(meta, request);
    outcome.m_jsResponse = {{"completed", plan.m_eStatus == RetireStatus::kOk},
                            {"reason", plan.m_strReason}};
    if (plan.m_eStatus != RetireStatus::kOk) {
        if (plan.m_eStatus == RetireStatus::kStorageFailure) {
            outcome.m_bStorageFailure = true;
            outcome.m_strCode = "database_unavailable";
        } else {
            outcome.m_strCode = "report_retire_completion_refused";
        }
        outcome.m_strMessage = plan.m_strReason;
        return outcome;
    }
    if (u64ApplyIndex > 0) {
        plan.m_vWrites.push_back(makeApplyCheckpointWrite(
            kRetireCompleteLastApplyKey, u64ApplyIndex, outcome.m_jsResponse));
    }
    if (!meta.applyBatch(plan.m_vWrites)) {
        outcome.m_bStorageFailure = true;
        outcome.m_strCode = "database_unavailable";
        outcome.m_strMessage = "completion apply failed";
        return outcome;
    }
    outcome.m_bOk = true;
    return outcome;
}

}  // namespace sp::engine::lineage_report_retire
