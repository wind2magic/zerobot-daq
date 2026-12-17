#pragma once

/**
 * @file lineage_report_ownership.h
 * @brief 血缘报告 Blob 的 typed stage / owner 记录与纯不变量。
 *
 * 本文件只定义新保护契约的持久值形状与判定：不接状态机、不写键、不读时钟或本地配置，
 * 也不代表任何删除授权。接入 apply 由后续切片完成。
 *
 * 关键边界：
 *   - 报告 blob、project_id、query_id、owner_id 只接受现有 checked 32 位小写十六进制；
 *     不支持
 *     `report-` 前缀。独占性由 durable typed stage 证明，不由 ID 形状推断。
 *   - stage 身份只绑定 project / query / blob / report_sha256 / size / stage generation；
 *     单块 hold 不属于身份，也不得用来反推上述六项。
 *   - 首版只支持一个非空块：index=0、length=报告正文字节数。块内容摘要与报告逻辑摘要
 *     分开保存；两者相等与否由实际生产者决定，本文件不以相等推断来源或新预约。
 *   - owner 只有 HELD / PURGED。adopted owner 始终 gc_eligible=false，可从 HELD 进入
 *     PURGED 逻辑墓碑并永久保留字节；owner 形状不是删除授权。
 *   - 记录输入有上界；字段集合、类型、数值范围与组合不变量任一不符即拒绝。
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "common/crypto.h"
#include "common/jsonutil.h"
#include "common/pathcheck.h"
#include "engine/keycodec.h"

namespace sp::engine::lineage_report_ownership {

inline constexpr char kStageKeyPrefix[] = "lineage/report-stage/";
inline constexpr char kOwnerKeyPrefix[] = "lineage/report-owner/";
inline constexpr char kStagingKeyPrefix[] = "lineage/report-staging/";

inline constexpr uint64_t kStageSchemaVersion = 1;
inline constexpr uint64_t kOwnerSchemaVersion = 1;

/** @brief 现有 16MiB 报告预算。 */
inline constexpr uint64_t kReportMaxBytes = 16ULL << 20;
/** @brief 每项目 staging 条数 / 字节数上限。 */
inline constexpr uint64_t kStagingMaxCountPerProject = 64;
inline constexpr uint64_t kStagingMaxBytesPerProject = 256ULL << 20;

inline constexpr std::size_t kProjectIdBytes = 32;
inline constexpr std::size_t kMaxReplicaIdBytes = 128;
inline constexpr std::size_t kMaxReplicasPerBlock = 16;
/** @brief 原始记录字节上限；超限不解析。 */
inline constexpr std::size_t kMaxStageRecordBytes = 64ULL << 10;
inline constexpr std::size_t kMaxOwnerRecordBytes = 16ULL << 10;

inline constexpr char kStageStateStaged[] = "STAGED";
inline constexpr char kOwnerKindReport[] = "report";
inline constexpr char kOwnerStateHeld[] = "HELD";
inline constexpr char kOwnerStatePurged[] = "PURGED";
inline constexpr char kOwnerStateRetiring[] = "RETIRING";
inline constexpr char kOwnerStateRetired[] = "RETIRED";

inline std::string stageKey(const std::string &strBlobId) {
    return std::string(kStageKeyPrefix) + encodeSegment(strBlobId);
}

inline std::string ownerKey(const std::string &strBlobId) {
    return std::string(kOwnerKeyPrefix) + encodeSegment(strBlobId);
}

inline std::string stagingKey(const std::string &strProjectId) {
    return std::string(kStagingKeyPrefix) + encodeSegment(strProjectId);
}

