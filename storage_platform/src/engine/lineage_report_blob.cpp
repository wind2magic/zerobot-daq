/**
 * @file lineage_report_blob.cpp
 * @brief §13.3.1 report Blob 运行时入口的有界实现。
 *
 * 不修改共享 command/apply/chunk 头；所有新键都落在本文件的命名空间内。生产接入点见文件
 * 末尾的注释与最终报告。
 */

#include "engine/lineage_report_blob.h"
#include "engine/lineage_report_retire.h"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "common/crypto.h"
#include "common/error.h"
#include "common/pathcheck.h"
#include "engine/engine_internal.h"
#include "engine/keycodec.h"
#include "engine/metastate_internal.h"

namespace sp::engine::lineage_report_blob {

namespace ownership = lineage_report_ownership;
namespace publish_ns = lineage_report_publish;
namespace stage_ns = lineage_report_stage;

namespace {

constexpr std::size_t kMaxFenceStateBytes = 32;
constexpr std::size_t kMaxObservedAtBytes = 128;
constexpr std::size_t kMaxTargetReplicas = ownership::kMaxReplicasPerBlock;

bool isPausedPlacementState(const std::string &strState) {
    return strState == "PLANNING" || strState == "RUNNING" || strState == "RETIRING";
}

bool authorized(const RequestAuthorization &auth, const std::string &strProjectId) {
    return auth.m_bCanWrite && !auth.m_strProjectId.empty() &&
           auth.m_strProjectId == strProjectId;
}

bool isPrintableAscii(const std::string &strText) {
    if (strText.empty()) {
        return false;
    }
    for (const unsigned char byByte : strText) {
        if (byByte < 0x20 || byByte > 0x7e) {
            return false;
        }
    }
    return true;
}

bool validIdempotencyShape(const publish_ns::PublishIdempotency &idempotency) {
    if (!idempotency.present()) {
        return true;
    }
    return idempotency.m_strTenant.size() <= 128 &&
           isPrintableAscii(idempotency.m_strTenant) &&
           idempotency.m_strKey.size() <= 128 && isPrintableAscii(idempotency.m_strKey) &&
           isHexSha256(idempotency.m_strFingerprint) &&
           idempotency.m_u64Status >= 100 && idempotency.m_u64Status <= 599 &&
           idempotency.m_i64CreatedAtMs >= 0;
}

bool validIdentityShape(const ownership::StageIdentity &identity) {
    return ownership::detail::isHex32(identity.m_strProjectId) &&
           ownership::detail::isHex32(identity.m_strQueryId) &&
           ownership::detail::isHex32(identity.m_strBlobId) &&
           isHexSha256(identity.m_strReportSha256) && identity.m_u64SizeBytes > 0 &&
           identity.m_u64SizeBytes <= ownership::kReportMaxBytes;
}

bool validFenceShape(const PlacementFence &fence, std::string &strReason) {
    // placement epoch 0 是真实 fresh-cluster 默认值（placementState 缺键时返回 0）；
    // 不要求迁移/伪造正数 epoch。
    if (fence.m_strState.empty() || fence.m_strState.size() > kMaxFenceStateBytes ||
        !isValidUtf8(fence.m_strState)) {
        strReason = "placement_state_invalid";
        return false;
    }
    if (fence.m_vFrozenTargets.empty() ||
        fence.m_vFrozenTargets.size() > kMaxTargetReplicas) {
        strReason = "frozen_targets_invalid";
        return false;
    }
    for (std::size_t nIndex = 0; nIndex < fence.m_vFrozenTargets.size(); ++nIndex) {
        if (!ownership::detail::isBoundedText(fence.m_vFrozenTargets[nIndex],
                                              ownership::kMaxReplicaIdBytes) ||
            std::find(fence.m_vFrozenTargets.begin(),
                      fence.m_vFrozenTargets.begin() +
                          static_cast<std::ptrdiff_t>(nIndex),
                      fence.m_vFrozenTargets[nIndex]) !=
                fence.m_vFrozenTargets.begin() + static_cast<std::ptrdiff_t>(nIndex)) {
            strReason = "frozen_targets_invalid";
            return false;
        }
    }
    return true;
}

std::string reportRecordKey(const std::string &strProjectId, const std::string &strQueryId) {
    return "lineage/query/" + encodeSegment(strProjectId) + "/" + strQueryId;
}

std::string quotaKey(const std::string &strProjectId) {
    return "lineage/quota/" + encodeSegment(strProjectId);
}

bool readQuotaReports(MetaState &meta, const std::string &strProjectId, uint64_t &u64Reports,
                      std::string &strReason, bool *pbReadFailure = nullptr) {
    u64Reports = 0;
    if (pbReadFailure != nullptr) {
        *pbReadFailure = false;
    }
    std::optional<std::string> optRaw;
    try {
        optRaw = meta.getGeneric(MetaState::cfMeta(), quotaKey(strProjectId));
    } catch (const std::exception &) {
        if (pbReadFailure != nullptr) {
            *pbReadFailure = true;
        }
        strReason = "quota_read_failed";
        return false;
    }
    if (!optRaw.has_value()) {
        return true;
    }
    Json js;
    try {
        js = parseJsonStrict(*optRaw, "lineage quota");
    } catch (const std::exception &) {
        strReason = "quota_unparsable";
        return false;
    }
    if (!js.is_object()) {
        strReason = "quota_not_object";
        return false;
    }
    const auto iter = js.find("reports");
    if (iter == js.end()) {
        return true;
    }
    if (iter->is_number_unsigned()) {
        u64Reports = iter->get<uint64_t>();
        return true;
    }
    if (iter->is_number_integer() && iter->get<int64_t>() >= 0) {
        u64Reports = static_cast<uint64_t>(iter->get<int64_t>());
        return true;
    }
    strReason = "quota_reports_invalid";
    return false;
}

bool readQuotaForPurge(MetaState &meta, const std::string &strProjectId, Json &jsQuota,
                       std::string &strReason, bool *pbReadFailure = nullptr) {
    jsQuota = Json{{"reports", 0}, {"active_imports", 0}};
    if (pbReadFailure != nullptr) {
        *pbReadFailure = false;
    }
    std::optional<std::string> optRaw;
    try {
        optRaw = meta.getGeneric(MetaState::cfMeta(), quotaKey(strProjectId));
    } catch (const std::exception &) {
        if (pbReadFailure != nullptr) {
            *pbReadFailure = true;
        }
        strReason = "quota_read_failed";
        return false;
    }
    if (!optRaw.has_value()) {
        return true;
    }
    Json js;
    try {
        js = parseJsonStrict(*optRaw, "lineage quota");
    } catch (const std::exception &) {
        strReason = "quota_unparsable";
        return false;
    }
    if (!js.is_object()) {
        strReason = "quota_not_object";
        return false;
    }
    const auto fnRead = [&js, &strReason](const char *szKey, uint64_t &u64Out) {
        const auto iter = js.find(szKey);
        if (iter == js.end()) {
            u64Out = 0;
            return true;
        }
        if (iter->is_number_unsigned()) {
            u64Out = iter->get<uint64_t>();
            return true;
        }
        if (iter->is_number_integer() && iter->get<int64_t>() >= 0) {
            u64Out = static_cast<uint64_t>(iter->get<int64_t>());
            return true;
        }
        strReason = std::string("quota_field_invalid_") + szKey;
        return false;
    };
    uint64_t u64Reports = 0;
    uint64_t u64ActiveImports = 0;
    if (!fnRead("reports", u64Reports) || !fnRead("active_imports", u64ActiveImports)) {
        return false;
    }
    jsQuota = js;
    jsQuota["reports"] = u64Reports;
    jsQuota["active_imports"] = u64ActiveImports;
    return true;
}

bool readStageGeneration(MetaState &meta, const std::string &strProjectId, uint64_t &u64Out,
                         std::string &strReason, bool *pbReadFailure = nullptr) {
    u64Out = 0;
    if (pbReadFailure != nullptr) {
        *pbReadFailure = false;
    }
    std::optional<std::string> optRaw;
    try {
        optRaw = meta.getGeneric(MetaState::cfMeta(), stageGenerationKey(strProjectId));
    } catch (const std::exception &) {
        if (pbReadFailure != nullptr) {
            *pbReadFailure = true;
        }
        strReason = "stage_generation_read_failed";
        return false;
    }
    if (!optRaw.has_value()) {
        return true;
    }
    try {
        const Json js = parseJsonStrict(*optRaw, "report stage generation");
        checkFields(js, {"schema", "generation"}, {"schema", "generation"},
                    "report stage generation");
        if (requireUint64(js, "schema", "report stage generation") != kStageGenerationSchema) {
            strReason = "stage_generation_schema";
            return false;
        }
        u64Out = requireUint64(js, "generation", "report stage generation");
    } catch (const std::exception &) {
        strReason = "stage_generation_corrupt";
        return false;
    }
    return true;
}

std::string encodeStageGeneration(uint64_t u64Generation) {
    return dumpJson({{"schema", kStageGenerationSchema}, {"generation", u64Generation}});
}

bool fenceMatchesRecord(const StageFenceRecord &record, const PlacementFence &fence,
                        uint64_t u64PgId) {
    return record.m_u64PlacementEpoch == fence.m_u64Epoch &&
           record.m_strPlacementState == fence.m_strState &&
           record.m_vFrozenTargets == fence.m_vFrozenTargets &&
           record.m_u64PgId == u64PgId;
}

bool readFenceRecord(MetaState &meta, const std::string &strBlobId, StageFenceRecord &record,
                     bool &bPresent, std::string &strReason,
                     bool *pbReadFailure = nullptr) {
    bPresent = false;
    if (pbReadFailure != nullptr) {
        *pbReadFailure = false;
    }
    std::optional<std::string> optRaw;
    try {
        optRaw = meta.getGeneric(MetaState::cfMeta(), stageFenceKey(strBlobId));
    } catch (const std::exception &) {
        if (pbReadFailure != nullptr) {
            *pbReadFailure = true;
        }
        strReason = "stage_fence_read_failed";
        return false;
    }
    if (!optRaw.has_value()) {
        return true;
    }
    std::string strDecodeReason;
    const std::optional<StageFenceRecord> optRecord =
        decodeStageFenceRecord(*optRaw, &strDecodeReason);
    if (!optRecord.has_value()) {
        strReason = strDecodeReason.empty() ? "stage_fence_corrupt" : strDecodeReason;
        return false;
    }
    record = *optRecord;
    bPresent = true;
    return true;
}

BlobStatus mapStageStatus(stage_ns::StageBuildStatus eStatus) {
    switch (eStatus) {
        case stage_ns::StageBuildStatus::kReady:
            return BlobStatus::kOk;
        case stage_ns::StageBuildStatus::kReplayExisting:
            return BlobStatus::kReplayExisting;
        case stage_ns::StageBuildStatus::kAlreadyReceived:
            return BlobStatus::kAlreadyReceived;
        case stage_ns::StageBuildStatus::kAlreadyPurged:
            return BlobStatus::kAlreadyPurged;
        case stage_ns::StageBuildStatus::kGateDisabled:
            return BlobStatus::kGateDisabled;
        case stage_ns::StageBuildStatus::kQuotaExceeded:
        case stage_ns::StageBuildStatus::kStagingCountExceeded:
        case stage_ns::StageBuildStatus::kStagingBytesExceeded:
            return BlobStatus::kQuotaExceeded;
        case stage_ns::StageBuildStatus::kReportTooLarge:
        case stage_ns::StageBuildStatus::kInvalidRequest:
            return BlobStatus::kInvalidRequest;
        case stage_ns::StageBuildStatus::kStageConflict:
        case stage_ns::StageBuildStatus::kObjectCollision:
        case stage_ns::StageBuildStatus::kOwnerCollision:
        case stage_ns::StageBuildStatus::kHoldCollision:
        case stage_ns::StageBuildStatus::kQueryConflict:
        case stage_ns::StageBuildStatus::kGenerationConflict:
        case stage_ns::StageBuildStatus::kGenerationExhausted:
            return BlobStatus::kStageConflict;
        case stage_ns::StageBuildStatus::kRecordCorrupt:
        case stage_ns::StageBuildStatus::kCounterCorrupt:
            return BlobStatus::kStageCorrupt;
        case stage_ns::StageBuildStatus::kStorageFailure:
            return BlobStatus::kStorageFailure;
        case stage_ns::StageBuildStatus::kInternalError:
            return BlobStatus::kInternalError;
    }
    return BlobStatus::kInternalError;
}

BlobStatus mapPublishStatus(publish_ns::PublishBuildStatus eStatus) {
    using P = publish_ns::PublishBuildStatus;
    switch (eStatus) {
        case P::kReady:
            return BlobStatus::kOk;
        case P::kReplayExisting:
            return BlobStatus::kReplayExisting;
        case P::kAlreadyReceived:
            return BlobStatus::kAlreadyReceived;
        case P::kAlreadyPurged:
            return BlobStatus::kAlreadyPurged;
        case P::kGateDisabled:
            return BlobStatus::kGateDisabled;
        case P::kStageMissing:
            return BlobStatus::kStageMissing;
        case P::kStageConflict:
        case P::kQueryConflict:
        case P::kObjectCollision:
        case P::kOwnerCollision:
        case P::kChunkRefCollision:
            return BlobStatus::kStageConflict;
        case P::kStageCorrupt:
        case P::kReportRecordCorrupt:
            return BlobStatus::kStageCorrupt;
        case P::kHoldMissing:
        case P::kHoldConflict:
        case P::kHoldCorrupt:
        case P::kChunkGenerationMissing:
        case P::kChunkGenerationConflict:
        case P::kChunkGenerationCorrupt:
        case P::kChunkRecordMissing:
        case P::kChunkRecordConflict:
        case P::kChunkRecordCorrupt:
        case P::kFileEvidenceUnverified:
        case P::kFileEvidenceMismatch:
            return BlobStatus::kChunkRecordConflict;
        case P::kChunkStateNotCommitted:
            return BlobStatus::kChunkNotCommitted;
        case P::kReportQuotaExceeded:
            return BlobStatus::kQuotaExceeded;
        case P::kQuotaCorrupt:
        case P::kStagingCounterCorrupt:
            return BlobStatus::kQuotaCorrupt;
        case P::kIdempotencyRecordCorrupt:
        case P::kIdempotencyConflict:
        case P::kStateAmbiguous:
            return BlobStatus::kIdempotencyConflict;
        case P::kInvalidRequest:
            return BlobStatus::kInvalidRequest;
        case P::kStorageFailure:
            return BlobStatus::kStorageFailure;
        case P::kInternalError:
            return BlobStatus::kInternalError;
    }
    return BlobStatus::kInternalError;
}

bool readReportRecord(MetaState &meta, const std::string &strProjectId,
                      const std::string &strQueryId, Json &jsRecord, bool &bPresent,
                      std::string &strReason, bool *pbReadFailure = nullptr) {
    bPresent = false;
    if (pbReadFailure != nullptr) {
        *pbReadFailure = false;
    }
    std::optional<std::string> optRaw;
    try {
        optRaw = meta.getGeneric(MetaState::cfMeta(),
                                 reportRecordKey(strProjectId, strQueryId));
    } catch (const std::exception &) {
        if (pbReadFailure != nullptr) {
            *pbReadFailure = true;
        }
        strReason = "report_read_failed";
        return false;
    }
    if (!optRaw.has_value()) {
        return true;
    }
    try {
        jsRecord = parseJsonStrict(*optRaw, "血缘报告记录");
    } catch (const std::exception &) {
        strReason = "report_record_unparsable";
        return false;
    }
    if (!jsRecord.is_object() || !jsRecord.contains("purged") ||
        !jsRecord["purged"].is_boolean()) {
        strReason = "report_record_shape";
        return false;
    }
    bPresent = true;
    return true;
}

bool readIdempotencyFingerprint(MetaState &meta,
                                const publish_ns::PublishIdempotency &idempotency,
                                bool &bPresent, Json &jsExisting, std::string &strReason,
                                bool *pbReadFailure = nullptr) {
    bPresent = false;
    if (pbReadFailure != nullptr) {
        *pbReadFailure = false;
    }
    std::optional<std::string> optRaw;
    try {
        optRaw = meta.getGeneric(MetaState::cfIdempotency(),
                                 keyIdempotency(idempotency.m_strTenant,
                                                idempotency.m_strKey));
    } catch (const std::exception &) {
        if (pbReadFailure != nullptr) {
            *pbReadFailure = true;
        }
        strReason = "idempotency_read_failed";
        return false;
    }
    if (!optRaw.has_value()) {
        return true;
    }
    try {
        jsExisting = parseJsonStrict(*optRaw, "idempotency record");
    } catch (const std::exception &) {
        strReason = "idempotency_record_corrupt";
        return false;
    }
    if (!jsExisting.is_object() || !jsExisting.contains("fingerprint") ||
        !jsExisting["fingerprint"].is_string()) {
        strReason = "idempotency_record_shape";
        return false;
    }
    bPresent = true;
    return true;
}

}  // namespace

std::string stageFenceKey(const std::string &strBlobId) {
    return std::string(kStageFenceKeyPrefix) + encodeSegment(strBlobId);
}

std::string stageGenerationKey(const std::string &strProjectId) {
    return std::string(kStageGenerationKeyPrefix) + encodeSegment(strProjectId);
}

std::string stageIndexKey(const std::string &strProjectId, const std::string &strQueryId) {
    return std::string(kStageIndexKeyPrefix) + encodeSegment(strProjectId) + "/" +
           strQueryId;
}

std::string deriveBlobId(const std::string &strProjectId, const std::string &strQueryId,
                         const std::string &strReportSha256) {
    return sha256Hex("sp-lineage-report-blob-id-v1|" + strProjectId + "|" + strQueryId +
                     "|" + strReportSha256)
        .substr(0, 32);
}

std::string encodeStageFenceRecord(const StageFenceRecord &record) {
    std::string strReason;
    if (!validIdentityShape(ownership::StageIdentity{
            record.m_strProjectId, record.m_strQueryId, record.m_strBlobId,
            record.m_strReportSha256, record.m_u64SizeBytes, record.m_u64StageGeneration})) {
        return std::string();
    }
    if (record.m_strPlacementState.empty() ||
        record.m_strPlacementState.size() > kMaxFenceStateBytes ||
        !isValidUtf8(record.m_strPlacementState) || record.m_vFrozenTargets.empty() ||
        record.m_vFrozenTargets.size() > kMaxTargetReplicas) {
        return std::string();
    }
    for (std::size_t nIndex = 0; nIndex < record.m_vFrozenTargets.size(); ++nIndex) {
        if (!ownership::detail::isBoundedText(record.m_vFrozenTargets[nIndex],
                                              ownership::kMaxReplicaIdBytes) ||
            std::find(record.m_vFrozenTargets.begin(),
                      record.m_vFrozenTargets.begin() +
                          static_cast<std::ptrdiff_t>(nIndex),
                      record.m_vFrozenTargets[nIndex]) !=
                record.m_vFrozenTargets.begin() + static_cast<std::ptrdiff_t>(nIndex)) {
            return std::string();
        }
    }
    return dumpJson({{"schema", kStageFenceSchema},
                     {"project_id", record.m_strProjectId},
                     {"query_id", record.m_strQueryId},
                     {"blob_id", record.m_strBlobId},
                     {"report_sha256", record.m_strReportSha256},
                     {"size_bytes", record.m_u64SizeBytes},
                     {"stage_generation", record.m_u64StageGeneration},
                     {"observed_at", record.m_strObservedAt},
                     {"as_of_registration_seq", record.m_u64AsOfRegistrationSeq},
                     {"placement_epoch", record.m_u64PlacementEpoch},
                     {"pg_id", record.m_u64PgId},
                     {"placement_state", record.m_strPlacementState},
                     {"frozen_targets", record.m_vFrozenTargets}});
}

std::optional<StageFenceRecord> decodeStageFenceRecord(std::string_view vRaw,
                                                       std::string *pstrReason) {
    if (pstrReason != nullptr) {
        pstrReason->clear();
    }
    Json js;
    try {
        js = parseJsonStrict(vRaw, "report stage fence");
    } catch (const std::exception &) {
        if (pstrReason != nullptr) {
            *pstrReason = "stage_fence_unparsable";
        }
        return std::nullopt;
    }
    try {
        const std::vector<std::string> vFields = {
            "schema", "project_id", "query_id", "blob_id", "report_sha256",
            "size_bytes", "stage_generation", "observed_at",
            "as_of_registration_seq", "placement_epoch", "pg_id",
            "placement_state", "frozen_targets"};
        checkFields(js, vFields, vFields, "report stage fence");
        if (requireUint64(js, "schema", "report stage fence") != kStageFenceSchema) {
            if (pstrReason != nullptr) {
                *pstrReason = "stage_fence_schema";
            }
            return std::nullopt;
        }
        StageFenceRecord record;
        record.m_strProjectId = requireString(js, "project_id", 32, "report stage fence");
        record.m_strQueryId = requireString(js, "query_id", 32, "report stage fence");
        record.m_strBlobId = requireString(js, "blob_id", 32, "report stage fence");
        record.m_strReportSha256 =
            requireString(js, "report_sha256", 64, "report stage fence");
        record.m_u64SizeBytes = requireUint64(js, "size_bytes", "report stage fence");
        record.m_u64StageGeneration =
            requireUint64(js, "stage_generation", "report stage fence");
        record.m_strObservedAt =
            requireString(js, "observed_at", kMaxObservedAtBytes, "report stage fence");
        record.m_u64AsOfRegistrationSeq =
            requireUint64(js, "as_of_registration_seq", "report stage fence");
        record.m_u64PlacementEpoch =
            requireUint64(js, "placement_epoch", "report stage fence");
        record.m_u64PgId = requireUint64(js, "pg_id", "report stage fence");
        record.m_strPlacementState =
            requireString(js, "placement_state", kMaxFenceStateBytes, "report stage fence");
        record.m_vFrozenTargets = ownership::detail::requireStringArray(
            js, "frozen_targets", kMaxTargetReplicas, ownership::kMaxReplicaIdBytes);
        if (encodeStageFenceRecord(record).empty()) {
            if (pstrReason != nullptr) {
                *pstrReason = "stage_fence_shape";
            }
            return std::nullopt;
        }
        return record;
    } catch (const std::exception &) {
        if (pstrReason != nullptr) {
            *pstrReason = "stage_fence_shape";
        }
        return std::nullopt;
    }
}

bool readStageIndex(MetaState &meta, const std::string &strProjectId,
                     const std::string &strQueryId, StageFenceRecord &record,
                     bool &bPresent, std::string &strReason,
                     bool *pbReadFailure = nullptr) {
    bPresent = false;
    if (pbReadFailure != nullptr) {
        *pbReadFailure = false;
    }
    std::optional<std::string> optRaw;
    try {
        optRaw = meta.getGeneric(MetaState::cfMeta(),
                                 stageIndexKey(strProjectId, strQueryId));
    } catch (const std::exception &) {
        if (pbReadFailure != nullptr) {
            *pbReadFailure = true;
        }
        strReason = "stage_index_read_failed";
        return false;
    }
    if (!optRaw.has_value()) {
        return true;
    }
    std::string strDecodeReason;
    const std::optional<StageFenceRecord> optRecord =
        decodeStageFenceRecord(*optRaw, &strDecodeReason);
    if (!optRecord.has_value() || optRecord->m_strProjectId != strProjectId ||
        optRecord->m_strQueryId != strQueryId) {
        strReason = strDecodeReason.empty() ? "stage_index_corrupt" : strDecodeReason;
        return false;
    }
    record = *optRecord;
    bPresent = true;
    return true;
}

Json makeStageResponse(const ownership::StageRecord &stage,
                       const StageFenceRecord &fence) {
    return Json{{"query_id", stage.m_identity.m_strQueryId},
                {"report_sha256", stage.m_identity.m_strReportSha256},
                {"blob_id", stage.m_identity.m_strBlobId},
                {"size_bytes", stage.m_identity.m_u64SizeBytes},
                {"stage_generation", stage.m_identity.m_u64Generation},
                {"chunk_id", stage.m_block.m_strChunkId},
                {"chunk_length", stage.m_block.m_u64Length},
                {"chunk_generation", stage.m_block.m_u64Reservation},
                {"chunk_target_replicas", stage.m_block.m_vTargetReplicas},
                {"observed_at", fence.m_strObservedAt},
                {"as_of_registration_seq", fence.m_u64AsOfRegistrationSeq},
                {"placement_epoch", fence.m_u64PlacementEpoch},
                {"placement_state", fence.m_strPlacementState},
                {"pg_id", fence.m_u64PgId},
                {"frozen_targets", fence.m_vFrozenTargets},
                {"revision", 1}};
}

bool readReportBlobGate(MetaState &meta, bool *pbOk) {
    if (pbOk != nullptr) {
        *pbOk = true;
    }
    std::optional<std::string> optRaw;
    try {
        optRaw = meta.getGeneric(MetaState::cfMeta(), kReportBlobGateFeatureKey);
    } catch (const std::exception &) {
        if (pbOk != nullptr) {
            *pbOk = false;
        }
        return false;
    }
    if (!optRaw.has_value()) {
        return false;
    }
    try {
        const Json js = parseJsonStrict(*optRaw, "report_blob_gate");
        if (!js.is_object() || !js.contains("enabled") || !js["enabled"].is_boolean()) {
            if (pbOk != nullptr) {
                *pbOk = false;
            }
            return false;
        }
        return js["enabled"].get<bool>();
    } catch (const std::exception &) {
        if (pbOk != nullptr) {
            *pbOk = false;
        }
        return false;
    }
}

StageOutcome planStage(MetaState &meta, const StageRequest &request) {
    StageOutcome outcome;
    const auto reject = [&outcome](BlobStatus eStatus, std::string strReason) {
        outcome.m_eStatus = eStatus;
        outcome.m_strReason = std::move(strReason);
        outcome.m_vWrites.clear();
        return outcome;
    };

    if (!authorized(request.m_auth, request.m_identity.m_strProjectId)) {
        return reject(BlobStatus::kUnauthorized, "unauthorized");
    }
    if (request.m_u64ApplyIndex == 0) {
        return reject(BlobStatus::kInvalidRequest, "apply_index_invalid");
    }
    ownership::StageIdentity initialIdentity = request.m_identity;
    if (initialIdentity.m_strBlobId.empty()) {
        initialIdentity.m_strBlobId = deriveBlobId(
            initialIdentity.m_strProjectId, initialIdentity.m_strQueryId,
            initialIdentity.m_strReportSha256);
    }
    if (!validIdentityShape(initialIdentity)) {
        return reject(BlobStatus::kInvalidRequest, "identity_invalid");
    }
    std::string strFenceReason;
    if (!validFenceShape(request.m_fence, strFenceReason)) {
        return reject(BlobStatus::kInvalidRequest, strFenceReason);
    }
    if (isPausedPlacementState(request.m_fence.m_strState)) {
        return reject(BlobStatus::kPlacementPaused, "placement_write_paused");
    }
    if (request.m_u64PgId > std::numeric_limits<uint32_t>::max()) {
        return reject(BlobStatus::kInvalidRequest, "pg_id_invalid");
    }
    if (request.m_block.m_vTargetReplicas != request.m_fence.m_vFrozenTargets) {
        return reject(BlobStatus::kInvalidRequest, "stage_targets_not_fence");
    }

    // 0) 可选 stage 幂等回执：同指纹先回放；异指纹冲突。
    if (!validIdempotencyShape(request.m_idempotency)) {
        return reject(BlobStatus::kInvalidRequest, "idempotency_invalid");
    }
    bool bIdemReplay = false;
    bool bIdemPresent = false;
    Json jsIdemResponse = Json::object();
    if (request.m_idempotency.present()) {
        Json jsExisting;
        std::string strIdemReason;
        if (!readIdempotencyFingerprint(meta, request.m_idempotency, bIdemPresent,
                                        jsExisting, strIdemReason)) {
            return reject(BlobStatus::kStorageFailure, strIdemReason);
        }
        if (bIdemPresent) {
            if (jsExisting.value("fingerprint", std::string()) !=
                request.m_idempotency.m_strFingerprint) {
                return reject(BlobStatus::kIdempotencyConflict,
                              "idempotency_fingerprint_conflict");
            }
            bIdemReplay = true;
            if (!jsExisting.contains("response") || !jsExisting["response"].is_string()) {
                return reject(BlobStatus::kIdempotencyConflict,
                              "idempotency_response_missing");
            }
            try {
                jsIdemResponse =
                    parseJsonStrict(jsExisting["response"].get<std::string>(),
                                    "idempotency response");
            } catch (const std::exception &) {
                return reject(BlobStatus::kIdempotencyConflict,
                              "idempotency_response_corrupt");
            }
            if (!jsIdemResponse.is_object() ||
                jsIdemResponse.value("query_id", std::string()) !=
                    initialIdentity.m_strQueryId ||
                jsIdemResponse.value("report_sha256", std::string()) !=
                    initialIdentity.m_strReportSha256) {
                return reject(BlobStatus::kIdempotencyConflict,
                              "idempotency_response_identity");
            }
        }
    }

    // 新 scoped key 命中既有 stage/report 时，必须在同一 apply 批次把该 key 绑定到既有
    // 权威身份；否则本次只返回无写成功，后续重试会因无回执重新计算并开新报告。
    std::vector<MetaState::RawWrite> vBindingWrites;
    const auto appendBindingReceipt = [&](const Json &jsResponse) {
        if (!request.m_idempotency.present() || bIdemPresent) {
            return;
        }
        const Json jsCommand = {
            {"idempotency_tenant", request.m_idempotency.m_strTenant},
            {"idempotency_key", request.m_idempotency.m_strKey},
            {"idempotency_fingerprint", request.m_idempotency.m_strFingerprint},
            {"idempotency_status", request.m_idempotency.m_u64Status},
            {"idempotency_created_at_ms", request.m_idempotency.m_i64CreatedAtMs}};
        appendIdempotencyWrite(vBindingWrites, jsCommand, dumpJson(jsResponse));
    };

    // 1) 墓碑/可见报告先于新建：不得因“还没看到 v2 可见记录”而换 blob 重开。
    Json jsReport;
    bool bReportPresent = false;
    std::string strReportReason;
    bool bReportReadFailed = false;
    if (!readReportRecord(meta, initialIdentity.m_strProjectId,
                          initialIdentity.m_strQueryId, jsReport, bReportPresent,
                          strReportReason, &bReportReadFailed)) {
        return reject(bReportReadFailed ? BlobStatus::kStorageFailure
                                        : BlobStatus::kStageCorrupt,
                      strReportReason);
    }
    if (bReportPresent) {
        if (jsReport["purged"].get<bool>()) {
            return reject(BlobStatus::kAlreadyPurged, "report_purged");
        }
        const std::string strExistingSha =
            jsReport.value("report_sha256", std::string());
        if (strExistingSha != initialIdentity.m_strReportSha256) {
            return reject(BlobStatus::kStageConflict, "report_content_conflict");
        }
        // 报告已可见时，无论本次 key 是否已有 stage 回执，都返回报告 alias（不含
        // chunk_id），避免 route 用过期 stage 回执继续写副本/发布。
        Json jsAlias = {{"query_id", initialIdentity.m_strQueryId},
                        {"report_sha256", initialIdentity.m_strReportSha256},
                        {"revision", jsReport.value("revision", uint64_t{1})},
                        {"already_received", true}};
        if (jsReport.contains("report_blob_id") &&
            jsReport["report_blob_id"].is_string()) {
            jsAlias["blob_id"] = jsReport["report_blob_id"].get<std::string>();
        }
        if (bIdemReplay && jsIdemResponse.is_object() &&
            jsIdemResponse.contains("already_received") &&
            jsIdemResponse["already_received"].is_boolean() &&
            jsIdemResponse["already_received"].get<bool>()) {
            jsAlias = jsIdemResponse;
        }
        outcome.m_eStatus = BlobStatus::kAlreadyReceived;
        outcome.m_strReason = "report_already_received";
        outcome.m_jsResponse = jsAlias;
        if (!bIdemReplay) {
            // 新 key 绑定到已可见报告：只写幂等回执（不动报告/配额/stage）。
            appendBindingReceipt(jsAlias);
            outcome.m_vWrites = std::move(vBindingWrites);
        }
        return outcome;
    }

    // 2) 精确点索引：同一 project/query 的已提交 stage 不靠全局扫描发现。
    std::string strEffectiveBlob = initialIdentity.m_strBlobId;
    StageFenceRecord indexRecord;
    bool bIndexPresent = false;
    std::string strIndexReason;
    bool bIndexReadFailed = false;
    if (!readStageIndex(meta, initialIdentity.m_strProjectId,
                        initialIdentity.m_strQueryId, indexRecord, bIndexPresent,
                        strIndexReason, &bIndexReadFailed)) {
        return reject(bIndexReadFailed ? BlobStatus::kStorageFailure
                                       : BlobStatus::kStageIndexCorrupt,
                      strIndexReason);
    }
    ownership::StageIdentity identity = initialIdentity;
    ownership::StageRecord existingStage;
    bool bExistingStage = false;
    if (bIndexPresent) {
        if (indexRecord.m_strReportSha256 != initialIdentity.m_strReportSha256 ||
            indexRecord.m_u64SizeBytes != initialIdentity.m_u64SizeBytes) {
            // 同一 query 已有不同摘要的 stage：安全保留旧 stage，不覆盖。
            return reject(BlobStatus::kStageConflict, "stage_index_identity_conflict");
        }
        if (initialIdentity.m_u64Generation != 0 &&
            initialIdentity.m_u64Generation != indexRecord.m_u64StageGeneration) {
            return reject(BlobStatus::kStageConflict, "stage_index_generation_conflict");
        }
        if (indexRecord.m_vFrozenTargets != request.m_block.m_vTargetReplicas) {
            return reject(BlobStatus::kStageConflict, "stage_index_targets_conflict");
        }
        if (indexRecord.m_strObservedAt != request.m_strObservedAt ||
            indexRecord.m_u64AsOfRegistrationSeq != request.m_u64AsOfRegistrationSeq) {
            return reject(BlobStatus::kStageConflict, "stage_frozen_input_conflict");
        }
        if (!fenceMatchesRecord(indexRecord, request.m_fence, request.m_u64PgId)) {
            // stage 开始后 placement 发生过变化：保留旧 stage，不换目标集重开。
            return reject(BlobStatus::kPlacementFenceConflict, "stage_fence_conflict");
        }
        strEffectiveBlob = indexRecord.m_strBlobId;
        identity.m_strBlobId = strEffectiveBlob;
        identity.m_u64Generation = indexRecord.m_u64StageGeneration;
        std::optional<std::string> optIndexedStage;
        try {
            optIndexedStage = meta.getGeneric(MetaState::cfMeta(),
                                              ownership::stageKey(strEffectiveBlob));
        } catch (const std::exception &) {
            return reject(BlobStatus::kStorageFailure, "stage_read_failed");
        }
        if (!optIndexedStage.has_value()) {
            return reject(BlobStatus::kStageMissing,
                          "stage_index_points_to_missing_stage");
        }
        std::string strStageReason;
        const std::optional<ownership::StageRecord> optStage =
            ownership::decodeStageRecord(*optIndexedStage, &strStageReason);
        if (!optStage.has_value()) {
            return reject(BlobStatus::kStageCorrupt,
                          strStageReason.empty() ? "stage_record_corrupt" : strStageReason);
        }
        if (!ownership::sameStageIdentity(optStage->m_identity, identity) ||
            optStage->m_block.m_strChunkId != request.m_block.m_strChunkId ||
            optStage->m_block.m_u64Length != request.m_block.m_u64Length) {
            return reject(BlobStatus::kStageConflict, "stage_index_stage_conflict");
        }
        existingStage = *optStage;
        bExistingStage = true;
        outcome.m_eStatus = BlobStatus::kReplayExisting;
        outcome.m_strReason = bIdemReplay ? "idempotency_replay" : "stage_replay";
        outcome.m_stage = existingStage;
        outcome.m_fence = indexRecord;
        outcome.m_jsResponse = bIdemReplay ? jsIdemResponse
                                          : makeStageResponse(existingStage, indexRecord);
        if (!bIdemReplay) {
            // 新 key 绑定到既有精确 stage：回执必须包含冻结 observed_at/as_of、blob 与
            // stage generation，后续重试才能原样恢复而不是重新计算。
            appendBindingReceipt(outcome.m_jsResponse);
            outcome.m_vWrites = std::move(vBindingWrites);
        }
        return outcome;
    }

    // 3) 无索引但命中幂等回执：回放回执；若回执带 blob 则尽力恢复 stage 视图。
    if (bIdemReplay) {
        const std::string strResponseBlob =
            jsIdemResponse.value("blob_id", std::string());
        if (ownership::detail::isHex32(strResponseBlob)) {
            strEffectiveBlob = strResponseBlob;
            identity.m_strBlobId = strEffectiveBlob;
            try {
                const std::optional<std::string> optStage =
                    meta.getGeneric(MetaState::cfMeta(),
                                    ownership::stageKey(strEffectiveBlob));
                if (optStage.has_value()) {
                    std::string strStageReason;
                    const std::optional<ownership::StageRecord> optRecord =
                        ownership::decodeStageRecord(*optStage, &strStageReason);
                    if (optRecord.has_value() &&
                        optRecord->m_identity.m_strProjectId ==
                            initialIdentity.m_strProjectId &&
                        optRecord->m_identity.m_strQueryId ==
                            initialIdentity.m_strQueryId &&
                        optRecord->m_identity.m_strReportSha256 ==
                            initialIdentity.m_strReportSha256) {
                        identity.m_u64Generation =
                            optRecord->m_identity.m_u64Generation;
                        existingStage = *optRecord;
                        bExistingStage = true;
                    }
                }
            } catch (const std::exception &) {
                return reject(BlobStatus::kStorageFailure, "stage_read_failed");
            }
        }
        outcome.m_eStatus = BlobStatus::kReplayExisting;
        outcome.m_strReason = "idempotency_replay";
        outcome.m_jsResponse = jsIdemResponse;
        if (bExistingStage) {
            outcome.m_stage = existingStage;
        }
        return outcome;
    }

    // 4) 无索引但已有同 blob stage：这是未登记索引的旧 stage，安全保留，不新建。
    try {
        const std::optional<std::string> optStage =
            meta.getGeneric(MetaState::cfMeta(), ownership::stageKey(strEffectiveBlob));
        if (optStage.has_value()) {
            return reject(BlobStatus::kStageIndexMissing, "stage_index_missing");
        }
    } catch (const std::exception &) {
        return reject(BlobStatus::kStorageFailure, "stage_read_failed");
    }

    // 5) 新 stage：gate/配额/单调 generation 后，同批写 stage、hold、索引、fence、
    // 幂等回执与自增计数。
    bool bGateOk = true;
    const bool bGateEnabled = readReportBlobGate(meta, &bGateOk);
    if (!bGateOk) {
        return reject(BlobStatus::kStorageFailure, "report_blob_gate_read_failed");
    }
    if (!bGateEnabled) {
        return reject(BlobStatus::kGateDisabled, "report_blob_gate_disabled");
    }

    uint64_t u64StageGeneration = identity.m_u64Generation;
    uint64_t u64CurrentGeneration = 0;
    std::string strGenerationReason;
    bool bGenerationReadFailed = false;
    if (!readStageGeneration(meta, identity.m_strProjectId, u64CurrentGeneration,
                             strGenerationReason, &bGenerationReadFailed)) {
        return reject(bGenerationReadFailed ? BlobStatus::kStorageFailure
                                            : BlobStatus::kInternalError,
                      strGenerationReason);
    }
    if (u64StageGeneration == 0) {
        if (u64CurrentGeneration == std::numeric_limits<uint64_t>::max()) {
            return reject(BlobStatus::kStageConflict, "stage_generation_exhausted");
        }
        u64StageGeneration = u64CurrentGeneration + 1;
    } else if (u64StageGeneration <= u64CurrentGeneration) {
        return reject(BlobStatus::kStageConflict, "stage_generation_not_monotonic");
    }
    identity.m_u64Generation = u64StageGeneration;
    identity.m_strBlobId = strEffectiveBlob;

    uint64_t u64ProjectReports = request.m_u64ProjectReports;
    if (request.m_bReadProjectReports) {
        std::string strQuotaReason;
        bool bQuotaReadFailed = false;
        if (!readQuotaReports(meta, identity.m_strProjectId, u64ProjectReports,
                              strQuotaReason, &bQuotaReadFailed)) {
            return reject(bQuotaReadFailed ? BlobStatus::kStorageFailure
                                           : BlobStatus::kQuotaCorrupt,
                          strQuotaReason);
        }
    }

    stage_ns::StageBuildRequest stageRequest;
    stageRequest.m_identity = identity;
    stageRequest.m_block = request.m_block;
    stageRequest.m_block.m_u64Reservation = 0;
    stageRequest.m_u64ApplyIndex = request.m_u64ApplyIndex;
    stageRequest.m_u64ProjectReports = u64ProjectReports;
    stageRequest.m_bGateEnabled = true;
    const stage_ns::StageBuildResult stageResult = stage_ns::buildStageWrites(meta, stageRequest);
    if (stageResult.m_eStatus != stage_ns::StageBuildStatus::kReady) {
        return reject(mapStageStatus(stageResult.m_eStatus),
                      stageResult.m_strReason.empty() ? "stage_build_failed"
                                                      : stageResult.m_strReason);
    }

    StageFenceRecord fenceRecord;
    fenceRecord.m_strProjectId = stageResult.m_stage.m_identity.m_strProjectId;
    fenceRecord.m_strQueryId = stageResult.m_stage.m_identity.m_strQueryId;
    fenceRecord.m_strBlobId = stageResult.m_stage.m_identity.m_strBlobId;
    fenceRecord.m_strReportSha256 = stageResult.m_stage.m_identity.m_strReportSha256;
    fenceRecord.m_u64SizeBytes = stageResult.m_stage.m_identity.m_u64SizeBytes;
    fenceRecord.m_u64StageGeneration = stageResult.m_stage.m_identity.m_u64Generation;
    fenceRecord.m_strObservedAt = request.m_strObservedAt;
    fenceRecord.m_u64AsOfRegistrationSeq = request.m_u64AsOfRegistrationSeq;
    fenceRecord.m_u64PlacementEpoch = request.m_fence.m_u64Epoch;
    fenceRecord.m_u64PgId = request.m_u64PgId;
    fenceRecord.m_strPlacementState = request.m_fence.m_strState;
    fenceRecord.m_vFrozenTargets = request.m_fence.m_vFrozenTargets;
    const std::string strFenceRaw = encodeStageFenceRecord(fenceRecord);
    if (strFenceRaw.empty()) {
        return reject(BlobStatus::kInvalidRequest, "stage_fence_invalid");
    }
    const Json jsStageResponse = makeStageResponse(stageResult.m_stage, fenceRecord);

    std::vector<MetaState::RawWrite> vWrites = stageResult.m_vWrites;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), stageGenerationKey(identity.m_strProjectId),
        encodeStageGeneration(u64StageGeneration)));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), stageFenceKey(identity.m_strBlobId), strFenceRaw));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), stageIndexKey(identity.m_strProjectId,
                                           identity.m_strQueryId),
        strFenceRaw));
    if (request.m_idempotency.present()) {
        const Json jsCommand = {
            {"idempotency_tenant", request.m_idempotency.m_strTenant},
            {"idempotency_key", request.m_idempotency.m_strKey},
            {"idempotency_fingerprint", request.m_idempotency.m_strFingerprint},
            {"idempotency_status", request.m_idempotency.m_u64Status},
            {"idempotency_created_at_ms", request.m_idempotency.m_i64CreatedAtMs}};
        appendIdempotencyWrite(vWrites, jsCommand, dumpJson(jsStageResponse));
    }
    outcome.m_eStatus = BlobStatus::kOk;
    outcome.m_strReason = "stage_ready";
    outcome.m_stage = stageResult.m_stage;
    outcome.m_fence = fenceRecord;
    outcome.m_jsResponse = jsStageResponse;
    outcome.m_vWrites = std::move(vWrites);
    return outcome;
}

