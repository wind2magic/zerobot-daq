/**
 * @file lineage_report_publish.cpp
 * @brief PUBLISH 的纯规划实现：只读状态并返回 checked RawWrite，不落盘、不写文件。
 */

#include "engine/lineage_report_publish.h"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "common/crypto.h"
#include "common/pathcheck.h"
#include "engine/engine_internal.h"
#include "engine/keycodec.h"
#include "engine/metastate_internal.h"

namespace sp::engine::lineage_report_publish {

namespace {

namespace ownership = lineage_report_ownership;

/** @brief 复现 STAGE 写入的权威 hold 形状；本层只读不改。 */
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

struct ExistingReport {
    bool m_bPurged = false;
    std::string m_strReportSha256;
    uint64_t m_u64Revision = 0;
};

constexpr std::size_t kMaxHeaderBytes = 64ULL << 10;
constexpr std::size_t kMaxObservedAtBytes = 128;
constexpr std::size_t kMaxIdempotencySegmentBytes = 128;
/** @brief §13.3.1 / STAGE 现有每项目未清理报告上限。 */
constexpr uint64_t kMaxReportsPerProject = 10000;
std::string reportRecordKey(const std::string &strProjectId, const std::string &strQueryId) {
    return "lineage/query/" + encodeSegment(strProjectId) + "/" + strQueryId;
}

std::string quotaKey(const std::string &strProjectId) {
    return "lineage/quota/" + encodeSegment(strProjectId);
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

bool isValidIdentity(const ownership::StageIdentity &identity) {
    return ownership::detail::isHex32(identity.m_strProjectId) &&
           ownership::detail::isHex32(identity.m_strQueryId) &&
           ownership::detail::isHex32(identity.m_strBlobId) &&
           isHexSha256(identity.m_strReportSha256) &&
           identity.m_u64SizeBytes > 0 &&
           identity.m_u64SizeBytes <= ownership::kReportMaxBytes &&
           identity.m_u64Generation > 0;
}

std::optional<HoldRecord> decodeHoldRecord(std::string_view vRaw, std::string &strReason) {
    strReason.clear();
    Json js;
    try {
        js = parseJsonStrict(vRaw, "血缘报告 stage hold");
    } catch (const std::exception &) {
        strReason = "hold_unparsable";
        return std::nullopt;
    }
    try {
        const std::vector<std::string> vFields = {
            "index", "chunk_id", "length", "generation", "stage_epoch", "target_replicas"};
        checkFields(js, vFields, vFields, "血缘报告 stage hold");
        HoldRecord record;
        const uint64_t u64Index = requireUint64(js, "index", "血缘报告 stage hold");
        if (u64Index > std::numeric_limits<uint32_t>::max()) {
            strReason = "hold_shape";
            return std::nullopt;
        }
        record.m_u32Index = static_cast<uint32_t>(u64Index);
        record.m_strChunkId = requireString(js, "chunk_id", 64, "血缘报告 stage hold");
        record.m_u64Length = requireUint64(js, "length", "血缘报告 stage hold");
        record.m_u64Generation = requireUint64(js, "generation", "血缘报告 stage hold");
        record.m_u64StageEpoch = requireUint64(js, "stage_epoch", "血缘报告 stage hold");
        record.m_vTargetReplicas = ownership::detail::requireStringArray(
            js, "target_replicas", ownership::kMaxReplicasPerBlock,
            ownership::kMaxReplicaIdBytes);
        if (!isHexSha256(record.m_strChunkId) || record.m_u64Length == 0 ||
            record.m_u64Generation == 0 || record.m_u64StageEpoch == 0 ||
            record.m_vTargetReplicas.empty()) {
            strReason = "hold_shape";
            return std::nullopt;
        }
        for (std::size_t nIndex = 0; nIndex < record.m_vTargetReplicas.size(); ++nIndex) {
            if (std::find(record.m_vTargetReplicas.begin(),
                          record.m_vTargetReplicas.begin() +
                              static_cast<std::ptrdiff_t>(nIndex),
                          record.m_vTargetReplicas[nIndex]) !=
                record.m_vTargetReplicas.begin() +
                    static_cast<std::ptrdiff_t>(nIndex)) {
                strReason = "hold_replica_duplicate";
                return std::nullopt;
            }
        }
        return record;
    } catch (const std::exception &) {
        strReason = "hold_shape";
        return std::nullopt;
    }
}

std::optional<ChunkGenerationRecord> decodeChunkGenerationRecord(std::string_view vRaw,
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
        const std::vector<std::string> vFields = {"generation", "last_index", "max_gc"};
        checkFields(js, vFields, vFields, "ChunkGeneration");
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

std::optional<ExistingReport> decodeReportRecord(std::string_view vRaw, std::string &strReason) {
    strReason.clear();
    Json js;
    try {
        js = parseJsonStrict(vRaw, "血缘报告记录");
    } catch (const std::exception &) {
        strReason = "report_record_unparsable";
        return std::nullopt;
    }
    if (!js.is_object() || !js.contains("purged") || !js["purged"].is_boolean()) {
        strReason = "report_record_shape";
        return std::nullopt;
    }
    ExistingReport report;
    report.m_bPurged = js["purged"].get<bool>();
    if (report.m_bPurged) {
        return report;
    }
    if (!js.contains("report_sha256") || !js["report_sha256"].is_string()) {
        strReason = "report_record_sha_missing";
        return std::nullopt;
    }
    report.m_strReportSha256 = js["report_sha256"].get<std::string>();
    if (!isHexSha256(report.m_strReportSha256)) {
        strReason = "report_record_sha_invalid";
        return std::nullopt;
    }
    if (js.contains("revision")) {
        if (js["revision"].is_number_unsigned()) {
            report.m_u64Revision = js["revision"].get<uint64_t>();
        } else if (js["revision"].is_number_integer() &&
                   js["revision"].get<int64_t>() >= 0) {
            report.m_u64Revision = static_cast<uint64_t>(js["revision"].get<int64_t>());
        } else {
            strReason = "report_record_revision_invalid";
            return std::nullopt;
        }
    } else {
        report.m_u64Revision = 1;
    }
    return report;
}

bool readStagingUsage(MetaState &meta, const std::string &strProjectId,
                      ownership::StagingUsage &usage, std::string &strReason,
                      bool *pbReadFailure = nullptr) {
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
        strReason = "staging_counter_missing";
        return false;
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

bool readQuota(MetaState &meta, const std::string &strProjectId, Json &jsQuota,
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
    Json jsParsed;
    try {
        jsParsed = parseJsonStrict(*optRaw, "lineage quota");
    } catch (const std::exception &) {
        strReason = "quota_unparsable";
        return false;
    }
    if (!jsParsed.is_object()) {
        strReason = "quota_not_object";
        return false;
    }
    const auto fnRead = [&jsParsed, &strReason](const char *szKey, uint64_t &u64Out) {
        const auto iter = jsParsed.find(szKey);
        if (iter == jsParsed.end()) {
            u64Out = 0;
            return true;
        }
        if (iter->is_number_unsigned()) {
            u64Out = iter->get<uint64_t>();
            return true;
        }
        if (iter->is_number_integer()) {
            const int64_t i64Value = iter->get<int64_t>();
            if (i64Value < 0) {
                strReason = std::string("quota_negative_") + szKey;
                return false;
            }
            u64Out = static_cast<uint64_t>(i64Value);
            return true;
        }
        strReason = std::string("quota_type_") + szKey;
        return false;
    };
    uint64_t u64Reports = 0;
    uint64_t u64ActiveImports = 0;
    if (!fnRead("reports", u64Reports) || !fnRead("active_imports", u64ActiveImports)) {
        return false;
    }
    jsQuota = jsParsed;
    jsQuota["reports"] = u64Reports;
    jsQuota["active_imports"] = u64ActiveImports;
    return true;
}

std::string encodeHold(const ownership::BlockHold &block, uint64_t u64StageEpoch) {
    return dumpJson({{"index", block.m_u32Index},
                     {"chunk_id", block.m_strChunkId},
                     {"length", block.m_u64Length},
                     {"generation", block.m_u64Reservation},
                     {"stage_epoch", u64StageEpoch},
                     {"target_replicas", block.m_vTargetReplicas}});
}

Json makeV2Receipt(const PublishBuildRequest &request) {
    return Json{{"schema_version", 2},
                {"query_id", request.m_identity.m_strQueryId},
                {"revision", 1},
                {"header", request.m_jsHeader},
                {"report_blob_id", request.m_identity.m_strBlobId},
                {"report_sha256", request.m_identity.m_strReportSha256},
                {"observed_at", request.m_strObservedAt},
                {"purged", false}};
}

Json makeResponseReceipt(const PublishBuildRequest &request, uint64_t u64Revision) {
    return Json{{"query_id", request.m_identity.m_strQueryId},
                {"revision", u64Revision},
                {"report_sha256", request.m_identity.m_strReportSha256}};
}

/**
 * @brief chunk.record 副本集必须是冻结计划副本的规范升序子集，并满足 durable quorum。
 *
 * 计划全量在 hold 中保留；记录只写已确认 durable 的副本，不能把未确认目标伪装成已落盘。
 */
bool canonicalDurableSubset(const std::vector<std::string> &vNodes,
                            const std::vector<std::string> &vFrozenTargets,
                            std::size_t &nRequired) {
    nRequired = std::min<std::size_t>(static_cast<std::size_t>(kMinDurableReplicas),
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

bool isAllowedPublishWrite(const MetaState::RawWrite &write, const PublishBuildRequest &request,
                           bool bIndexEnabled) {
    const auto &identity = request.m_identity;
    if (write.m_strCf == MetaState::cfMeta()) {
        if (write.m_strKey == ownership::stageKey(identity.m_strBlobId)) {
            return write.m_bDelete;
        }
        if (write.m_bDelete) {
            return false;
        }
        return write.m_strKey == keyObject(identity.m_strBlobId) ||
               write.m_strKey == keyObjectChunk(identity.m_strBlobId, 0) ||
               write.m_strKey ==
                   reportRecordKey(identity.m_strProjectId, identity.m_strQueryId) ||
               write.m_strKey == ownership::ownerKey(identity.m_strBlobId) ||
               write.m_strKey == ownership::stagingKey(identity.m_strProjectId) ||
               write.m_strKey == quotaKey(identity.m_strProjectId);
    }
    if (write.m_strCf == MetaState::cfChunkRefs()) {
        return !write.m_bDelete && bIndexEnabled &&
               write.m_strKey ==
                   keyChunkRefObject(request.m_fileEvidence.m_block.m_strChunkId,
                                     identity.m_strBlobId, 0);
    }
    if (write.m_strCf == MetaState::cfIdempotency()) {
        return !write.m_bDelete && request.m_idempotency.present() &&
               write.m_strKey ==
                   keyIdempotency(request.m_idempotency.m_strTenant,
                                  request.m_idempotency.m_strKey);
    }
    return false;
}

}  // namespace

ReportByteDigestEvidence verifyReportByteDigests(std::string_view vRawBytes,
                                                 const std::string &strHoldChunkId,
                                                 const std::string &strReportSha256) {
    ReportByteDigestEvidence evidence;
    if (!isHexSha256(strHoldChunkId) || !isHexSha256(strReportSha256)) {
        evidence.m_strReason = "digest_shape";
        return evidence;
    }
    const std::string strRawBytes(vRawBytes);
    const std::string strRawSha256 = sha256Hex(strRawBytes);
    evidence.m_bRawBytesMatchHold = strRawSha256 == strHoldChunkId;
    evidence.m_bRawBytesMatchReportSha = strRawSha256 == strReportSha256;
    try {
        const Json jsReport = parseJsonStrict(strRawBytes, "lineage report");
        evidence.m_bBytesParsed = true;
        evidence.m_bCanonicalReportMatchesReportSha =
            sha256Hex(canonicalJson(jsReport)) == strReportSha256;
    } catch (const std::exception &) {
        evidence.m_strReason = "report_bytes_not_strict_json";
    }
    return evidence;
}

PublishBuildResult buildPublishWrites(MetaState &meta, const PublishBuildRequest &request) {
    PublishBuildResult result;
    const auto reject = [&result](PublishBuildStatus eStatus, std::string strReason) {
        result.m_eStatus = eStatus;
        result.m_strReason = std::move(strReason);
        result.m_vWrites.clear();
        result.m_jsReceipt = Json::object();
        return result;
    };

    // 1) 输入形状。身份六项必须与 STAGE 写入的六项同形。
    if (request.m_u64ApplyIndex == 0) {
        return reject(PublishBuildStatus::kInvalidRequest, "apply_index_invalid");
    }
    if (!isValidIdentity(request.m_identity)) {
        return reject(PublishBuildStatus::kInvalidRequest, "identity_invalid");
    }
    if (!request.m_jsHeader.is_object() ||
        dumpJson(request.m_jsHeader).size() > kMaxHeaderBytes) {
        return reject(PublishBuildStatus::kInvalidRequest, "header_invalid");
    }
    if (request.m_strObservedAt.size() > kMaxObservedAtBytes ||
        !isValidUtf8(request.m_strObservedAt)) {
        return reject(PublishBuildStatus::kInvalidRequest, "observed_at_invalid");
    }
    if (request.m_i64CreatedAtMs < 0) {
        return reject(PublishBuildStatus::kInvalidRequest, "created_at_invalid");
    }
    const ownership::BlockHold &fileBlock = request.m_fileEvidence.m_block;
    if (fileBlock.m_u32Index != 0 || !isHexSha256(fileBlock.m_strChunkId) ||
        fileBlock.m_u64Length == 0 || fileBlock.m_u64Reservation == 0 ||
        fileBlock.m_vTargetReplicas.empty() ||
        fileBlock.m_vTargetReplicas.size() > ownership::kMaxReplicasPerBlock) {
        return reject(PublishBuildStatus::kFileEvidenceMismatch, "file_evidence_shape");
    }
    for (std::size_t nIndex = 0; nIndex < fileBlock.m_vTargetReplicas.size(); ++nIndex) {
        if (!ownership::detail::isBoundedText(fileBlock.m_vTargetReplicas[nIndex],
                                              ownership::kMaxReplicaIdBytes) ||
            std::find(fileBlock.m_vTargetReplicas.begin(),
                      fileBlock.m_vTargetReplicas.begin() +
                          static_cast<std::ptrdiff_t>(nIndex),
                      fileBlock.m_vTargetReplicas[nIndex]) !=
                fileBlock.m_vTargetReplicas.begin() +
                    static_cast<std::ptrdiff_t>(nIndex)) {
            return reject(PublishBuildStatus::kFileEvidenceMismatch,
                          "file_evidence_replica_invalid");
        }
    }
    {
        const std::vector<std::string> &vVerified =
            request.m_fileEvidence.m_vDurablyVerifiedReplicas;
        if (vVerified.empty() || vVerified.size() > ownership::kMaxReplicasPerBlock) {
            return reject(PublishBuildStatus::kFileEvidenceUnverified,
                          "durable_quorum_not_proven");
        }
        for (std::size_t nIndex = 0; nIndex < vVerified.size(); ++nIndex) {
            if (!ownership::detail::isBoundedText(vVerified[nIndex],
                                                  ownership::kMaxReplicaIdBytes) ||
                std::find(vVerified.begin(),
                          vVerified.begin() + static_cast<std::ptrdiff_t>(nIndex),
                          vVerified[nIndex]) !=
                    vVerified.begin() + static_cast<std::ptrdiff_t>(nIndex)) {
                return reject(PublishBuildStatus::kFileEvidenceMismatch,
                              "durable_replica_invalid");
            }
        }
    }

    // 2) 可选幂等：先校验形状并读取既有回执；异指纹即冲突，不覆盖。
    bool bIdempotencyReplay = false;
    Json jsIdempotencyResponse = Json::object();
    if (request.m_idempotency.present()) {
        const PublishIdempotency &idempotency = request.m_idempotency;
        if (idempotency.m_strTenant.size() > kMaxIdempotencySegmentBytes ||
            !isPrintableAscii(idempotency.m_strTenant) ||
            idempotency.m_strKey.size() > kMaxIdempotencySegmentBytes ||
            !isPrintableAscii(idempotency.m_strKey) ||
            !isHexSha256(idempotency.m_strFingerprint) ||
            idempotency.m_u64Status < 100 || idempotency.m_u64Status > 599) {
            return reject(PublishBuildStatus::kInvalidRequest, "idempotency_invalid");
        }
        std::optional<std::string> optExisting;
        try {
            optExisting = meta.getGeneric(
                MetaState::cfIdempotency(),
                keyIdempotency(idempotency.m_strTenant, idempotency.m_strKey));
        } catch (const std::exception &) {
            return reject(PublishBuildStatus::kStorageFailure, "idempotency_read_failed");
        }
        if (optExisting.has_value()) {
            Json jsExisting;
            try {
                jsExisting = parseJsonStrict(*optExisting, "idempotency record");
            } catch (const std::exception &) {
                return reject(PublishBuildStatus::kIdempotencyRecordCorrupt,
                              "idempotency_record_corrupt");
            }
            if (!jsExisting.is_object() || !jsExisting.contains("fingerprint") ||
                !jsExisting["fingerprint"].is_string()) {
                return reject(PublishBuildStatus::kIdempotencyRecordCorrupt,
                              "idempotency_record_shape");
            }
            const std::string strStoredFingerprint =
                jsExisting["fingerprint"].get<std::string>();
            if (strStoredFingerprint != idempotency.m_strFingerprint) {
                return reject(PublishBuildStatus::kIdempotencyConflict,
                              "idempotency_fingerprint_conflict");
            }
            bIdempotencyReplay = true;
            if (jsExisting.contains("response") && jsExisting["response"].is_string()) {
                try {
                    jsIdempotencyResponse =
                        parseJsonStrict(jsExisting["response"].get<std::string>(),
                                        "idempotency response");
                } catch (const std::exception &) {
                    return reject(PublishBuildStatus::kIdempotencyRecordCorrupt,
                                  "idempotency_response_corrupt");
                }
            }
        }
    }

    // 3) 既有报告记录优先：可见同摘要幂等、墓碑 410、异内容冲突；坏记录 fail closed。
    try {
        const std::optional<std::string> optReport = meta.getGeneric(
            MetaState::cfMeta(),
            reportRecordKey(request.m_identity.m_strProjectId,
                            request.m_identity.m_strQueryId));
        if (optReport.has_value()) {
            std::string strReason;
            const std::optional<ExistingReport> optExisting =
                decodeReportRecord(*optReport, strReason);
            if (!optExisting.has_value()) {
                return reject(PublishBuildStatus::kReportRecordCorrupt,
                              strReason.empty() ? "report_record_corrupt" : strReason);
            }
            if (optExisting->m_bPurged) {
                return reject(PublishBuildStatus::kAlreadyPurged, "report_purged");
            }
            if (optExisting->m_strReportSha256 != request.m_identity.m_strReportSha256) {
                return reject(PublishBuildStatus::kQueryConflict, "report_content_conflict");
            }
            if (bIdempotencyReplay) {
                result.m_eStatus = PublishBuildStatus::kReplayExisting;
                result.m_strReason = "idempotency_replay";
                result.m_jsReceipt = jsIdempotencyResponse.empty()
                                         ? makeResponseReceipt(request,
                                                               optExisting->m_u64Revision)
                                         : jsIdempotencyResponse;
                return result;
            }
            result.m_eStatus = PublishBuildStatus::kAlreadyReceived;
            result.m_strReason = "report_already_received";
            result.m_jsReceipt = makeResponseReceipt(request, optExisting->m_u64Revision);
            return result;
        }
    } catch (const std::exception &) {
        return reject(PublishBuildStatus::kStorageFailure, "report_read_failed");
    }

    // 4) fence：新报告只允许在 gate 启用后发布。
    if (!request.m_bGateEnabled) {
        return reject(PublishBuildStatus::kGateDisabled, "report_blob_gate_disabled");
    }

    // 5) 精确 stage 行：缺失即无所有权；损坏/身份不符 fail closed。
    std::optional<std::string> optStage;
    try {
        optStage = meta.getGeneric(MetaState::cfMeta(),
                                   ownership::stageKey(request.m_identity.m_strBlobId));
    } catch (const std::exception &) {
        return reject(PublishBuildStatus::kStorageFailure, "stage_read_failed");
    }
    if (!optStage.has_value()) {
        if (bIdempotencyReplay) {
            // 幂等回执存在但报告与 stage 都不存在：自相矛盾，不复活、不写。
            return reject(PublishBuildStatus::kStateAmbiguous, "idempotency_without_report");
        }
        return reject(PublishBuildStatus::kStageMissing, "stage_missing");
    }
    std::string strReason;
    const std::optional<ownership::StageRecord> optDecodedStage =
        ownership::decodeStageRecord(*optStage, &strReason);
    if (!optDecodedStage.has_value()) {
        return reject(PublishBuildStatus::kStageCorrupt,
                      strReason.empty() ? "stage_record_corrupt" : strReason);
    }
    const ownership::StageRecord &stage = *optDecodedStage;
    if (!ownership::sameStageIdentity(stage.m_identity, request.m_identity)) {
        return reject(PublishBuildStatus::kStageConflict, "stage_identity_conflict");
    }
    if (bIdempotencyReplay) {
        // 幂等回执存在但 stage 仍在：上一次发布未完成，不能用旧回执冒充本次完成。
        return reject(PublishBuildStatus::kStateAmbiguous, "idempotency_with_pending_stage");
    }

    // 6) 调用方文件证明必须精确绑定 stage 冻结块与预约代际，不能是“最新 chunk”。
    if (fileBlock.m_u64Reservation != stage.m_block.m_u64Reservation ||
        fileBlock.m_strChunkId != stage.m_block.m_strChunkId ||
        fileBlock.m_u64Length != stage.m_block.m_u64Length ||
        fileBlock.m_vTargetReplicas != stage.m_block.m_vTargetReplicas) {
        return reject(PublishBuildStatus::kFileEvidenceMismatch,
                      "file_evidence_not_stage_exact");
    }
    {
        const std::vector<std::string> &vVerified =
            request.m_fileEvidence.m_vDurablyVerifiedReplicas;
        for (const std::string &strReplica : vVerified) {
            if (std::find(stage.m_block.m_vTargetReplicas.begin(),
                          stage.m_block.m_vTargetReplicas.end(),
                          strReplica) == stage.m_block.m_vTargetReplicas.end()) {
                return reject(PublishBuildStatus::kFileEvidenceMismatch,
                              "durable_replica_not_in_stage_targets");
            }
        }
        const std::size_t nRequired =
            std::min<std::size_t>(static_cast<std::size_t>(kMinDurableReplicas),
                                  stage.m_block.m_vTargetReplicas.size());
        if (vVerified.size() < nRequired) {
            return reject(PublishBuildStatus::kFileEvidenceUnverified,
                          "durable_quorum_not_met");
        }
    }

    const std::string &strProjectId = stage.m_identity.m_strProjectId;
    const std::string &strBlobId = stage.m_identity.m_strBlobId;
    const std::string &strChunkId = stage.m_block.m_strChunkId;

    // 7) 权威 hold：必须存在且与 stage 六项、块、代际、stage epoch、目标副本完全一致。
    std::optional<std::string> optHold;
    try {
        optHold = meta.getGeneric(MetaState::cfMeta(), keyObjectChunk(strBlobId, 0));
    } catch (const std::exception &) {
        return reject(PublishBuildStatus::kStorageFailure, "hold_read_failed");
    }
    if (!optHold.has_value()) {
        return reject(PublishBuildStatus::kHoldMissing, "hold_missing");
    }
    std::string strHoldReason;
    const std::optional<HoldRecord> optHoldRecord =
        decodeHoldRecord(*optHold, strHoldReason);
    if (!optHoldRecord.has_value()) {
        return reject(PublishBuildStatus::kHoldCorrupt,
                      strHoldReason.empty() ? "hold_corrupt" : strHoldReason);
    }
    const HoldRecord &hold = *optHoldRecord;
    if (hold.m_u32Index != stage.m_block.m_u32Index ||
        hold.m_strChunkId != strChunkId ||
        hold.m_u64Length != stage.m_block.m_u64Length ||
        hold.m_u64Generation != stage.m_block.m_u64Reservation ||
        hold.m_u64StageEpoch != stage.m_identity.m_u64Generation ||
        hold.m_vTargetReplicas != stage.m_block.m_vTargetReplicas) {
        return reject(PublishBuildStatus::kHoldConflict, "hold_not_stage_exact");
    }

    // 8) chunkgen：只认 stage 预约的精确代际；max_gc 已越过即该代可能已被回收。
    std::optional<std::string> optGeneration;
    try {
        optGeneration =
            meta.getGeneric(MetaState::cfChunks(), MetaState::keyChunkGeneration(strChunkId));
    } catch (const std::exception &) {
        return reject(PublishBuildStatus::kStorageFailure, "chunk_generation_read_failed");
    }
    if (!optGeneration.has_value()) {
        return reject(PublishBuildStatus::kChunkGenerationMissing, "chunk_generation_missing");
    }
    std::string strGenerationReason;
    const std::optional<ChunkGenerationRecord> optGenerationRecord =
        decodeChunkGenerationRecord(*optGeneration, strGenerationReason);
    if (!optGenerationRecord.has_value()) {
        return reject(PublishBuildStatus::kChunkGenerationCorrupt,
                      strGenerationReason.empty() ? "chunk_generation_corrupt"
                                                  : strGenerationReason);
    }
    if (optGenerationRecord->m_u64Generation != stage.m_block.m_u64Reservation ||
        optGenerationRecord->m_u64MaxGc >= stage.m_block.m_u64Reservation) {
        return reject(PublishBuildStatus::kChunkGenerationConflict,
                      "chunk_generation_not_stage_reservation");
    }

    // 9) 块记录：必须已 COMMITTED，且内容身份/长度/目标副本与 stage 一致。
    std::optional<std::string> optChunk;
    try {
        optChunk = meta.getGeneric(MetaState::cfChunks(), keyChunk(strChunkId));
    } catch (const std::exception &) {
        return reject(PublishBuildStatus::kStorageFailure, "chunk_record_read_failed");
    }
    if (!optChunk.has_value()) {
        return reject(PublishBuildStatus::kChunkRecordMissing, "chunk_record_missing");
    }
    const std::optional<ChunkRecord> optChunkRecord = metastate_detail::decodeChunk(*optChunk);
    if (!optChunkRecord.has_value()) {
        return reject(PublishBuildStatus::kChunkRecordCorrupt, "chunk_record_corrupt");
    }
    const ChunkRecord &chunk = *optChunkRecord;
    // 精确 replicated generation：chunk record 的 generation 必须就是 stage reservation。
    // 不接受更新代际；通用 putChunkAllocatingGeneration 会把 stage 已推进的水位再 +1，因此
    // 集成时必须使用能保留 reservation 的 stage 专用块提交路径，而不是依赖通用辅助函数。
    std::size_t nRequiredReplicas = 0;
    if (chunk.m_strChunkId != strChunkId ||
        chunk.m_u64Length != stage.m_block.m_u64Length ||
        chunk.m_strSha256 != strChunkId ||
        chunk.m_u64Generation != stage.m_block.m_u64Reservation ||
        !canonicalDurableSubset(chunk.m_vReplicaNodes,
                                stage.m_block.m_vTargetReplicas,
                                nRequiredReplicas)) {
        return reject(PublishBuildStatus::kChunkRecordConflict,
                      chunk.m_u64Generation == stage.m_block.m_u64Reservation
                          ? "chunk_record_not_stage_exact"
                          : "chunk_record_generation_not_exact");
    }
    std::vector<std::string> vProofReplicas =
        request.m_fileEvidence.m_vDurablyVerifiedReplicas;
    std::sort(vProofReplicas.begin(), vProofReplicas.end());
    if (vProofReplicas != chunk.m_vReplicaNodes) {
        return reject(PublishBuildStatus::kFileEvidenceMismatch,
                      "durable_replicas_not_chunk_record");
    }
    if (chunk.m_eState != ChunkState::kCommitted) {
        return reject(PublishBuildStatus::kChunkStateNotCommitted, "chunk_not_committed");
    }

    // 10) 发布前置碰撞：报告不存在时，通用对象/blob owner/typed owner 都不得占用该 ID。
    try {
        if (meta.getGeneric(MetaState::cfMeta(), keyObject(strBlobId)).has_value()) {
            return reject(PublishBuildStatus::kObjectCollision, "object_exists");
        }
        if (meta.getGeneric(MetaState::cfMeta(), MetaState::keyBlobOwner(strBlobId))
                .has_value()) {
            return reject(PublishBuildStatus::kOwnerCollision, "blob_owner_exists");
        }
        if (meta.getGeneric(MetaState::cfMeta(), ownership::ownerKey(strBlobId))
                .has_value()) {
            return reject(PublishBuildStatus::kOwnerCollision, "report_owner_exists");
        }
    } catch (const std::exception &) {
        return reject(PublishBuildStatus::kStorageFailure, "collision_read_failed");
    }

    // 11) 精确 staging 计数/字节：stage 行已存在，计数缺失或不足即损坏，不能猜 0。
    ownership::StagingUsage staging;
    bool bStagingReadFailed = false;
    if (!readStagingUsage(meta, strProjectId, staging, strReason, &bStagingReadFailed)) {
        return reject(bStagingReadFailed ? PublishBuildStatus::kStorageFailure
                                         : PublishBuildStatus::kStagingCounterCorrupt,
                      strReason.empty() ? "staging_counter_corrupt" : strReason);
    }
    if (staging.m_u64Count == 0 || staging.m_u64Bytes < stage.m_identity.m_u64SizeBytes) {
        return reject(PublishBuildStatus::kStagingCounterCorrupt,
                      "staging_counter_underflow");
    }

    // 12) 精确 report 配额：损坏 fail closed；触顶拒绝；同批 reports+1。
    Json jsQuota;
    bool bQuotaReadFailed = false;
    if (!readQuota(meta, strProjectId, jsQuota, strReason, &bQuotaReadFailed)) {
        return reject(bQuotaReadFailed ? PublishBuildStatus::kStorageFailure
                                       : PublishBuildStatus::kQuotaCorrupt,
                      strReason.empty() ? "quota_corrupt" : strReason);
    }
    const uint64_t u64Reports = jsQuota.value("reports", uint64_t{0});
    if (u64Reports >= kMaxReportsPerProject) {
        return reject(PublishBuildStatus::kReportQuotaExceeded, "report_quota_exceeded");
    }
    jsQuota["reports"] = u64Reports + 1;

    // 13) 可选反向索引：启用时同批安装；已有同键值必须与本次完全一致，否则冲突。
    bool bIndexEnabled = false;
    std::optional<std::string> optChunkRef;
    try {
        bIndexEnabled = meta.chunkRefIndexWriteEnabled();
        optChunkRef = meta.getGeneric(
            MetaState::cfChunkRefs(), keyChunkRefObject(strChunkId, strBlobId, 0));
    } catch (const std::exception &) {
        return reject(PublishBuildStatus::kStorageFailure, "chunkref_read_failed");
    }
    const std::string strChunkRefValue = metastate_detail::chunkRefObjectValue(strBlobId, 0);
    if (optChunkRef.has_value() && *optChunkRef != strChunkRefValue) {
        return reject(PublishBuildStatus::kChunkRefCollision, "chunkref_value_conflict");
    }

    // 14) 组装同一批写入；任何编码失败都整批不返回。
    const ownership::BlockHold finalBlock = stage.m_block;
    ObjectRecord object;
    object.m_strObjectId = strBlobId;
    object.m_strTenant = strProjectId;
    object.m_u64Size = stage.m_identity.m_u64SizeBytes;
    object.m_u32ChunkCount = 1;
    object.m_u64Version = 1;
    object.m_eState = ObjectState::kCommitted;
    object.i64CreatedAtMs = request.m_i64CreatedAtMs;
    object.m_u64CommitIndex = request.m_u64ApplyIndex;
    object.m_strSha256 = strChunkId;
    object.m_vChunks.push_back(
        ChunkRef{stage.m_block.m_u32Index, strChunkId, stage.m_block.m_u64Length});

    // 固定 HELD 保护形状：普通 durability、adopted=false、精确 hold/chunkgen 都不构成
    // owned-fresh 证明；本层不接收该证明，也不推导 gc_eligible。
    ownership::OwnerRecord owner;
    owner.m_strProjectId = strProjectId;
    owner.m_strOwnerId = stage.m_identity.m_strQueryId;
    owner.m_strBlobId = strBlobId;
    owner.m_strReportSha256 = stage.m_identity.m_strReportSha256;
    owner.m_u64SizeBytes = stage.m_identity.m_u64SizeBytes;
    owner.m_u64Generation = stage.m_identity.m_u64Generation;
    owner.m_strState = ownership::kOwnerStateHeld;
    owner.m_bAdopted = false;
    owner.m_bGcEligible = false;
    owner.m_u64PurgedRevision = 0;
    const std::string strOwnerRaw = ownership::encodeOwnerRecord(owner);
    if (strOwnerRaw.empty()) {
        return reject(PublishBuildStatus::kInternalError, "owner_encode_failed");
    }

    const Json jsV2Receipt = makeV2Receipt(request);
    const Json jsResponse = makeResponseReceipt(request, 1);

    ownership::StagingUsage nextStaging;
    nextStaging.m_u64Count = staging.m_u64Count - 1;
    nextStaging.m_u64Bytes = staging.m_u64Bytes - stage.m_identity.m_u64SizeBytes;

    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), keyObject(strBlobId),
                                        metastate_detail::encodeObject(object)));
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), keyObjectChunk(strBlobId, 0),
                                        encodeHold(finalBlock, stage.m_identity.m_u64Generation)));
    if (bIndexEnabled) {
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfChunkRefs(), keyChunkRefObject(strChunkId, strBlobId, 0),
            strChunkRefValue));
    }
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(),
        reportRecordKey(strProjectId, stage.m_identity.m_strQueryId), dumpJson(jsV2Receipt)));
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), ownership::ownerKey(strBlobId),
                                        strOwnerRaw));
    vWrites.push_back(
        MetaState::rawPut(MetaState::cfMeta(), quotaKey(strProjectId), dumpJson(jsQuota)));
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), ownership::stagingKey(strProjectId),
                                        encodeStagingUsage(nextStaging)));
    vWrites.push_back(
        MetaState::rawDelete(MetaState::cfMeta(), ownership::stageKey(strBlobId)));
    if (request.m_idempotency.present()) {
        const PublishIdempotency &idempotency = request.m_idempotency;
        const Json jsCommand = {
            {"idempotency_tenant", idempotency.m_strTenant},
            {"idempotency_key", idempotency.m_strKey},
            {"idempotency_fingerprint", idempotency.m_strFingerprint},
            {"idempotency_status", idempotency.m_u64Status},
            {"idempotency_created_at_ms", idempotency.m_i64CreatedAtMs}};
        appendIdempotencyWrite(vWrites, jsCommand, dumpJson(jsResponse));
    }
    for (const MetaState::RawWrite &write : vWrites) {
        if (!isAllowedPublishWrite(write, request, bIndexEnabled)) {
            return reject(PublishBuildStatus::kInternalError, "unexpected_publish_write");
        }
    }

    result.m_eStatus = PublishBuildStatus::kReady;
    result.m_strReason = "publish_ready";
    result.m_vWrites = std::move(vWrites);
    result.m_jsReceipt = jsResponse;
    return result;
}

}  // namespace sp::engine::lineage_report_publish