namespace detail {

/** @brief 32 位小写十六进制；64 位摘要直接使用现有 sp::isHexSha256。 */
inline bool isHex32(const std::string &strText) {
    if (strText.size() != 32) {
        return false;
    }
    return std::all_of(strText.begin(), strText.end(), [](char cChar) {
        return (cChar >= '0' && cChar <= '9') || (cChar >= 'a' && cChar <= 'f');
    });
}

/** @brief 非空、有界、合法 UTF-8、无 ASCII 控制字符的文本。 */
inline bool isBoundedText(const std::string &strText, std::size_t nMaxBytes) {
    if (strText.empty() || strText.size() > nMaxBytes || !isValidUtf8(strText)) {
        return false;
    }
    for (const unsigned char byByte : strText) {
        if (byByte < 0x20 || byByte == 0x7f) {
            return false;
        }
    }
    return true;
}

inline bool fail(std::string *pstrReason, const char *szReason) {
    if (pstrReason != nullptr) {
        *pstrReason = szReason;
    }
    return false;
}

inline std::nullopt_t failOptional(std::string *pstrReason, const char *szReason) {
    if (pstrReason != nullptr) {
        *pstrReason = szReason;
    }
    return std::nullopt;
}

inline bool requireBoolField(const Json &jsObject, const char *szKey) {
    const auto iterField = jsObject.find(szKey);
    if (iterField == jsObject.end() || !iterField->is_boolean()) {
        throw std::runtime_error(std::string("字段必须是布尔: ") + szKey);
    }
    return iterField->get<bool>();
}

inline std::vector<std::string> requireStringArray(const Json &jsObject, const char *szKey,
                                                   std::size_t nMaxItems,
                                                   std::size_t nMaxItemBytes) {
    const auto iterField = jsObject.find(szKey);
    if (iterField == jsObject.end() || !iterField->is_array() ||
        iterField->size() > nMaxItems) {
        throw std::runtime_error(std::string("字段必须是有界字符串数组: ") + szKey);
    }
    std::vector<std::string> vOut;
    vOut.reserve(iterField->size());
    for (const Json &jsItem : *iterField) {
        if (!jsItem.is_string()) {
            throw std::runtime_error(std::string("数组元素必须是字符串: ") + szKey);
        }
        const std::string strItem = jsItem.get<std::string>();
        if (strItem.size() > nMaxItemBytes || !isValidUtf8(strItem)) {
            throw std::runtime_error(std::string("数组元素越界: ") + szKey);
        }
        vOut.push_back(strItem);
    }
    return vOut;
}

}  // namespace detail

/** @brief 首版唯一的预写块 hold；内容是字节摘要，不是报告逻辑摘要。 */
struct BlockHold {
    uint32_t m_u32Index = 0;
    std::string m_strChunkId;       ///< 64hex，块字节内容摘要。
    uint64_t m_u64Length = 0;       ///< 必须等于报告正文字节数。
    uint64_t m_u64Reservation = 0;  ///< 写文件前分配、写入时复核的预约代际；> 0。
    std::vector<std::string> m_vTargetReplicas;
};

/** @brief stage 身份六项；布局、状态和副本不参与身份。 */
struct StageIdentity {
    std::string m_strProjectId;
    std::string m_strQueryId;      ///< 32hex。
    std::string m_strBlobId;       ///< 32hex；无 `report-` 前缀。
    std::string m_strReportSha256; ///< 64hex，报告逻辑摘要。
    uint64_t m_u64SizeBytes = 0;
    uint64_t m_u64Generation = 0;  ///< stage epoch；> 0。
};

/** @brief `lineage/report-stage/<seg(blob)>` 的严格值。 */
struct StageRecord {
    StageIdentity m_identity;
    std::string m_strState = kStageStateStaged;
    BlockHold m_block;
};

/** @brief `lineage/report-owner/<seg(blob)>` 的严格值。 */
struct OwnerRecord {
    std::string m_strProjectId;
    std::string m_strOwnerId;      ///< 精确等于 query_id（32hex）。
    std::string m_strBlobId;       ///< 32hex。
    std::string m_strReportSha256; ///< 64hex，报告逻辑摘要。
    uint64_t m_u64SizeBytes = 0;
    uint64_t m_u64Generation = 0;  ///< owner generation；publish 后不变。
    std::string m_strState = kOwnerStateHeld;
    bool m_bAdopted = false;
    bool m_bGcEligible = false;
    uint64_t m_u64PurgedRevision = 0;
};

/** @brief 每项目 staging 计数；由同一提交边界的维护操作增减。 */
struct StagingUsage {
    uint64_t m_u64Count = 0;
    uint64_t m_u64Bytes = 0;
};