StageOutcome stage(MetaState &meta, const StageRequest &request) {
    StageOutcome outcome = planStage(meta, request);
    if (outcome.m_eStatus != BlobStatus::kOk &&
        outcome.m_eStatus != BlobStatus::kReplayExisting &&
        outcome.m_eStatus != BlobStatus::kAlreadyReceived) {
        return outcome;
    }
    if (!outcome.m_vWrites.empty() && !meta.applyBatch(outcome.m_vWrites)) {
        outcome.m_eStatus = BlobStatus::kStorageFailure;
        outcome.m_strReason = "stage_apply_failed";
        outcome.m_vWrites.clear();
    }
    return outcome;
}

StageRetryLookupOutcome lookupStageRetry(MetaState &meta, const std::string &strProjectId,
                                         const lineage_report_publish::PublishIdempotency &idem) {
    StageRetryLookupOutcome outcome;
    const auto reject = [&outcome](StageRetryLookupStatus eStatus, std::string strReason) {
        outcome.m_eStatus = eStatus;
        outcome.m_strReason = std::move(strReason);
        outcome.m_binding = StageRetryBinding();
        return outcome;
    };
    if (!ownership::detail::isHex32(strProjectId) || !validIdempotencyShape(idem) ||
        !idem.present()) {
        return reject(StageRetryLookupStatus::kNotFound, "idempotency_absent_or_invalid");
    }
    std::optional<std::string> optIdem;
    try {
        optIdem = meta.getGeneric(MetaState::cfIdempotency(),
                                  keyIdempotency(idem.m_strTenant, idem.m_strKey));
    } catch (const std::exception &) {
        return reject(StageRetryLookupStatus::kStorageFailure, "idempotency_read_failed");
    }
    if (!optIdem.has_value()) {
        return reject(StageRetryLookupStatus::kNotFound, "idempotency_absent");
    }
    Json jsIdem;
    try {
        jsIdem = parseJsonStrict(*optIdem, "stage idempotency record");
    } catch (const std::exception &) {
        return reject(StageRetryLookupStatus::kConflict, "idempotency_record_corrupt");
    }
    if (!jsIdem.is_object() ||
        jsIdem.value("fingerprint", std::string()) != idem.m_strFingerprint) {
        return reject(StageRetryLookupStatus::kConflict, "idempotency_fingerprint_conflict");
    }
    if (!jsIdem.contains("response") || !jsIdem["response"].is_string()) {
        return reject(StageRetryLookupStatus::kConflict, "idempotency_response_missing");
    }
    Json jsResponse;
    try {
        jsResponse = parseJsonStrict(jsIdem["response"].get<std::string>(),
                                     "stage idempotency response");
    } catch (const std::exception &) {
        return reject(StageRetryLookupStatus::kConflict, "idempotency_response_corrupt");
    }
    // 新 key 绑定到已发布报告的 alias 回执：不再要求 stage/fence（发布已删除它们），
    // 直接按报告记录返回 already_received；不得据此复活或重建 stage。
    bool bAliasReceipt = false;
    try {
        bAliasReceipt = jsResponse.is_object() &&
                        jsResponse.value("already_received", false);
    } catch (const std::exception &) {
        return reject(StageRetryLookupStatus::kConflict,
                      "idempotency_response_corrupt");
    }
    if (bAliasReceipt) {
        std::string strAliasQuery;
        std::string strAliasSha;
        try {
            strAliasQuery = requireString(jsResponse, "query_id", 32, "stage alias");
            strAliasSha = requireString(jsResponse, "report_sha256", 64, "stage alias");
        } catch (const std::exception &) {
            return reject(StageRetryLookupStatus::kConflict, "stage_alias_shape");
        }
        if (!ownership::detail::isHex32(strAliasQuery) || !isHexSha256(strAliasSha)) {
            return reject(StageRetryLookupStatus::kConflict, "stage_alias_shape");
        }
        Json jsAliasReport;
        bool bAliasPresent = false;
        std::string strAliasReason;
        if (!readReportRecord(meta, strProjectId, strAliasQuery, jsAliasReport,
                              bAliasPresent, strAliasReason)) {
            return reject(StageRetryLookupStatus::kStorageFailure, strAliasReason);
        }
        if (!bAliasPresent) {
            return reject(StageRetryLookupStatus::kConflict, "stage_alias_report_missing");
        }
        if (jsAliasReport["purged"].get<bool>()) {
            // 报告在绑定后被清理：返回 tombstone，不复活。
            outcome.m_eStatus = StageRetryLookupStatus::kAlreadyPurged;
            outcome.m_strReason = "report_purged";
            return outcome;
        }
        if (jsAliasReport.value("report_sha256", std::string()) != strAliasSha) {
            return reject(StageRetryLookupStatus::kConflict,
                          "stage_alias_report_conflict");
        }
        outcome.m_binding.m_strProjectId = strProjectId;
        outcome.m_binding.m_strQueryId = strAliasQuery;
        outcome.m_binding.m_strReportSha256 = strAliasSha;
        outcome.m_eStatus = StageRetryLookupStatus::kAlreadyReceived;
        outcome.m_strReason = "report_already_received";
        return outcome;
    }
    try {
        StageRetryBinding binding;
        binding.m_strProjectId = strProjectId;
        binding.m_strQueryId = requireString(jsResponse, "query_id", 32,
                                             "stage binding");
        binding.m_strReportSha256 = requireString(jsResponse, "report_sha256", 64,
                                                  "stage binding");
        binding.m_strBlobId = requireString(jsResponse, "blob_id", 32, "stage binding");
        binding.m_u64SizeBytes = requireUint64(jsResponse, "size_bytes", "stage binding");
        binding.m_u64StageGeneration =
            requireUint64(jsResponse, "stage_generation", "stage binding");
        binding.m_strObservedAt =
            requireString(jsResponse, "observed_at", kMaxObservedAtBytes, "stage binding");
        binding.m_u64AsOfRegistrationSeq =
            requireUint64(jsResponse, "as_of_registration_seq", "stage binding");
        binding.m_u64PlacementEpoch =
            requireUint64(jsResponse, "placement_epoch", "stage binding");
        binding.m_strPlacementState =
            requireString(jsResponse, "placement_state", kMaxFenceStateBytes,
                          "stage binding");
        binding.m_u64PgId = requireUint64(jsResponse, "pg_id", "stage binding");
        binding.m_vFrozenTargets = ownership::detail::requireStringArray(
            jsResponse, "frozen_targets", kMaxTargetReplicas,
            ownership::kMaxReplicaIdBytes);
        if (!ownership::detail::isHex32(binding.m_strQueryId) ||
            !isHexSha256(binding.m_strReportSha256) ||
            !ownership::detail::isHex32(binding.m_strBlobId) ||
            binding.m_u64SizeBytes == 0 ||
            binding.m_u64SizeBytes > ownership::kReportMaxBytes ||
            binding.m_u64StageGeneration == 0 ||
            binding.m_strPlacementState.empty() ||
            binding.m_strPlacementState.size() > kMaxFenceStateBytes ||
            binding.m_vFrozenTargets.empty()) {
            return reject(StageRetryLookupStatus::kConflict, "stage_binding_shape");
        }
        outcome.m_binding = binding;
    } catch (const std::exception &) {
        return reject(StageRetryLookupStatus::kConflict, "stage_binding_shape");
    }

    Json jsReport;
    bool bReportPresent = false;
    std::string strReportReason;
    if (!readReportRecord(meta, strProjectId, outcome.m_binding.m_strQueryId, jsReport,
                          bReportPresent, strReportReason)) {
        return reject(StageRetryLookupStatus::kStorageFailure, strReportReason);
    }
    if (bReportPresent) {
        if (jsReport["purged"].get<bool>()) {
            outcome.m_eStatus = StageRetryLookupStatus::kAlreadyPurged;
            outcome.m_strReason = "report_purged";
            return outcome;
        }
        if (jsReport.value("report_sha256", std::string()) !=
            outcome.m_binding.m_strReportSha256) {
            return reject(StageRetryLookupStatus::kConflict, "report_content_conflict");
        }
        outcome.m_eStatus = StageRetryLookupStatus::kAlreadyReceived;
        outcome.m_strReason = "report_already_received";
        return outcome;
    }

    std::optional<std::string> optStage;
    try {
        optStage = meta.getGeneric(MetaState::cfMeta(),
                                   ownership::stageKey(outcome.m_binding.m_strBlobId));
    } catch (const std::exception &) {
        return reject(StageRetryLookupStatus::kStorageFailure, "stage_read_failed");
    }
    if (!optStage.has_value()) {
        return reject(StageRetryLookupStatus::kStageMissing, "bound_stage_missing");
    }
    std::string strStageReason;
    const std::optional<ownership::StageRecord> optStageRecord =
        ownership::decodeStageRecord(*optStage, &strStageReason);
    if (!optStageRecord.has_value()) {
        return reject(StageRetryLookupStatus::kConflict, "bound_stage_corrupt");
    }
    const ownership::StageRecord &stage = *optStageRecord;
    if (stage.m_identity.m_strProjectId != strProjectId ||
        stage.m_identity.m_strQueryId != outcome.m_binding.m_strQueryId ||
        stage.m_identity.m_strBlobId != outcome.m_binding.m_strBlobId ||
        stage.m_identity.m_strReportSha256 != outcome.m_binding.m_strReportSha256 ||
        stage.m_identity.m_u64SizeBytes != outcome.m_binding.m_u64SizeBytes ||
        stage.m_identity.m_u64Generation != outcome.m_binding.m_u64StageGeneration) {
        return reject(StageRetryLookupStatus::kConflict, "bound_stage_identity_conflict");
    }

    StageFenceRecord fence;
    bool bFencePresent = false;
    std::string strFenceReason;
    bool bFenceReadFailed = false;
    if (!readFenceRecord(meta, outcome.m_binding.m_strBlobId, fence, bFencePresent,
                         strFenceReason, &bFenceReadFailed)) {
        return reject(bFenceReadFailed ? StageRetryLookupStatus::kStorageFailure
                                       : StageRetryLookupStatus::kConflict,
                      strFenceReason);
    }
    if (!bFencePresent) {
        return reject(StageRetryLookupStatus::kStageMissing, "bound_stage_fence_missing");
    }
    if (fence.m_strProjectId != strProjectId ||
        fence.m_strQueryId != outcome.m_binding.m_strQueryId ||
        fence.m_strBlobId != outcome.m_binding.m_strBlobId ||
        fence.m_strReportSha256 != outcome.m_binding.m_strReportSha256 ||
        fence.m_u64SizeBytes != outcome.m_binding.m_u64SizeBytes ||
        fence.m_u64StageGeneration != outcome.m_binding.m_u64StageGeneration ||
        fence.m_strObservedAt != outcome.m_binding.m_strObservedAt ||
        fence.m_u64AsOfRegistrationSeq != outcome.m_binding.m_u64AsOfRegistrationSeq ||
        fence.m_u64PlacementEpoch != outcome.m_binding.m_u64PlacementEpoch ||
        fence.m_strPlacementState != outcome.m_binding.m_strPlacementState ||
        fence.m_u64PgId != outcome.m_binding.m_u64PgId ||
        fence.m_vFrozenTargets != outcome.m_binding.m_vFrozenTargets) {
        return reject(StageRetryLookupStatus::kConflict, "bound_stage_fence_conflict");
    }
    outcome.m_eStatus = StageRetryLookupStatus::kReady;
    outcome.m_strReason = "bound_stage_ready";
    return outcome;
}

