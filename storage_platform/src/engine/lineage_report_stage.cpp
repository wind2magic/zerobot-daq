/**
 * @file lineage_report_stage.cpp
 * @brief STAGE 的纯规划实现：只读状态并返回 checked RawWrite，不落盘、不写文件。
 */

#include "engine/lineage_report_stage.h"

#include <limits>
#include <optional>
#include <utility>

#include "common/crypto.h"
#include "common/jsonutil.h"
#include "engine/keycodec.h"

namespace sp::engine::lineage_report_stage {

namespace {

namespace ownership = lineage_report_ownership;

/** @brief 现有报告 receipt 键：lineage/query/<len>:<project>/<query_id>。 */
std::string reportRecordKey(const std::string &strProjectId, const std::string &strQueryId) {
    return "lineage/query/" + encodeSegment(strProjectId) + "/" + strQueryId;
}

bool readStagingUsage(MetaState &meta, const std::string &strProjectId, ownership::StagingUsage &usage,
                      std::string &strReason, bool *pbReadFailure = nullptr) {
    usage = ownership::StagingUsage();
    if (pbReadFailure != nullptr) {
        *pbReadFailure = false;
    }
    std::optional<std::string> optRaw;
    try {
        optRaw = meta.getGeneric(MetaState::cfMeta(), ownership::stagingKey(strProjectId));
    } catch (const std::exception &) {
        if (pbReadFailure != nullptr) {
            *pbReadFailure = true;
        }
        strReason = "staging_counter_read_failed";
        return false;
    }
    if (!optRaw.has_value()) {
        return true;
    }
    try {
        const Json js = parseJsonStrict(*optRaw, "血缘报告 staging 计数");
        checkFields(js, {"count", "bytes"}, {"count", "bytes"}, "血缘报告 staging 计数");
        usage.m_u64Count = requireUint64(js, "count", "血缘报告 staging 计数");
        usage.m_u64Bytes = requireUint64(js, "bytes", "血缘报告 staging 计数");
    } catch (const std::exception &) {
        strReason = "staging_counter_corrupt";
        return false;
    }
    return true;
}

std::string encodeStagingUsage(const ownership::StagingUsage &usage) {
    return dumpJson({{"count", usage.m_u64Count}, {"bytes", usage.m_u64Bytes}});
}

/** @brief 读 chunkgen 水位；损坏字段 fail closed，不猜 max_gc。 */
bool probeChunkWatermark(MetaState &meta, const std::string &strChunkId, bool &bExists,
                         uint64_t &u64LastIndex, std::string &strReason,
                         bool *pbReadFailure = nullptr) {
    bExists = false;
    u64LastIndex = 0;
    if (pbReadFailure != nullptr) {
        *pbReadFailure = false;
    }
    std::optional<std::string> optRaw;
    try {
        optRaw = meta.getGeneric(MetaState::cfChunks(),
                                 MetaState::keyChunkGeneration(strChunkId));
    } catch (const std::exception &) {
        if (pbReadFailure != nullptr) {
            *pbReadFailure = true;
        }
        strReason = "chunk_generation_read_failed";
        return false;
    }
    if (!optRaw.has_value()) {
        return true;
    }
    try {
        const Json js = parseJsonStrict(*optRaw, "ChunkGeneration");
        if (!js.is_object()) {
            strReason = "chunk_generation_corrupt";
            return false;
        }
        for (const char *szField : {"generation", "last_index", "max_gc"}) {
            const auto iterField = js.find(szField);
            if (iterField == js.end()) {
                continue;
            }
            if (iterField->is_number_unsigned()) {
                continue;
            }
            if (iterField->is_number_integer() && iterField->get<int64_t>() >= 0) {
                continue;
            }
            strReason = "chunk_generation_corrupt";
            return false;
        }
        bExists = true;
        u64LastIndex = js.value("last_index", uint64_t{0});
    } catch (const std::exception &) {
        strReason = "chunk_generation_corrupt";
        return false;
    }
    return true;
}

/**
 * @brief 复用公开的 floor / max_gc 读语义，只产生新水位值，不调用分配写路径。
 *
 * `MetaState::allocateChunkGenerations` 会立即 applyBatch，不能嵌进本批。此处使用公开的
 * `chunkGenerationFloor` + `chunkMaxGcGeneration`，并另行严格读取 watermark 的 last_index
 * 做同索引重放判定；水位 JSON 形状只复现已有的 generation/last_index/max_gc 三字段。
 */
StageBuildStatus planChunkGeneration(MetaState &meta, const std::string &strChunkId,
                                     uint64_t u64ApplyIndex, uint64_t &u64Generation,
                                     uint64_t &u64MaxGc, std::string &strReason) {
    bool bExists = false;
    uint64_t u64LastIndex = 0;
    bool bWatermarkReadFailed = false;
    if (!probeChunkWatermark(meta, strChunkId, bExists, u64LastIndex, strReason,
                             &bWatermarkReadFailed)) {
        return bWatermarkReadFailed ? StageBuildStatus::kStorageFailure
                                    : StageBuildStatus::kRecordCorrupt;
    }
    if (bExists && u64LastIndex == u64ApplyIndex) {
        strReason = "chunk_generation_index_reused_without_stage";
        return StageBuildStatus::kGenerationConflict;
    }
    uint64_t u64Floor = 0;
    try {
        u64Floor = meta.chunkGenerationFloor(strChunkId);
    } catch (const std::exception &ex) {
        if (std::string_view(ex.what()).find("读取失败") != std::string_view::npos) {
            strReason = "chunk_generation_read_failed";
            return StageBuildStatus::kStorageFailure;
        }
        strReason = "chunk_generation_corrupt";
        return StageBuildStatus::kRecordCorrupt;
    }
    if (u64Floor == std::numeric_limits<uint64_t>::max()) {
        strReason = "chunk_generation_exhausted";
        return StageBuildStatus::kGenerationExhausted;
    }
    try {
        u64MaxGc = meta.chunkMaxGcGeneration(strChunkId);
    } catch (const std::exception &) {
        strReason = "chunk_generation_read_failed";
        return StageBuildStatus::kStorageFailure;
    }
    u64Generation = u64Floor + 1;
    if (u64Generation <= u64MaxGc) {
        // - 病态/损坏水位下 max_gc 可能越过分配下界；此时新预约可能已被回收，fail closed。
        strReason = "chunk_generation_reservation_stale";
        return StageBuildStatus::kGenerationConflict;
    }
    return StageBuildStatus::kReady;
}

std::string encodeChunkGenerationReservation(uint64_t u64Generation, uint64_t u64LastIndex,
                                             uint64_t u64MaxGc) {
    return dumpJson({{"generation", u64Generation},
                     {"last_index", u64LastIndex},
                     {"max_gc", u64MaxGc}});
}

std::string encodeStageHold(const ownership::BlockHold &block, uint64_t u64Reservation,
                            uint64_t u64StageEpoch) {
    return dumpJson({{"index", block.m_u32Index},
                     {"chunk_id", block.m_strChunkId},
                     {"length", block.m_u64Length},
                     {"generation", u64Reservation},
                     {"stage_epoch", u64StageEpoch},
                     {"target_replicas", block.m_vTargetReplicas}});
}

std::string encodeChunkRefObject(const std::string &strBlobId, uint32_t u32Index) {
    return dumpJson({{"owner_kind", kChunkRefOwnerObject},
                     {"owner_id", strBlobId},
                     {"index", u32Index}});
}

/** @brief 后置断言：本层只能产生 STAGE 允许的键，不能顺手改对象/块/owner/配额。 */
bool isAllowedStageWrite(const MetaState::RawWrite &write, const ownership::StageRecord &stage) {
    if (write.m_bDelete) {
        return false;
    }
    const std::string &strBlobId = stage.m_identity.m_strBlobId;
    const std::string &strProjectId = stage.m_identity.m_strProjectId;
    if (write.m_strCf == MetaState::cfMeta()) {
        return write.m_strKey == ownership::stageKey(strBlobId) ||
               write.m_strKey == keyObjectChunk(strBlobId, 0) ||
               write.m_strKey == ownership::stagingKey(strProjectId);
    }
    if (write.m_strCf == MetaState::cfChunks()) {
        return write.m_strKey == MetaState::keyChunkGeneration(stage.m_block.m_strChunkId);
    }
    if (write.m_strCf == MetaState::cfChunkRefs()) {
        return write.m_strKey == keyChunkRefObject(stage.m_block.m_strChunkId, strBlobId, 0);
    }
    return false;
}

}  // namespace

StageBuildResult buildStageWrites(MetaState &meta, const StageBuildRequest &request) {
    StageBuildResult result;
    const auto reject = [&result](StageBuildStatus eStatus, std::string strReason) {
        result.m_eStatus = eStatus;
        result.m_strReason = std::move(strReason);
        result.m_vWrites.clear();
        result.m_stage = ownership::StageRecord();
        return result;
    };

    // 1) 只校验形状；预约由本层填入。输入携带非零 reservation 时拒绝，避免绕过分配。
    if (request.m_u64ApplyIndex == 0) {
        return reject(StageBuildStatus::kInvalidRequest, "apply_index_invalid");
    }
    if (request.m_block.m_u64Reservation != 0) {
        return reject(StageBuildStatus::kInvalidRequest, "block_reservation_must_be_zero");
    }
    ownership::StageRecord stage;
    stage.m_identity = request.m_identity;
    stage.m_strState = ownership::kStageStateStaged;
    stage.m_block = request.m_block;
    stage.m_block.m_u64Reservation = 1;  // sentinel: 先过共享 shape 校验
    std::string strReason;
    if (!ownership::validateStageRecord(stage, &strReason)) {
        return reject(StageBuildStatus::kInvalidRequest,
                      strReason.empty() ? "stage_invalid" : strReason);
    }
    stage.m_block.m_u64Reservation = 0;

    const std::string &strProjectId = stage.m_identity.m_strProjectId;
    const std::string &strQueryId = stage.m_identity.m_strQueryId;
    const std::string &strBlobId = stage.m_identity.m_strBlobId;
    const std::string &strChunkId = stage.m_block.m_strChunkId;
    const uint64_t u64SizeBytes = stage.m_identity.m_u64SizeBytes;

    // 2) stage 键优先：同一 stage 身份的重试必须复用既有记录与预约，不再动计数。
    std::optional<std::string> optExistingStage;
    try {
        optExistingStage =
            meta.getGeneric(MetaState::cfMeta(), ownership::stageKey(strBlobId));
    } catch (const std::exception &) {
        return reject(StageBuildStatus::kStorageFailure, "stage_read_failed");
    }
    if (optExistingStage.has_value()) {
        const std::optional<ownership::StageRecord> optDecoded =
            ownership::decodeStageRecord(*optExistingStage, &strReason);
        if (!optDecoded.has_value()) {
            return reject(StageBuildStatus::kRecordCorrupt, "stage_record_corrupt");
        }
        if (ownership::sameStageIdentity(optDecoded->m_identity, stage.m_identity) &&
            optDecoded->m_block.m_u32Index == stage.m_block.m_u32Index &&
            optDecoded->m_block.m_strChunkId == stage.m_block.m_strChunkId &&
            optDecoded->m_block.m_u64Length == stage.m_block.m_u64Length) {
            result.m_eStatus = StageBuildStatus::kReplayExisting;
            result.m_strReason = "stage_replay";
            result.m_stage = *optDecoded;
            return result;
        }
        return reject(StageBuildStatus::kStageConflict, "stage_identity_conflict");
    }

    // 3) 精确 fence 输入；本层不读本地配置。
    if (!request.m_bGateEnabled) {
        return reject(StageBuildStatus::kGateDisabled, "report_blob_gate_disabled");
    }

    // 4) 现有报告记录：可见同摘要幂等，墓碑 410，异内容 409，坏记录 fail closed。
    try {
        const std::optional<std::string> optReport =
            meta.getGeneric(MetaState::cfMeta(), reportRecordKey(strProjectId, strQueryId));
        if (optReport.has_value()) {
            Json jsReport;
            try {
                jsReport = parseJsonStrict(*optReport, "血缘报告记录");
            } catch (const std::exception &) {
                return reject(StageBuildStatus::kRecordCorrupt, "report_record_unparsable");
            }
            if (!jsReport.is_object() || !jsReport.contains("purged") ||
                !jsReport["purged"].is_boolean()) {
                return reject(StageBuildStatus::kRecordCorrupt, "report_record_shape");
            }
            if (jsReport["purged"].get<bool>()) {
                return reject(StageBuildStatus::kAlreadyPurged, "report_purged");
            }
            if (!jsReport.contains("report_sha256") ||
                !jsReport["report_sha256"].is_string()) {
                return reject(StageBuildStatus::kRecordCorrupt, "report_record_sha_missing");
            }
            const std::string strExistingSha = jsReport["report_sha256"].get<std::string>();
            if (!isHexSha256(strExistingSha)) {
                return reject(StageBuildStatus::kRecordCorrupt, "report_record_sha_invalid");
            }
            if (strExistingSha == stage.m_identity.m_strReportSha256) {
                return reject(StageBuildStatus::kAlreadyReceived, "report_already_received");
            }
            return reject(StageBuildStatus::kQueryConflict, "report_content_conflict");
        }
    } catch (const std::exception &) {
        return reject(StageBuildStatus::kStorageFailure, "report_read_failed");
    }

    // 4b) 新报告配额；已收到/已清理/冲突先按报告记录返回，重试不因配额满而变 429。
    if (request.m_u64ProjectReports >= kMaxReportsPerProject) {
        return reject(StageBuildStatus::kQuotaExceeded, "report_quota_exceeded");
    }

    // 5) 任何 generic object/chunk/owner 已占用都拒绝；读取失败不得当成"没有冲突"。
    try {
        if (meta.getGeneric(MetaState::cfMeta(), keyObject(strBlobId)).has_value()) {
            return reject(StageBuildStatus::kObjectCollision, "object_exists");
        }
        if (meta.getGeneric(MetaState::cfMeta(), MetaState::keyBlobOwner(strBlobId))
                .has_value()) {
            return reject(StageBuildStatus::kOwnerCollision, "blob_owner_exists");
        }
        if (meta.getGeneric(MetaState::cfMeta(), ownership::ownerKey(strBlobId)).has_value()) {
            return reject(StageBuildStatus::kOwnerCollision, "report_owner_exists");
        }
        bool bHoldScanOk = false;
        const bool bHoldFound = meta.hasKeyWithPrefixChecked(
            MetaState::cfMeta(), keyObjectChunkPrefix(strBlobId), &bHoldScanOk);
        if (!bHoldScanOk) {
            return reject(StageBuildStatus::kStorageFailure, "hold_scan_failed");
        }
        if (bHoldFound) {
            return reject(StageBuildStatus::kHoldCollision, "object_chunk_hold_exists");
        }
    } catch (const std::exception &) {
        return reject(StageBuildStatus::kStorageFailure, "collision_read_failed");
    }

    // 6) 精确 staging 计数与上限；损坏计数 fail closed。
    ownership::StagingUsage usage;
    bool bUsageReadFailed = false;
    if (!readStagingUsage(meta, strProjectId, usage, strReason, &bUsageReadFailed)) {
        return reject(bUsageReadFailed ? StageBuildStatus::kStorageFailure
                                       : StageBuildStatus::kCounterCorrupt,
                      strReason);
    }
    switch (ownership::checkStagingAdmission(usage, u64SizeBytes)) {
        case ownership::StagingAdmission::kAdmitted:
            break;
        case ownership::StagingAdmission::kReportTooLarge:
            return reject(StageBuildStatus::kReportTooLarge, "report_too_large");
        case ownership::StagingAdmission::kCountExceeded:
            return reject(StageBuildStatus::kStagingCountExceeded, "staging_count_exceeded");
        case ownership::StagingAdmission::kBytesExceeded:
            return reject(StageBuildStatus::kStagingBytesExceeded, "staging_bytes_exceeded");
    }

    // 7) chunk 代际预约：只产生新水位值，不调用会立即落盘的分配函数。
    uint64_t u64Generation = 0;
    uint64_t u64MaxGc = 0;
    const StageBuildStatus eGeneration = planChunkGeneration(
        meta, strChunkId, request.m_u64ApplyIndex, u64Generation, u64MaxGc, strReason);
    if (eGeneration != StageBuildStatus::kReady) {
        return reject(eGeneration, strReason);
    }
    stage.m_block.m_u64Reservation = u64Generation;

    const std::string strStageRaw = ownership::encodeStageRecord(stage);
    if (strStageRaw.empty()) {
        return reject(StageBuildStatus::kInternalError, "stage_encode_failed");
    }

    // 8) 同一批 checked 写入：stage 行 + 权威 hold + 可选反向索引 + 代际水位 + 计数。
    result.m_stage = stage;
    result.m_vWrites.push_back(
        MetaState::rawPut(MetaState::cfMeta(), ownership::stageKey(strBlobId), strStageRaw));
    result.m_vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), keyObjectChunk(strBlobId, 0),
        encodeStageHold(stage.m_block, u64Generation, stage.m_identity.m_u64Generation)));
    try {
        if (meta.chunkRefIndexWriteEnabled()) {
            result.m_vWrites.push_back(MetaState::rawPut(
                MetaState::cfChunkRefs(), keyChunkRefObject(strChunkId, strBlobId, 0),
                encodeChunkRefObject(strBlobId, 0)));
        }
    } catch (const std::exception &) {
        return reject(StageBuildStatus::kStorageFailure, "chunkref_flag_read_failed");
    }
    result.m_vWrites.push_back(MetaState::rawPut(
        MetaState::cfChunks(), MetaState::keyChunkGeneration(strChunkId),
        encodeChunkGenerationReservation(u64Generation, request.m_u64ApplyIndex, u64MaxGc)));

    ownership::StagingUsage nextUsage;
    nextUsage.m_u64Count = usage.m_u64Count + 1;
    nextUsage.m_u64Bytes = usage.m_u64Bytes + u64SizeBytes;
    result.m_vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ownership::stagingKey(strProjectId),
        encodeStagingUsage(nextUsage)));

    for (const MetaState::RawWrite &write : result.m_vWrites) {
        if (!isAllowedStageWrite(write, stage)) {
            return reject(StageBuildStatus::kInternalError, "unexpected_stage_write");
        }
    }

    result.m_eStatus = StageBuildStatus::kReady;
    result.m_strReason = "stage_ready";
    return result;
}

}  // namespace sp::engine::lineage_report_stage