enum class StagingAdmission {
    kAdmitted,
    kReportTooLarge,
    kCountExceeded,
    kBytesExceeded,
};

/** @brief 校验 stage 身份、单块布局与状态；不比较两个摘要。 */
inline bool validateStageRecord(const StageRecord &record, std::string *pstrReason = nullptr) {
    const StageIdentity &identity = record.m_identity;
    if (!detail::isHex32(identity.m_strProjectId)) {
        return detail::fail(pstrReason, "stage_project_invalid");
    }
    if (!detail::isHex32(identity.m_strQueryId)) {
        return detail::fail(pstrReason, "stage_query_id_invalid");
    }
    if (!detail::isHex32(identity.m_strBlobId)) {
        return detail::fail(pstrReason, "stage_blob_id_invalid");
    }
    if (!isHexSha256(identity.m_strReportSha256)) {
        return detail::fail(pstrReason, "stage_report_sha256_invalid");
    }
    if (identity.m_u64SizeBytes == 0 || identity.m_u64SizeBytes > kReportMaxBytes) {
        return detail::fail(pstrReason, "stage_size_invalid");
    }
    if (identity.m_u64Generation == 0) {
        return detail::fail(pstrReason, "stage_generation_invalid");
    }
    if (record.m_strState != kStageStateStaged) {
        return detail::fail(pstrReason, "stage_state_invalid");
    }

    const BlockHold &block = record.m_block;
    if (block.m_u32Index != 0) {
        return detail::fail(pstrReason, "block_index_invalid");
    }
    if (!isHexSha256(block.m_strChunkId)) {
        return detail::fail(pstrReason, "block_chunk_id_invalid");
    }
    if (block.m_u64Length != identity.m_u64SizeBytes) {
        return detail::fail(pstrReason, "block_length_mismatch");
    }
    if (block.m_u64Reservation == 0) {
        return detail::fail(pstrReason, "block_reservation_invalid");
    }
    if (block.m_vTargetReplicas.empty()) {
        return detail::fail(pstrReason, "block_replicas_empty");
    }
    if (block.m_vTargetReplicas.size() > kMaxReplicasPerBlock) {
        return detail::fail(pstrReason, "block_replicas_too_many");
    }
    for (std::size_t nIndex = 0; nIndex < block.m_vTargetReplicas.size(); ++nIndex) {
        const std::string &strReplica = block.m_vTargetReplicas[nIndex];
        if (!detail::isBoundedText(strReplica, kMaxReplicaIdBytes)) {
            return detail::fail(pstrReason, "block_replica_invalid");
        }
        if (std::find(block.m_vTargetReplicas.begin(),
                      block.m_vTargetReplicas.begin() +
                          static_cast<std::ptrdiff_t>(nIndex),
                      strReplica) != block.m_vTargetReplicas.begin() +
                                         static_cast<std::ptrdiff_t>(nIndex)) {
            return detail::fail(pstrReason, "block_replica_duplicate");
        }
    }
    return true;
}