bool verifyFrozenReportMatch(const StageRetryBinding &binding, std::string_view vBytes,
                             std::string *pstrReason) {
    if (pstrReason != nullptr) {
        pstrReason->clear();
    }
    if (vBytes.size() != binding.m_u64SizeBytes) {
        if (pstrReason != nullptr) {
            *pstrReason = "report_length_mismatch";
        }
        return false;
    }
    if (sha256Hex(vBytes) != binding.m_strReportSha256) {
        if (pstrReason != nullptr) {
            *pstrReason = "report_digest_mismatch";
        }
        return false;
    }
    return true;
}

ExactChunkWriteOutcome writeAndCommitLocalChunkForTest(MetaState &meta, ChunkStore &store,
                                                      const ExactChunkWriteRequest &request) {
    // TEST/DEV ONLY: 本地单副本写入 + 本地 applyBatch。生产必须走 fixed-CV47 replicated
    // apply；这里只记录本节点已确认 durable 的副本子集，绝不伪造完整冻结目标集。
    ExactChunkWriteOutcome outcome;
    const auto reject = [&outcome](BlobStatus eStatus, std::string strReason) {
        outcome.m_eStatus = eStatus;
        outcome.m_strReason = std::move(strReason);
        outcome.m_vWrites.clear();
        outcome.m_bFreshCreationProven = false;
        return outcome;
    };
    if (!authorized(request.m_auth, request.m_strProjectId)) {
        return reject(BlobStatus::kUnauthorized, "unauthorized");
    }
    if (!request.m_bTestOnlyLocalUnreplicatedCommit) {
        return reject(BlobStatus::kInvalidRequest, "test_only_local_commit_required");
    }
    if (request.m_strProjectId.empty() || !ownership::detail::isHex32(request.m_strProjectId) ||
        !ownership::detail::isHex32(request.m_strBlobId) ||
        !isHexSha256(request.m_strChunkId) || request.m_pData == nullptr ||
        request.m_u64Length == 0 || request.m_u64Reservation == 0 ||
        request.m_i64NowMs < 0 || request.m_strLocalNodeId.empty() ||
        request.m_strRequestId.empty()) {
        return reject(BlobStatus::kInvalidRequest, "chunk_write_invalid");
    }
    std::string strFenceReason;
    if (!validFenceShape(request.m_fence, strFenceReason)) {
        return reject(BlobStatus::kInvalidRequest, strFenceReason);
    }
    if (isPausedPlacementState(request.m_fence.m_strState)) {
        return reject(BlobStatus::kPlacementPaused, "placement_write_paused");
    }
    if (std::find(request.m_fence.m_vFrozenTargets.begin(),
                  request.m_fence.m_vFrozenTargets.end(),
                  request.m_strLocalNodeId) == request.m_fence.m_vFrozenTargets.end()) {
        return reject(BlobStatus::kInvalidRequest, "local_node_not_frozen_target");
    }

    std::optional<std::string> optStage;
    try {
        optStage = meta.getGeneric(MetaState::cfMeta(),
                                   ownership::stageKey(request.m_strBlobId));
    } catch (const std::exception &) {
        return reject(BlobStatus::kStorageFailure, "stage_read_failed");
    }
    if (!optStage.has_value()) {
        return reject(BlobStatus::kStageMissing, "stage_missing");
    }
    std::string strStageReason;
    const std::optional<ownership::StageRecord> optStageRecord =
        ownership::decodeStageRecord(*optStage, &strStageReason);
    if (!optStageRecord.has_value()) {
        return reject(BlobStatus::kStageCorrupt,
                      strStageReason.empty() ? "stage_record_corrupt" : strStageReason);
    }
    const ownership::StageRecord &stageRecord = *optStageRecord;
    if (stageRecord.m_identity.m_strProjectId != request.m_strProjectId ||
        stageRecord.m_identity.m_strBlobId != request.m_strBlobId ||
        stageRecord.m_block.m_strChunkId != request.m_strChunkId ||
        stageRecord.m_block.m_u64Length != request.m_u64Length ||
        stageRecord.m_block.m_u64Reservation != request.m_u64Reservation) {
        return reject(BlobStatus::kStageConflict, "stage_chunk_identity_conflict");
    }
    if (stageRecord.m_block.m_vTargetReplicas != request.m_fence.m_vFrozenTargets) {
        return reject(BlobStatus::kPlacementFenceConflict, "frozen_targets_changed");
    }

    StageFenceRecord fenceRecord;
    bool bFencePresent = false;
    std::string strFenceReadReason;
    bool bFenceReadFailed = false;
    if (!readFenceRecord(meta, request.m_strBlobId, fenceRecord, bFencePresent,
                         strFenceReadReason, &bFenceReadFailed)) {
        return reject(bFenceReadFailed ? BlobStatus::kStorageFailure
                                       : BlobStatus::kStageFenceCorrupt,
                      strFenceReadReason);
    }
    if (!bFencePresent) {
        return reject(BlobStatus::kStageFenceMissing, "stage_fence_missing");
    }
    if (!fenceMatchesRecord(fenceRecord, request.m_fence, fenceRecord.m_u64PgId) ||
        fenceRecord.m_strProjectId != stageRecord.m_identity.m_strProjectId ||
        fenceRecord.m_strQueryId != stageRecord.m_identity.m_strQueryId ||
        fenceRecord.m_strBlobId != stageRecord.m_identity.m_strBlobId ||
        fenceRecord.m_strReportSha256 != stageRecord.m_identity.m_strReportSha256 ||
        fenceRecord.m_u64SizeBytes != stageRecord.m_identity.m_u64SizeBytes ||
        fenceRecord.m_u64StageGeneration != stageRecord.m_identity.m_u64Generation) {
        return reject(BlobStatus::kPlacementFenceConflict, "stage_fence_conflict");
    }
    if (fenceRecord.m_vFrozenTargets != stageRecord.m_block.m_vTargetReplicas) {
        return reject(BlobStatus::kPlacementFenceConflict, "frozen_targets_changed");
    }
    if (fenceRecord.m_u64PgId > std::numeric_limits<uint32_t>::max()) {
        return reject(BlobStatus::kInvalidRequest, "pg_id_invalid");
    }

    // hold 与 chunkgen 必须仍是 STAGE 的精确 reservation。
    std::optional<std::string> optHold;
    try {
        optHold = meta.getGeneric(MetaState::cfMeta(),
                                  keyObjectChunk(request.m_strBlobId, 0));
    } catch (const std::exception &) {
        return reject(BlobStatus::kStorageFailure, "hold_read_failed");
    }
    if (!optHold.has_value()) {
        return reject(BlobStatus::kStageConflict, "hold_missing");
    }
    try {
        const Json jsHold = parseJsonStrict(*optHold, "report stage hold");
        const std::vector<std::string> vFields = {
            "index", "chunk_id", "length", "generation", "stage_epoch", "target_replicas"};
        checkFields(jsHold, vFields, vFields, "report stage hold");
        if (requireUint64(jsHold, "index", "report stage hold") != 0 ||
            requireString(jsHold, "chunk_id", 64, "report stage hold") !=
                request.m_strChunkId ||
            requireUint64(jsHold, "length", "report stage hold") != request.m_u64Length ||
            requireUint64(jsHold, "generation", "report stage hold") !=
                request.m_u64Reservation ||
            requireUint64(jsHold, "stage_epoch", "report stage hold") !=
                stageRecord.m_identity.m_u64Generation ||
            ownership::detail::requireStringArray(jsHold, "target_replicas",
                                                  kMaxTargetReplicas,
                                                  ownership::kMaxReplicaIdBytes) !=
                request.m_fence.m_vFrozenTargets) {
            return reject(BlobStatus::kStageConflict, "hold_not_stage_exact");
        }
    } catch (const std::exception &) {
        return reject(BlobStatus::kStageCorrupt, "hold_corrupt");
    }

    std::optional<std::string> optChunkGen;
    try {
        optChunkGen = meta.getGeneric(MetaState::cfChunks(),
                                      MetaState::keyChunkGeneration(request.m_strChunkId));
    } catch (const std::exception &) {
        return reject(BlobStatus::kStorageFailure, "chunk_generation_read_failed");
    }
    if (!optChunkGen.has_value()) {
        return reject(BlobStatus::kStageConflict, "chunk_generation_missing");
    }
    try {
        const Json jsGen = parseJsonStrict(*optChunkGen, "ChunkGeneration");
        checkFields(jsGen, {"generation", "last_index", "max_gc"},
                    {"generation", "last_index", "max_gc"}, "ChunkGeneration");
        const uint64_t u64Generation = requireUint64(jsGen, "generation", "ChunkGeneration");
        const uint64_t u64MaxGc = requireUint64(jsGen, "max_gc", "ChunkGeneration");
        if (u64Generation != request.m_u64Reservation ||
            u64MaxGc >= request.m_u64Reservation) {
            return reject(BlobStatus::kChunkRecordConflict,
                          "chunk_generation_not_stage_reservation");
        }
    } catch (const std::exception &) {
        return reject(BlobStatus::kStageCorrupt, "chunk_generation_corrupt");
    }

    // 已有 chunk 记录：只接受完全相同的精确记录重放。
    try {
        if (const std::optional<std::string> optExisting =
                meta.getGeneric(MetaState::cfChunks(), keyChunk(request.m_strChunkId));
            optExisting.has_value()) {
            const std::optional<ChunkRecord> optRecord =
                metastate_detail::decodeChunk(*optExisting);
            if (!optRecord.has_value()) {
                return reject(BlobStatus::kChunkRecordConflict, "chunk_record_corrupt");
            }
            const ChunkRecord &existing = *optRecord;
            if (existing.m_strChunkId != request.m_strChunkId ||
                existing.m_u64Length != request.m_u64Length ||
                existing.m_strSha256 != request.m_strChunkId ||
                existing.m_u64Generation != request.m_u64Reservation ||
                existing.m_vReplicaNodes != request.m_fence.m_vFrozenTargets ||
                existing.m_u64PlacementEpoch != request.m_fence.m_u64Epoch ||
                existing.m_eState != ChunkState::kCommitted) {
                return reject(BlobStatus::kChunkRecordConflict,
                              "chunk_record_not_exact_replay");
            }
            try {
                if (store.chunkLength(request.m_strChunkId) != request.m_u64Length) {
                    return reject(BlobStatus::kChunkWriteFailed,
                                  "replay_chunk_length_mismatch");
                }
                const std::optional<uint64_t> optReplayTag =
                    store.readChunkTag(request.m_strChunkId);
                if (!optReplayTag.has_value() ||
                    *optReplayTag != request.m_u64Reservation) {
                    return reject(BlobStatus::kChunkTagMismatch,
                                  "replay_chunk_tag_not_reservation");
                }
                if (!store.openVerifiedResult(request.m_strChunkId, request.m_u64Length)
                         .ok()) {
                    return reject(BlobStatus::kChunkWriteFailed,
                                  "replay_chunk_verify_failed");
                }
            } catch (const std::exception &) {
                return reject(BlobStatus::kChunkWriteFailed, "replay_chunk_store_exception");
            }
            outcome.m_eStatus = BlobStatus::kReplayExisting;
            outcome.m_strReason = "chunk_record_replay";
            outcome.m_bFreshCreationProven = false;
            return outcome;
        }
    } catch (const std::exception &) {
        return reject(BlobStatus::kStorageFailure, "chunk_record_read_failed");
    }

    try {
        // 与既有 writeChunkWithReservationRetry 一致：实际新增字节前先做空间检查并计入
        // 在途预算，容量不足保持普通 507 语义。
        ChunkStore::WriteReserve reserve = store.reserveForWrite(request.m_u64Length);
        const ChunkIoResult writeResult =
            store.writeChunk(request.m_strRequestId, request.m_strChunkId, request.m_pData,
                             request.m_u64Length, request.m_u64Reservation);
        if (!writeResult.m_bOk) {
            if (writeResult.m_strCode == sp::errcode::kInsufficientStorage) {
                return reject(BlobStatus::kInsufficientStorage, "insufficient_storage");
            }
            return reject(BlobStatus::kChunkWriteFailed,
                          writeResult.m_strError.empty() ? "chunk_write_failed"
                                                         : writeResult.m_strError);
        }
        if (store.chunkLength(request.m_strChunkId) != request.m_u64Length) {
            return reject(BlobStatus::kChunkWriteFailed, "chunk_length_mismatch");
        }
        const std::optional<uint64_t> optTag = store.readChunkTag(request.m_strChunkId);
        if (!optTag.has_value() || *optTag != request.m_u64Reservation) {
            return reject(BlobStatus::kChunkTagMismatch, "chunk_tag_not_reservation");
        }
        if (!store.openVerifiedResult(request.m_strChunkId, request.m_u64Length).ok()) {
            return reject(BlobStatus::kChunkWriteFailed, "chunk_verify_failed");
        }
    } catch (const std::exception &errorException) {
        if (ChunkStore::chunkIoErrorCode(errorException) ==
            sp::errcode::kInsufficientStorage) {
            return reject(BlobStatus::kInsufficientStorage, "insufficient_storage");
        }
        return reject(BlobStatus::kChunkWriteFailed, "chunk_store_exception");
    }

    ChunkRecord chunk;
    chunk.m_strChunkId = request.m_strChunkId;
    chunk.m_u64Length = request.m_u64Length;
    chunk.m_strSha256 = request.m_strChunkId;
    chunk.m_u32PgId = static_cast<uint32_t>(fenceRecord.m_u64PgId);
    chunk.m_nDesiredReplicas = kReplicaCount;
    chunk.m_vReplicaNodes = {request.m_strLocalNodeId};
    std::sort(chunk.m_vReplicaNodes.begin(), chunk.m_vReplicaNodes.end());
    chunk.m_u64Generation = request.m_u64Reservation;
    chunk.m_u64PlacementEpoch = request.m_fence.m_u64Epoch;
    chunk.m_i64CreatedAtMs = request.m_i64NowMs;
    chunk.m_eState = ChunkState::kCommitted;
    std::vector<MetaState::RawWrite> vWrites = {MetaState::rawPut(
        MetaState::cfChunks(), keyChunk(request.m_strChunkId),
        metastate_detail::encodeChunk(chunk))};
    if (!meta.applyBatch(vWrites)) {
        outcome.m_eStatus = BlobStatus::kStorageFailure;
        outcome.m_strReason = "chunk_record_apply_failed";
        outcome.m_vWrites = std::move(vWrites);
        return outcome;
    }
    outcome.m_eStatus = BlobStatus::kOk;
    outcome.m_strReason = "chunk_committed_exact_generation";
    outcome.m_bFreshCreationProven = false;
    outcome.m_vWrites = std::move(vWrites);
    return outcome;
}