/** @brief 校验 owner 形状与状态迁移；不核墓碑、对象记录或 GC 证明。 */
inline bool validateOwnerRecord(const OwnerRecord &record, std::string *pstrReason = nullptr) {
    if (!detail::isHex32(record.m_strProjectId)) {
        return detail::fail(pstrReason, "owner_project_invalid");
    }
    if (!detail::isHex32(record.m_strOwnerId)) {
        return detail::fail(pstrReason, "owner_owner_id_invalid");
    }
    if (!detail::isHex32(record.m_strBlobId)) {
        return detail::fail(pstrReason, "owner_blob_id_invalid");
    }
    if (!isHexSha256(record.m_strReportSha256)) {
        return detail::fail(pstrReason, "owner_report_sha256_invalid");
    }
    if (record.m_u64SizeBytes == 0 || record.m_u64SizeBytes > kReportMaxBytes) {
        return detail::fail(pstrReason, "owner_size_invalid");
    }
    if (record.m_u64Generation == 0) {
        return detail::fail(pstrReason, "owner_generation_invalid");
    }
    const bool bHeld = record.m_strState == kOwnerStateHeld;
    const bool bPurged = record.m_strState == kOwnerStatePurged;
    const bool bRetiring = record.m_strState == kOwnerStateRetiring;
    const bool bRetired = record.m_strState == kOwnerStateRetired;
    if (!bHeld && !bPurged && !bRetiring && !bRetired) {
        return detail::fail(pstrReason, "owner_state_invalid");
    }
    if (record.m_bAdopted && record.m_bGcEligible) {
        return detail::fail(pstrReason, "owner_adopted_not_protection_only");
    }
    if (record.m_bAdopted && (bRetiring || bRetired)) {
        return detail::fail(pstrReason, "owner_adopted_retire_state");
    }
    if (record.m_bGcEligible && (bHeld || record.m_bAdopted)) {
        return detail::fail(pstrReason, "owner_gc_eligible_shape_invalid");
    }
    if (bHeld && record.m_u64PurgedRevision != 0) {
        return detail::fail(pstrReason, "owner_held_has_purged_revision");
    }
    if (!bHeld && record.m_u64PurgedRevision == 0) {
        return detail::fail(pstrReason, "owner_purged_missing_revision");
    }
    if ((bRetiring || bRetired) && !record.m_bGcEligible) {
        return detail::fail(pstrReason, "owner_retire_not_gc_eligible");
    }
    return true;
}

inline bool sameStageIdentity(const StageIdentity &left, const StageIdentity &right) {
    return left.m_strProjectId == right.m_strProjectId &&
           left.m_strQueryId == right.m_strQueryId &&
           left.m_strBlobId == right.m_strBlobId &&
           left.m_strReportSha256 == right.m_strReportSha256 &&
           left.m_u64SizeBytes == right.m_u64SizeBytes &&
           left.m_u64Generation == right.m_u64Generation;
}

inline bool ownerMatchesStageIdentity(const OwnerRecord &owner, const StageIdentity &stage) {
    return owner.m_strProjectId == stage.m_strProjectId &&
           owner.m_strOwnerId == stage.m_strQueryId &&
           owner.m_strBlobId == stage.m_strBlobId &&
           owner.m_strReportSha256 == stage.m_strReportSha256 &&
           owner.m_u64SizeBytes == stage.m_u64SizeBytes &&
           owner.m_u64Generation == stage.m_u64Generation;
}

inline bool ownerMatchesPublishedStage(const OwnerRecord &owner, const StageIdentity &stage) {
    return owner.m_strState == kOwnerStateHeld && ownerMatchesStageIdentity(owner, stage);
}

/** @brief adopted 只保护：HELD 或 PURGED 都允许，但永远 gc_eligible=false。 */
inline bool isProtectionOnlyAdoptedOwner(const OwnerRecord &owner) {
    if (!owner.m_bAdopted || owner.m_bGcEligible) {
        return false;
    }
    if (owner.m_strState == kOwnerStateHeld) {
        return owner.m_u64PurgedRevision == 0;
    }
    if (owner.m_strState == kOwnerStatePurged) {
        return owner.m_u64PurgedRevision > 0;
    }
    return false;
}

/** @brief 只是 GC 候选形状，不是删除授权。 */
inline bool isGcCandidateShape(const OwnerRecord &owner) {
    if (owner.m_strState != kOwnerStatePurged || !owner.m_bGcEligible || owner.m_bAdopted ||
        owner.m_u64PurgedRevision == 0) {
        return false;
    }
    std::string strReason;
    return validateOwnerRecord(owner, &strReason);
}

/** @brief 纯 staging 准入判定；字节比较用减法避免 uint64 溢出。 */
inline StagingAdmission checkStagingAdmission(const StagingUsage &usage,
                                              uint64_t u64ReportBytes) {
    if (u64ReportBytes == 0 || u64ReportBytes > kReportMaxBytes) {
        return StagingAdmission::kReportTooLarge;
    }
    if (usage.m_u64Count >= kStagingMaxCountPerProject) {
        return StagingAdmission::kCountExceeded;
    }
    if (usage.m_u64Bytes > kStagingMaxBytesPerProject ||
        u64ReportBytes > kStagingMaxBytesPerProject - usage.m_u64Bytes) {
        return StagingAdmission::kBytesExceeded;
    }
    return StagingAdmission::kAdmitted;
}