ChunkCommitOutcome planChunkCommit(MetaState &meta, const ChunkCommitRequest &request) {
    ChunkCommitOutcome outcome;
    const auto reject = [&outcome](BlobStatus eStatus, std::string strReason) {
        outcome.m_eStatus = eStatus;
        outcome.m_strReason = std::move(strReason);
        outcome.m_bFreshCreationProven = false;
        outcome.m_vCommittedReplicas.clear();
        outcome.m_vWrites.clear();
        return outcome;
    };
    if (!authorized(request.m_auth, request.m_strProjectId)) {
        return reject(BlobStatus::kUnauthorized, "unauthorized");
    }
    if (!ownership::detail::isHex32(request.m_strProjectId) ||
        !ownership::detail::isHex32(request.m_strBlobId) ||
        !isHexSha256(request.m_strChunkId) || request.m_u64Length == 0 ||
        request.m_u64Reservation == 0 || request.m_i64CreatedAtMs < 0 ||
        request.m_u64PgId > std::numeric_limits<uint32_t>::max()) {
        return reject(BlobStatus::kInvalidRequest, "chunk_commit_invalid");
    }
    std::string strFenceReason;
    if (!validFenceShape(request.m_fence, strFenceReason)) {
        return reject(BlobStatus::kInvalidRequest, strFenceReason);
    }
    if (isPausedPlacementState(request.m_fence.m_strState)) {
        return reject(BlobStatus::kPlacementPaused, "placement_write_paused");
    }
    if (request.m_vDurableReplicas.empty()) {
        return reject(BlobStatus::kInvalidRequest, "durable_replicas_empty");
    }
    std::vector<std::string> vDurable = request.m_vDurableReplicas;
    std::sort(vDurable.begin(), vDurable.end());
    if (std::adjacent_find(vDurable.begin(), vDurable.end()) != vDurable.end()) {
        return reject(BlobStatus::kInvalidRequest, "durable_replicas_duplicate");
    }
    for (const std::string &strNode : vDurable) {
        if (std::find(request.m_fence.m_vFrozenTargets.begin(),
                      request.m_fence.m_vFrozenTargets.end(),
                      strNode) == request.m_fence.m_vFrozenTargets.end()) {
            return reject(BlobStatus::kInvalidRequest, "durable_replica_not_target");
        }
    }
    const std::size_t nQuorum = std::min<std::size_t>(
        static_cast<std::size_t>(kMinDurableReplicas),
        request.m_fence.m_vFrozenTargets.size());
    if (vDurable.size() < nQuorum) {
        return reject(BlobStatus::kChunkNotCommitted, "durable_quorum_not_reached");
    }
    // 逐目标证明必须与 durable 集合一一对应；缺席/冲突目标不得被登记，也不得伪造
    // fresh 位。Phase A 只校验并随命令传输，Phase B 在同一 apply 批里消费。
    if (request.m_vReplicaProofs.size() != vDurable.size()) {
        return reject(BlobStatus::kInvalidRequest, "replica_proof_count_mismatch");
    }
    for (const ReplicaProof &proof : request.m_vReplicaProofs) {
        if (std::find(vDurable.begin(), vDurable.end(), proof.m_strNodeId) == vDurable.end() ||
            proof.m_strChunkId != request.m_strChunkId ||
            proof.m_u64Generation != request.m_u64Reservation ||
            proof.m_u64Length != request.m_u64Length || !proof.m_bDurable ||
            !proof.m_bBytesVerified) {
            return reject(BlobStatus::kInvalidRequest, "replica_proof_identity_invalid");
        }
        if (proof.m_bFreshCreationProven) {
            if (!proof.m_bObservedUnderPhysicalLock ||
                !proof.m_bNoExistingFileOrTagBeforeCreate || !proof.m_bFreshCreate) {
                return reject(BlobStatus::kInvalidRequest, "fresh_proof_flags_incomplete");
            }
        } else if (proof.m_bObservedUnderPhysicalLock ||
                   proof.m_bNoExistingFileOrTagBeforeCreate || proof.m_bFreshCreate) {
            // 复用既有 durable 副本（kDurableExisting）绝不能携带 fresh 位。
            return reject(BlobStatus::kInvalidRequest, "existing_carries_fresh_flags");
        }
    }
    for (const std::string &strDurable : vDurable) {
        const auto iterProof = std::find_if(
            request.m_vReplicaProofs.begin(), request.m_vReplicaProofs.end(),
            [&strDurable](const ReplicaProof &proof) {
                return proof.m_strNodeId == strDurable;
            });
        if (iterProof == request.m_vReplicaProofs.end()) {
            return reject(BlobStatus::kInvalidRequest, "replica_proof_missing");
        }
    }

    std::optional<std::string> optStage;
    try {
        optStage = meta.getGeneric(MetaState::cfMeta(),
                                   ownership::stageKey(request.m_strBlobId));
    } catch (const std::exception &) {
        return reject(BlobStatus::kStorageFailure, "stage_read_failed");
    }
    if (!optStage.has_value()) {
        return reject(BlobStatus::kStageMissing, "stage_missing");
    }
    std::string strStageReason;
    const std::optional<ownership::StageRecord> optStageRecord =
        ownership::decodeStageRecord(*optStage, &strStageReason);
    if (!optStageRecord.has_value()) {
        return reject(BlobStatus::kStageCorrupt,
                      strStageReason.empty() ? "stage_record_corrupt" : strStageReason);
    }
    const ownership::StageRecord &stageRecord = *optStageRecord;
    if (stageRecord.m_identity.m_strProjectId != request.m_strProjectId ||
        stageRecord.m_identity.m_strBlobId != request.m_strBlobId ||
        stageRecord.m_block.m_strChunkId != request.m_strChunkId ||
        stageRecord.m_block.m_u64Length != request.m_u64Length ||
        stageRecord.m_block.m_u64Reservation != request.m_u64Reservation ||
        stageRecord.m_block.m_vTargetReplicas != request.m_fence.m_vFrozenTargets) {
        return reject(BlobStatus::kStageConflict, "stage_chunk_identity_conflict");
    }

    StageFenceRecord fenceRecord;
    bool bFencePresent = false;
    std::string strFenceReadReason;
    bool bFenceReadFailed = false;
    if (!readFenceRecord(meta, request.m_strBlobId, fenceRecord, bFencePresent,
                         strFenceReadReason, &bFenceReadFailed)) {
        return reject(bFenceReadFailed ? BlobStatus::kStorageFailure
                                       : BlobStatus::kStageFenceCorrupt,
                      strFenceReadReason);
    }
    if (!bFencePresent) {
        return reject(BlobStatus::kStageFenceMissing, "stage_fence_missing");
    }
    if (!fenceMatchesRecord(fenceRecord, request.m_fence, fenceRecord.m_u64PgId) ||
        fenceRecord.m_strProjectId != stageRecord.m_identity.m_strProjectId ||
        fenceRecord.m_strQueryId != stageRecord.m_identity.m_strQueryId ||
        fenceRecord.m_strBlobId != stageRecord.m_identity.m_strBlobId ||
        fenceRecord.m_strReportSha256 != stageRecord.m_identity.m_strReportSha256 ||
        fenceRecord.m_u64SizeBytes != stageRecord.m_identity.m_u64SizeBytes ||
        fenceRecord.m_u64StageGeneration != stageRecord.m_identity.m_u64Generation ||
        fenceRecord.m_u64PgId != request.m_u64PgId) {
        return reject(BlobStatus::kPlacementFenceConflict, "stage_fence_conflict");
    }

    std::optional<std::string> optHold;
    try {
        optHold = meta.getGeneric(MetaState::cfMeta(), keyObjectChunk(request.m_strBlobId, 0));
    } catch (const std::exception &) {
        return reject(BlobStatus::kStorageFailure, "hold_read_failed");
    }
    if (!optHold.has_value()) {
        return reject(BlobStatus::kStageConflict, "hold_missing");
    }
    try {
        const Json jsHold = parseJsonStrict(*optHold, "report stage hold");
        const std::vector<std::string> vFields = {
            "index", "chunk_id", "length", "generation", "stage_epoch", "target_replicas"};
        checkFields(jsHold, vFields, vFields, "report stage hold");
        if (requireUint64(jsHold, "index", "report stage hold") != 0 ||
            requireString(jsHold, "chunk_id", 64, "report stage hold") != request.m_strChunkId ||
            requireUint64(jsHold, "length", "report stage hold") != request.m_u64Length ||
            requireUint64(jsHold, "generation", "report stage hold") !=
                request.m_u64Reservation ||
            requireUint64(jsHold, "stage_epoch", "report stage hold") !=
                stageRecord.m_identity.m_u64Generation ||
            ownership::detail::requireStringArray(jsHold, "target_replicas",
                                                  kMaxTargetReplicas,
                                                  ownership::kMaxReplicaIdBytes) !=
                request.m_fence.m_vFrozenTargets) {
            return reject(BlobStatus::kStageConflict, "hold_not_stage_exact");
        }
    } catch (const std::exception &) {
        return reject(BlobStatus::kStageCorrupt, "hold_corrupt");
    }

    std::optional<std::string> optChunkGen;
    try {
        optChunkGen = meta.getGeneric(MetaState::cfChunks(),
                                      MetaState::keyChunkGeneration(request.m_strChunkId));
    } catch (const std::exception &) {
        return reject(BlobStatus::kStorageFailure, "chunk_generation_read_failed");
    }
    if (!optChunkGen.has_value()) {
        return reject(BlobStatus::kStageConflict, "chunk_generation_missing");
    }
    try {
        const Json jsGen = parseJsonStrict(*optChunkGen, "ChunkGeneration");
        checkFields(jsGen, {"generation", "last_index", "max_gc"},
                    {"generation", "last_index", "max_gc"}, "ChunkGeneration");
        const uint64_t u64Generation = requireUint64(jsGen, "generation", "ChunkGeneration");
        const uint64_t u64MaxGc = requireUint64(jsGen, "max_gc", "ChunkGeneration");
        if (u64Generation != request.m_u64Reservation ||
            u64MaxGc >= request.m_u64Reservation) {
            return reject(BlobStatus::kChunkRecordConflict,
                          "chunk_generation_not_stage_reservation");
        }
    } catch (const std::exception &) {
        return reject(BlobStatus::kStageCorrupt, "chunk_generation_corrupt");
    }

    const auto makeRecord = [&]() {
        ChunkRecord chunk;
        chunk.m_strChunkId = request.m_strChunkId;
        chunk.m_u64Length = request.m_u64Length;
        chunk.m_strSha256 = request.m_strChunkId;
        chunk.m_u32PgId = static_cast<uint32_t>(request.m_u64PgId);
        chunk.m_nDesiredReplicas = kReplicaCount;
        chunk.m_vReplicaNodes = vDurable;
        chunk.m_u64Generation = request.m_u64Reservation;
        chunk.m_u64PlacementEpoch = request.m_fence.m_u64Epoch;
        chunk.m_i64CreatedAtMs = request.m_i64CreatedAtMs;
        chunk.m_eState = ChunkState::kCommitted;
        return chunk;
    };
    try {
        if (const std::optional<std::string> optExisting =
                meta.getGeneric(MetaState::cfChunks(), keyChunk(request.m_strChunkId));
            optExisting.has_value()) {
            const std::optional<ChunkRecord> optRecord =
                metastate_detail::decodeChunk(*optExisting);
            if (!optRecord.has_value()) {
                return reject(BlobStatus::kChunkRecordConflict, "chunk_record_corrupt");
            }
            const ChunkRecord &existing = *optRecord;
            const ChunkRecord expected = makeRecord();
            // 既有记录可以比本次新探测到的 durable 集更小（上次仅 quorum 成功、之后更多
            // 目标恢复）：只要既有副本全在本次 durable 集内且仍满足 quorum，就回放既有
            // 权威集，不重写、不登记本次额外目标。反之（既有含本次未证明的副本）拒绝。
            bool bExistingSubset = true;
            for (const std::string &strExistingReplica : existing.m_vReplicaNodes) {
                if (std::find(vDurable.begin(), vDurable.end(), strExistingReplica) ==
                    vDurable.end()) {
                    bExistingSubset = false;
                    break;
                }
            }
            if (existing.m_strChunkId != expected.m_strChunkId ||
                existing.m_u64Length != expected.m_u64Length ||
                existing.m_strSha256 != expected.m_strSha256 ||
                existing.m_u32PgId != expected.m_u32PgId || !bExistingSubset ||
                existing.m_vReplicaNodes.size() < nQuorum ||
                existing.m_u64Generation != expected.m_u64Generation ||
                existing.m_u64PlacementEpoch != expected.m_u64PlacementEpoch ||
                existing.m_eState != ChunkState::kCommitted) {
                return reject(BlobStatus::kChunkRecordConflict,
                              "chunk_record_not_exact_replay");
            }
            outcome.m_eStatus = BlobStatus::kReplayExisting;
            outcome.m_strReason = "chunk_record_replay";
            outcome.m_bFreshCreationProven = false;
            outcome.m_vCommittedReplicas = existing.m_vReplicaNodes;
            return outcome;
        }
    } catch (const std::exception &) {
        return reject(BlobStatus::kStorageFailure, "chunk_record_read_failed");
    }

    const ChunkRecord chunk = makeRecord();
    outcome.m_vWrites.push_back(MetaState::rawPut(
        MetaState::cfChunks(), keyChunk(request.m_strChunkId),
        metastate_detail::encodeChunk(chunk)));

    // Phase B fresh-proof persistence: only when the durable set covers every frozen target
    // and every target carries true lock-scoped fresh evidence. Quorum-only/existing never
    // produce a collectible proof. Proof writes are in the same apply batch as the chunk record.
    if (vDurable.size() == request.m_fence.m_vFrozenTargets.size()) {
        bool bAllFresh = true;
        for (const ReplicaProof &proof : request.m_vReplicaProofs) {
            if (!proof.m_bFreshCreationProven) {
                bAllFresh = false;
                break;
            }
        }
        if (bAllFresh) {
            for (const ReplicaProof &proof : request.m_vReplicaProofs) {
                lineage_report_retire::FreshReplicaProof fresh;
                fresh.m_strProjectId = stageRecord.m_identity.m_strProjectId;
                fresh.m_strQueryId = stageRecord.m_identity.m_strQueryId;
                fresh.m_strBlobId = stageRecord.m_identity.m_strBlobId;
                fresh.m_strReplica = proof.m_strNodeId;
                fresh.m_strChunkId = proof.m_strChunkId;
                fresh.m_u64StageGeneration = stageRecord.m_identity.m_u64Generation;
                fresh.m_u64Generation = proof.m_u64Generation;
                fresh.m_u64Length = proof.m_u64Length;
                fresh.m_bObservedUnderPhysicalLock = proof.m_bObservedUnderPhysicalLock;
                fresh.m_bNoExistingFileOrTagBeforeCreate =
                    proof.m_bNoExistingFileOrTagBeforeCreate;
                fresh.m_bFreshCreate = proof.m_bFreshCreate;
                fresh.m_bBytesVerified = proof.m_bBytesVerified;
                const lineage_report_retire::FreshProofWriteOutcome proofOutcome =
                    lineage_report_retire::planFreshProofWrite(meta, fresh);
                if (proofOutcome.m_eStatus ==
                    lineage_report_retire::FreshProofWriteStatus::kReady) {
                    outcome.m_vWrites.push_back(proofOutcome.m_write);
                } else if (proofOutcome.m_eStatus ==
                           lineage_report_retire::FreshProofWriteStatus::kExistingSame) {
                    // idempotent replay: keep the existing durable proof.
                } else if (proofOutcome.m_eStatus ==
                           lineage_report_retire::FreshProofWriteStatus::kStorageFailure) {
                    return reject(BlobStatus::kStorageFailure, proofOutcome.m_strReason);
                } else {
                    return reject(BlobStatus::kChunkRecordConflict,
                                  proofOutcome.m_strReason);
                }
            }
        }
    }
    outcome.m_eStatus = BlobStatus::kOk;
    outcome.m_strReason = "chunk_committed_exact_generation";
    outcome.m_bFreshCreationProven = false;
    outcome.m_vCommittedReplicas = chunk.m_vReplicaNodes;
    return outcome;
}