/** @brief 编码 stage 记录；非法记录返回空串。 */
inline std::string encodeStageRecord(const StageRecord &record) {
    std::string strReason;
    if (!validateStageRecord(record, &strReason)) {
        return std::string();
    }
    const Json jsBlock = {{"index", record.m_block.m_u32Index},
                          {"chunk_id", record.m_block.m_strChunkId},
                          {"length", record.m_block.m_u64Length},
                          {"reservation", record.m_block.m_u64Reservation},
                          {"target_replicas", record.m_block.m_vTargetReplicas}};
    const Json jsRecord = {{"schema", kStageSchemaVersion},
                           {"project_id", record.m_identity.m_strProjectId},
                           {"query_id", record.m_identity.m_strQueryId},
                           {"blob_id", record.m_identity.m_strBlobId},
                           {"report_sha256", record.m_identity.m_strReportSha256},
                           {"size_bytes", record.m_identity.m_u64SizeBytes},
                           {"generation", record.m_identity.m_u64Generation},
                           {"state", record.m_strState},
                           {"block", jsBlock}};
    return dumpJson(jsRecord);
}

/** @brief 严格解码 stage 记录；任何形状/范围不符返回 nullopt。 */
inline std::optional<StageRecord> decodeStageRecord(std::string_view vRaw,
                                                    std::string *pstrReason = nullptr) {
    if (pstrReason != nullptr) {
        pstrReason->clear();
    }
    if (vRaw.size() > kMaxStageRecordBytes) {
        return detail::failOptional(pstrReason, "stage_record_too_large");
    }
    Json jsRecord;
    try {
        jsRecord = parseJsonStrict(vRaw, "血缘报告 stage 记录");
    } catch (const std::exception &) {
        return detail::failOptional(pstrReason, "stage_record_unparsable");
    }
    try {
        constexpr const char *kWhat = "血缘报告 stage 记录";
        const std::vector<std::string> vFields = {
            "schema", "project_id", "query_id", "blob_id", "report_sha256",
            "size_bytes", "generation", "state", "block"};
        checkFields(jsRecord, vFields, vFields, kWhat);
        if (requireUint64(jsRecord, "schema", kWhat) != kStageSchemaVersion) {
            return detail::failOptional(pstrReason, "stage_record_schema");
        }
        StageRecord record;
        record.m_identity.m_strProjectId =
            requireString(jsRecord, "project_id", kProjectIdBytes, kWhat);
        record.m_identity.m_strQueryId = requireString(jsRecord, "query_id", 32, kWhat);
        record.m_identity.m_strBlobId = requireString(jsRecord, "blob_id", 32, kWhat);
        record.m_identity.m_strReportSha256 =
            requireString(jsRecord, "report_sha256", 64, kWhat);
        record.m_identity.m_u64SizeBytes = requireUint64(jsRecord, "size_bytes", kWhat);
        record.m_identity.m_u64Generation = requireUint64(jsRecord, "generation", kWhat);
        record.m_strState = requireString(jsRecord, "state", 16, kWhat);

        const Json jsBlock = requireObject(jsRecord, "block", kWhat);
        const std::vector<std::string> vBlockFields = {
            "index", "chunk_id", "length", "reservation", "target_replicas"};
        checkFields(jsBlock, vBlockFields, vBlockFields, "血缘报告 stage block");
        const uint64_t u64Index = requireUint64(jsBlock, "index", "血缘报告 stage block");
        if (u64Index > std::numeric_limits<uint32_t>::max()) {
            return detail::failOptional(pstrReason, "stage_record_shape");
        }
        record.m_block.m_u32Index = static_cast<uint32_t>(u64Index);
        record.m_block.m_strChunkId =
            requireString(jsBlock, "chunk_id", 64, "血缘报告 stage block");
        record.m_block.m_u64Length =
            requireUint64(jsBlock, "length", "血缘报告 stage block");
        record.m_block.m_u64Reservation =
            requireUint64(jsBlock, "reservation", "血缘报告 stage block");
        record.m_block.m_vTargetReplicas =
            detail::requireStringArray(jsBlock, "target_replicas", kMaxReplicasPerBlock,
                                       kMaxReplicaIdBytes);
        if (!validateStageRecord(record, pstrReason)) {
            return std::nullopt;
        }
        return record;
    } catch (const std::exception &) {
        return detail::failOptional(pstrReason, "stage_record_shape");
    }
}