PublishOutcome planPublish(MetaState &meta, const PublishRequest &request) {
    PublishOutcome outcome;
    const auto reject = [&outcome](BlobStatus eStatus, std::string strReason) {
        outcome.m_eStatus = eStatus;
        outcome.m_strReason = std::move(strReason);
        outcome.m_vWrites.clear();
        outcome.m_jsReceipt = Json::object();
        return outcome;
    };
    if (!authorized(request.m_auth, request.m_publish.m_identity.m_strProjectId)) {
        return reject(BlobStatus::kUnauthorized, "unauthorized");
    }
    std::string strFenceReason;
    if (!validFenceShape(request.m_fence, strFenceReason)) {
        return reject(BlobStatus::kInvalidRequest, strFenceReason);
    }
    if (isPausedPlacementState(request.m_fence.m_strState)) {
        return reject(BlobStatus::kPlacementPaused, "placement_write_paused");
    }

    StageFenceRecord fenceRecord;
    bool bFencePresent = false;
    std::string strFenceReadReason;
    bool bFenceReadFailed = false;
    if (!readFenceRecord(meta, request.m_publish.m_identity.m_strBlobId, fenceRecord,
                         bFencePresent, strFenceReadReason, &bFenceReadFailed)) {
        return reject(bFenceReadFailed ? BlobStatus::kStorageFailure
                                       : BlobStatus::kStageFenceCorrupt,
                      strFenceReadReason);
    }
    if (!bFencePresent) {
        return reject(BlobStatus::kStageFenceMissing, "stage_fence_missing");
    }
    if (!fenceMatchesRecord(fenceRecord, request.m_fence, fenceRecord.m_u64PgId) ||
        fenceRecord.m_vFrozenTargets !=
            request.m_publish.m_fileEvidence.m_block.m_vTargetReplicas ||
        fenceRecord.m_strProjectId != request.m_publish.m_identity.m_strProjectId ||
        fenceRecord.m_strQueryId != request.m_publish.m_identity.m_strQueryId ||
        fenceRecord.m_strBlobId != request.m_publish.m_identity.m_strBlobId ||
        fenceRecord.m_strReportSha256 !=
            request.m_publish.m_identity.m_strReportSha256 ||
        fenceRecord.m_u64SizeBytes != request.m_publish.m_identity.m_u64SizeBytes ||
        fenceRecord.m_u64StageGeneration !=
            request.m_publish.m_identity.m_u64Generation) {
        return reject(BlobStatus::kPlacementFenceConflict, "stage_fence_conflict");
    }

    bool bGateOk = true;
    const bool bGateEnabled = readReportBlobGate(meta, &bGateOk);
    if (!bGateOk) {
        return reject(BlobStatus::kStorageFailure, "report_blob_gate_read_failed");
    }
    lineage_report_publish::PublishBuildRequest publishRequest = request.m_publish;
    publishRequest.m_bGateEnabled = bGateEnabled;
    const lineage_report_publish::PublishBuildResult publishResult =
        lineage_report_publish::buildPublishWrites(meta, publishRequest);
    outcome.m_eStatus = mapPublishStatus(publishResult.m_eStatus);
    outcome.m_strReason = publishResult.m_strReason;
    outcome.m_jsReceipt = publishResult.m_jsReceipt;
    if (publishResult.m_eStatus != lineage_report_publish::PublishBuildStatus::kReady) {
        return outcome;
    }
    outcome.m_vWrites = publishResult.m_vWrites;
    // PUBLISH 同一批删除 stage-only fence；object/hold/receipt/owner/quota 与 fence 删除
    // 要么全有要么全无。
    outcome.m_vWrites.push_back(MetaState::rawDelete(
        MetaState::cfMeta(), stageFenceKey(request.m_publish.m_identity.m_strBlobId)));
    outcome.m_vWrites.push_back(MetaState::rawDelete(
        MetaState::cfMeta(),
        stageIndexKey(request.m_publish.m_identity.m_strProjectId,
                      request.m_publish.m_identity.m_strQueryId)));
    return outcome;
}

PublishOutcome publish(MetaState &meta, const PublishRequest &request) {
    PublishOutcome outcome = planPublish(meta, request);
    if (outcome.m_eStatus != BlobStatus::kOk) {
        return outcome;
    }
    if (!meta.applyBatch(outcome.m_vWrites)) {
        outcome.m_eStatus = BlobStatus::kStorageFailure;
        outcome.m_strReason = "publish_apply_failed";
        outcome.m_vWrites.clear();
    }
    return outcome;
}

PurgeOutcome planPurgeLogical(MetaState &meta, const PurgeRequest &request) {
    PurgeOutcome outcome;
    const auto reject = [&outcome](BlobStatus eStatus, std::string strReason) {
        outcome.m_eStatus = eStatus;
        outcome.m_strReason = std::move(strReason);
        outcome.m_vWrites.clear();
        outcome.m_jsTombstone = Json::object();
        return outcome;
    };
    if (!authorized(request.m_auth, request.m_strProjectId)) {
        return reject(BlobStatus::kUnauthorized, "unauthorized");
    }
    if (!ownership::detail::isHex32(request.m_strProjectId) ||
        !ownership::detail::isHex32(request.m_strQueryId) ||
        request.m_u64ApplyIndex == 0 || request.m_strReason.empty() ||
        request.m_strReason.size() > 512 ||
        !validIdempotencyShape(request.m_idempotency)) {
        return reject(BlobStatus::kInvalidRequest, "purge_invalid");
    }

    bool bGateOk = true;
    const bool bGateEnabled = readReportBlobGate(meta, &bGateOk);
    if (!bGateOk) {
        return reject(BlobStatus::kStorageFailure, "report_blob_gate_read_failed");
    }
    if (!bGateEnabled) {
        return reject(BlobStatus::kGateDisabled, "report_blob_gate_disabled");
    }

    if (request.m_idempotency.present()) {
        bool bIdemPresent = false;
        Json jsExisting;
        std::string strIdemReason;
        bool bIdemReadFailed = false;
        if (!readIdempotencyFingerprint(meta, request.m_idempotency, bIdemPresent, jsExisting,
                                        strIdemReason, &bIdemReadFailed)) {
            return reject(bIdemReadFailed ? BlobStatus::kStorageFailure
                                          : BlobStatus::kIdempotencyConflict,
                          strIdemReason);
        }
        if (bIdemPresent) {
            if (jsExisting.value("fingerprint", std::string()) !=
                request.m_idempotency.m_strFingerprint) {
                return reject(BlobStatus::kIdempotencyConflict,
                              "idempotency_fingerprint_conflict");
            }
            // 同 scoped key/指纹的 PURGE 重试必须在检查 tombstone 之前回放原始 200，
            // 不能因报告已 purged 改成 410，也不能再次递减配额。
            if (!jsExisting.contains("response") ||
                !jsExisting["response"].is_string()) {
                return reject(BlobStatus::kIdempotencyConflict,
                              "idempotency_response_missing");
            }
            Json jsReplay;
            try {
                jsReplay = parseJsonStrict(jsExisting["response"].get<std::string>(),
                                           "purge idempotency response");
            } catch (const std::exception &) {
                return reject(BlobStatus::kIdempotencyConflict,
                              "idempotency_response_corrupt");
            }
            if (!jsReplay.is_object() ||
                jsReplay.value("query_id", std::string()) != request.m_strQueryId) {
                return reject(BlobStatus::kIdempotencyConflict,
                              "idempotency_response_identity");
            }
            outcome.m_eStatus = BlobStatus::kOk;
            outcome.m_strReason = "idempotency_replay";
            outcome.m_jsTombstone = jsReplay;
            outcome.m_vWrites.clear();
            return outcome;
        }
    }

    Json jsReport;
    bool bReportPresent = false;
    std::string strReportReason;
    bool bReportReadFailed = false;
    if (!readReportRecord(meta, request.m_strProjectId, request.m_strQueryId, jsReport,
                          bReportPresent, strReportReason, &bReportReadFailed)) {
        return reject(bReportReadFailed ? BlobStatus::kStorageFailure
                                        : BlobStatus::kStageCorrupt,
                      strReportReason);
    }
    if (!bReportPresent) {
        return reject(BlobStatus::kNotFound, "report_not_found");
    }
    if (jsReport["purged"].get<bool>()) {
        outcome.m_u64CurrentRevision = jsReport.value("revision", uint64_t{1});
        return reject(BlobStatus::kAlreadyPurged, "report_purged");
    }
    if (!jsReport.contains("report_sha256") || !jsReport["report_sha256"].is_string() ||
        !isHexSha256(jsReport["report_sha256"].get<std::string>())) {
        return reject(BlobStatus::kStageCorrupt, "report_record_sha_invalid");
    }
    const std::string strReportSha = jsReport["report_sha256"].get<std::string>();
    uint64_t u64Revision = 1;
    if (jsReport.contains("revision")) {
        if (jsReport["revision"].is_number_unsigned()) {
            u64Revision = jsReport["revision"].get<uint64_t>();
        } else if (jsReport["revision"].is_number_integer() &&
                   jsReport["revision"].get<int64_t>() >= 0) {
            u64Revision = static_cast<uint64_t>(jsReport["revision"].get<int64_t>());
        } else {
            return reject(BlobStatus::kStageCorrupt, "report_record_revision_invalid");
        }
    }
    if (u64Revision != request.m_u64ExpectedRevision) {
        outcome.m_u64CurrentRevision = u64Revision;
        return reject(BlobStatus::kRevisionConflict, "report_revision_conflict");
    }
    const std::string strBlobId =
        jsReport.contains("report_blob_id") && jsReport["report_blob_id"].is_string()
            ? jsReport["report_blob_id"].get<std::string>()
            : std::string();

    Json jsQuota;
    std::string strQuotaReason;
    bool bQuotaReadFailed = false;
    if (!readQuotaForPurge(meta, request.m_strProjectId, jsQuota, strQuotaReason,
                           &bQuotaReadFailed)) {
        return reject(bQuotaReadFailed ? BlobStatus::kStorageFailure
                                       : BlobStatus::kQuotaCorrupt,
                      strQuotaReason);
    }
    const uint64_t u64Reports = jsQuota.value("reports", uint64_t{0});
    jsQuota["reports"] = u64Reports > 0 ? u64Reports - 1 : 0;

    const Json jsTombstone = {{"schema_version", 1},
                              {"query_id", request.m_strQueryId},
                              {"revision", u64Revision + 1},
                              {"purged", true},
                              {"purged_at", request.m_strPurgedAt},
                              {"reason", request.m_strReason}};

    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), reportRecordKey(request.m_strProjectId, request.m_strQueryId),
        dumpJson(jsTombstone)));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), quotaKey(request.m_strProjectId), dumpJson(jsQuota)));

    if (!strBlobId.empty()) {
        std::optional<std::string> optOwner;
        try {
            optOwner = meta.getGeneric(MetaState::cfMeta(), ownership::ownerKey(strBlobId));
        } catch (const std::exception &) {
            return reject(BlobStatus::kStorageFailure, "owner_read_failed");
        }
        if (optOwner.has_value()) {
            std::string strOwnerReason;
            const std::optional<ownership::OwnerRecord> optOwnerRecord =
                ownership::decodeOwnerRecord(*optOwner, &strOwnerReason);
            if (!optOwnerRecord.has_value()) {
                return reject(BlobStatus::kOwnerConflict,
                              strOwnerReason.empty() ? "owner_record_corrupt"
                                                     : strOwnerReason);
            }
            ownership::OwnerRecord owner = *optOwnerRecord;
            if (owner.m_strProjectId != request.m_strProjectId ||
                owner.m_strOwnerId != request.m_strQueryId ||
                owner.m_strBlobId != strBlobId ||
                owner.m_strReportSha256 != strReportSha ||
                owner.m_strState != ownership::kOwnerStateHeld) {
                return reject(BlobStatus::kOwnerConflict, "owner_record_mismatch");
            }
            owner.m_strState = ownership::kOwnerStatePurged;
            // `gc_eligible` is only a candidate flag; actual GC requires the Phase B exact
            // fresh-proof guard for every frozen target. Adopted owners are protection-only:
            // purge must not erase adoption provenance or make them eligible.
            owner.m_bGcEligible = !owner.m_bAdopted;
            owner.m_u64PurgedRevision = u64Revision + 1;
            const std::string strOwnerRaw = ownership::encodeOwnerRecord(owner);
            if (strOwnerRaw.empty()) {
                return reject(BlobStatus::kOwnerConflict, "owner_purged_shape_invalid");
            }
            vWrites.push_back(MetaState::rawPut(
                MetaState::cfMeta(), ownership::ownerKey(strBlobId), strOwnerRaw));
        }
    }

    if (request.m_idempotency.present()) {
        const Json jsCommand = {
            {"idempotency_tenant", request.m_idempotency.m_strTenant},
            {"idempotency_key", request.m_idempotency.m_strKey},
            {"idempotency_fingerprint", request.m_idempotency.m_strFingerprint},
            {"idempotency_status", request.m_idempotency.m_u64Status},
            {"idempotency_created_at_ms", request.m_idempotency.m_i64CreatedAtMs}};
        appendIdempotencyWrite(vWrites, jsCommand, dumpJson(jsTombstone));
    }

    outcome.m_jsTombstone = jsTombstone;
    outcome.m_vWrites = vWrites;
    outcome.m_eStatus = BlobStatus::kOk;
    outcome.m_strReason = "purged_logical";
    return outcome;
}

PurgeOutcome purgeLogical(MetaState &meta, const PurgeRequest &request) {
    PurgeOutcome outcome = planPurgeLogical(meta, request);
    if (outcome.m_eStatus != BlobStatus::kOk) {
        return outcome;
    }
    if (!meta.applyBatch(outcome.m_vWrites)) {
        outcome.m_eStatus = BlobStatus::kStorageFailure;
        outcome.m_strReason = "purge_apply_failed";
        outcome.m_vWrites.clear();
    }
    return outcome;
}

}  // namespace sp::engine::lineage_report_blob