/** @brief 编码 owner 记录；非法记录返回空串。 */
inline std::string encodeOwnerRecord(const OwnerRecord &record) {
    std::string strReason;
    if (!validateOwnerRecord(record, &strReason)) {
        return std::string();
    }
    const Json jsRecord = {{"schema", kOwnerSchemaVersion},
                           {"owner_kind", kOwnerKindReport},
                           {"project_id", record.m_strProjectId},
                           {"owner_id", record.m_strOwnerId},
                           {"blob_id", record.m_strBlobId},
                           {"report_sha256", record.m_strReportSha256},
                           {"size_bytes", record.m_u64SizeBytes},
                           {"generation", record.m_u64Generation},
                           {"state", record.m_strState},
                           {"adopted", record.m_bAdopted},
                           {"gc_eligible", record.m_bGcEligible},
                           {"purged_revision", record.m_u64PurgedRevision}};
    return dumpJson(jsRecord);
}

/** @brief 严格解码 owner 记录；PURGED 的 purged_revision 必须存在且 > 0。 */
inline std::optional<OwnerRecord> decodeOwnerRecord(std::string_view vRaw,
                                                    std::string *pstrReason = nullptr) {
    if (pstrReason != nullptr) {
        pstrReason->clear();
    }
    if (vRaw.size() > kMaxOwnerRecordBytes) {
        return detail::failOptional(pstrReason, "owner_record_too_large");
    }
    Json jsRecord;
    try {
        jsRecord = parseJsonStrict(vRaw, "血缘报告 owner 记录");
    } catch (const std::exception &) {
        return detail::failOptional(pstrReason, "owner_record_unparsable");
    }
    try {
        constexpr const char *kWhat = "血缘报告 owner 记录";
        const std::vector<std::string> vFields = {
            "schema", "owner_kind", "project_id", "owner_id", "blob_id",
            "report_sha256", "size_bytes", "generation", "state", "adopted",
            "gc_eligible", "purged_revision"};
        checkFields(jsRecord, vFields, vFields, kWhat);
        if (requireUint64(jsRecord, "schema", kWhat) != kOwnerSchemaVersion) {
            return detail::failOptional(pstrReason, "owner_record_schema");
        }
        if (requireString(jsRecord, "owner_kind", 16, kWhat) != kOwnerKindReport) {
            return detail::failOptional(pstrReason, "owner_record_kind_invalid");
        }
        OwnerRecord record;
        record.m_strProjectId = requireString(jsRecord, "project_id", kProjectIdBytes, kWhat);
        record.m_strOwnerId = requireString(jsRecord, "owner_id", 32, kWhat);
        record.m_strBlobId = requireString(jsRecord, "blob_id", 32, kWhat);
        record.m_strReportSha256 = requireString(jsRecord, "report_sha256", 64, kWhat);
        record.m_u64SizeBytes = requireUint64(jsRecord, "size_bytes", kWhat);
        record.m_u64Generation = requireUint64(jsRecord, "generation", kWhat);
        record.m_strState = requireString(jsRecord, "state", 16, kWhat);
        record.m_bAdopted = detail::requireBoolField(jsRecord, "adopted");
        record.m_bGcEligible = detail::requireBoolField(jsRecord, "gc_eligible");
        record.m_u64PurgedRevision = requireUint64(jsRecord, "purged_revision", kWhat);
        if (!validateOwnerRecord(record, pstrReason)) {
            return std::nullopt;
        }
        return record;
    } catch (const std::exception &) {
        return detail::failOptional(pstrReason, "owner_record_shape");
    }
}

}  // namespace sp::engine::lineage_report_ownership
