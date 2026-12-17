/**
 * @file lineage_projection.cpp
 * @brief 血缘代级读取投影的键构造、可见性过滤、有界分页与活写镜像。
 *
 * 只返回 `MetaState::RawWrite`，不落盘；读取全部经调用方的同一
 * `MetaStateReadSnapshot`。任何失败都必须保持写集为空。
 */

#include "engine/lineage_projection.h"

#include <cstddef>
#include <cstdint>
#include <exception>
#include <initializer_list>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/crypto.h"
#include "common/jsonutil.h"
#include "engine/keycodec.h"

namespace sp::engine::lineage_projection {
namespace {

constexpr std::size_t kRowIdHexLength = 32;

bool isLowerHexRowId(std::string_view vText) {
    if (vText.size() != kRowIdHexLength) {
        return false;
    }
    for (char chValue : vText) {
        const bool bDigit = chValue >= '0' && chValue <= '9';
        const bool bLower = chValue >= 'a' && chValue <= 'f';
        if (!bDigit && !bLower) {
            return false;
        }
    }
    return true;
}

bool isNonEmptyId(const std::string &strValue) { return !strValue.empty(); }

bool readString(const Json &jsObject, const char *szKey, std::string &strOut) {
    const auto iter = jsObject.find(szKey);
    if (iter == jsObject.end() || !iter->is_string()) {
        return false;
    }
    strOut = iter->get<std::string>();
    return true;
}

bool readU64(const Json &jsObject, const char *szKey, std::uint64_t &u64Out) {
    const auto iter = jsObject.find(szKey);
    if (iter == jsObject.end()) {
        return false;
    }
    if (iter->is_number_unsigned()) {
        u64Out = iter->get<std::uint64_t>();
        return true;
    }
    if (iter->is_number_integer()) {
        const std::int64_t i64Value = iter->get<std::int64_t>();
        if (i64Value < 0) {
            return false;
        }
        u64Out = static_cast<std::uint64_t>(i64Value);
        return true;
    }
    return false;
}

bool hasExactKeys(const Json &jsObject, std::initializer_list<const char *> vAllowed) {
    if (!jsObject.is_object() || jsObject.size() != vAllowed.size()) {
        return false;
    }
    for (const auto &item : jsObject.items()) {
        bool bFound = false;
        for (const char *szKey : vAllowed) {
            if (item.key() == szKey) {
                bFound = true;
                break;
            }
        }
        if (!bFound) {
            return false;
        }
    }
    return true;
}

std::string canonicalFamilyPrefix(const std::string &strProjectId,
                                  ProjectionRowFamily eFamily) {
    const char *szFamily = eFamily == ProjectionRowFamily::kEntity ? "lineage/entity/"
                                                                  : "lineage/edge/";
    return std::string(szFamily) + encodeSegment(strProjectId) + "/";
}

std::string projectionProjectPrefix(const std::string &strProjectId) {
    if (!isNonEmptyId(strProjectId)) {
        return std::string();
    }
    return std::string(kLineageProjectionNamespace) + encodeSegment(strProjectId) + "/";
}

std::string projectionGenerationPrefix(const std::string &strProjectId,
                                       std::uint64_t u64Generation) {
    const std::string strProjectPrefix = projectionProjectPrefix(strProjectId);
    if (strProjectPrefix.empty() || u64Generation == 0) {
        return std::string();
    }
    return strProjectPrefix + "generation/" + encodeUint64(u64Generation) + "/";
}

std::string projectionRowKey(const std::string &strProjectId, std::uint64_t u64Generation,
                             ProjectionRowFamily eFamily, const std::string &strRowId) {
    const std::string strGenerationPrefix =
        projectionGenerationPrefix(strProjectId, u64Generation);
    const char *szFamily = eFamily == ProjectionRowFamily::kEntity ? "entity/" : "edge/";
    if (strGenerationPrefix.empty() || strRowId.empty()) {
        return std::string();
    }
    return strGenerationPrefix + szFamily + encodeSegment(strRowId);
}

std::string projectionSelectorKey(const std::string &strProjectId) {
    const std::string strProjectPrefix = projectionProjectPrefix(strProjectId);
    if (strProjectPrefix.empty()) {
        return std::string();
    }
    return strProjectPrefix + "selector";
}

std::string projectionRetireKey(const std::string &strProjectId) {
    if (!isNonEmptyId(strProjectId)) {
        return std::string();
    }
    return std::string(kLineageProjectionRetireNamespace) + encodeSegment(strProjectId);
}

std::string projectionJobKey(const std::string &strProjectId, const std::string &strJobId) {
    if (!isNonEmptyId(strProjectId) || !isNonEmptyId(strJobId)) {
        return std::string();
    }
    return std::string(kLineageProjectionJobNamespace) + encodeSegment(strProjectId) + "/" +
           encodeSegment(strJobId);
}

bool parseCanonicalRowKey(const std::string &strProjectId, const std::string &strKey,
                          ProjectionRowFamily &eFamily, std::string &strRowId,
                          std::string &strMessage) {
    for (const ProjectionRowFamily eCandidate :
         {ProjectionRowFamily::kEntity, ProjectionRowFamily::kEdge}) {
        const std::string strPrefix = canonicalFamilyPrefix(strProjectId, eCandidate);
        if (strKey.size() <= strPrefix.size() ||
            strKey.compare(0, strPrefix.size(), strPrefix) != 0) {
            continue;
        }
        const std::string strSuffix = strKey.substr(strPrefix.size());
        if (!isLowerHexRowId(strSuffix)) {
            strMessage = "canonical 行 id 不是 32 位小写十六进制";
            return false;
        }
        eFamily = eCandidate;
        strRowId = strSuffix;
        return true;
    }
    strMessage = "canonical 行键不属于本项目的实体/边族";
    return false;
}

bool validateCanonicalCursor(const std::string &strProjectId,
                             const ProjectionCursor &cursor, std::string &strMessage) {
    if (cursor.m_eFamily != ProjectionRowFamily::kEntity &&
        cursor.m_eFamily != ProjectionRowFamily::kEdge) {
        strMessage = "投影游标行族非法";
        return false;
    }
    if (cursor.m_strAfterCanonicalKey.empty()) {
        return true;
    }
    ProjectionRowFamily eKeyFamily = ProjectionRowFamily::kEntity;
    std::string strRowId;
    if (!parseCanonicalRowKey(strProjectId, cursor.m_strAfterCanonicalKey, eKeyFamily,
                              strRowId, strMessage)) {
        strMessage = "投影游标键非法：" + strMessage;
        return false;
    }
    if (eKeyFamily != cursor.m_eFamily) {
        strMessage = "投影游标行族与键不一致";
        return false;
    }
    return true;
}

/**
 * @brief 校验 canonical 行正文并取出可见性代号。
 *
 * 缺失 generation 按 1；存在时必须是正整数。实体/边身份字段必须与键一致，schema_version
 * 若存在必须为 1。这里只解析校验，绝不重编码或裁剪历史/闭合区间。
 */
bool parseCanonicalRowValue(ProjectionRowFamily eFamily, const std::string &strRowId,
                            const std::string &strValue, std::uint64_t &u64Generation,
                            std::string &strMessage) {
    Json jsRow;
    try {
        jsRow = parseJsonStrict(strValue, "lineage canonical row");
    } catch (const std::exception &) {
        strMessage = "canonical 行正文不是合法 JSON";
        return false;
    }
    if (!jsRow.is_object()) {
        strMessage = "canonical 行正文必须是对象";
        return false;
    }
    if (jsRow.contains("schema_version")) {
        std::uint64_t u64Schema = 0;
        if (!readU64(jsRow, "schema_version", u64Schema) ||
            u64Schema != kLineageProjectionSchemaVersion) {
            strMessage = "canonical 行 schema_version 不支持";
            return false;
        }
    }
    const char *szIdField =
        eFamily == ProjectionRowFamily::kEntity ? "node_id" : "relation_id";
    std::string strValueId;
    if (!readString(jsRow, szIdField, strValueId) || strValueId != strRowId) {
        strMessage = "canonical 行正文身份与键不一致";
        return false;
    }
    if (!jsRow.contains("generation")) {
        u64Generation = kLineageProjectionDefaultRowGeneration;
        return true;
    }
    if (!readU64(jsRow, "generation", u64Generation) || u64Generation == 0) {
        strMessage = "canonical 行 generation 必须是正整数";
        return false;
    }
    return true;
}

std::string encodeProjectionCursor(const ProjectionCursor &cursor) {
    const char *szFamily =
        cursor.m_eFamily == ProjectionRowFamily::kEntity ? "entity" : "edge";
    return canonicalJson({{"schema_version", kLineageProjectionSchemaVersion},
                          {"family", szFamily},
                          {"after_key_b64", base64UrlEncode(cursor.m_strAfterCanonicalKey)}});
}

bool decodeProjectionCursor(std::string_view vEncoded, ProjectionCursor &cursor,
                            std::string &strMessage) {
    Json jsCursor;
    try {
        jsCursor = parseJsonStrict(vEncoded, "lineage projection cursor");
    } catch (const std::exception &) {
        strMessage = "投影游标不是合法 JSON";
        return false;
    }
    if (!hasExactKeys(jsCursor, {"schema_version", "family", "after_key_b64"})) {
        strMessage = "投影游标字段集合非法";
        return false;
    }
    std::uint64_t u64Schema = 0;
    if (!readU64(jsCursor, "schema_version", u64Schema) ||
        u64Schema != kLineageProjectionSchemaVersion) {
        strMessage = "投影游标 schema_version 不支持";
        return false;
    }
    std::string strFamily;
    if (!readString(jsCursor, "family", strFamily)) {
        strMessage = "投影游标 family 非法";
        return false;
    }
    if (strFamily == "entity") {
        cursor.m_eFamily = ProjectionRowFamily::kEntity;
    } else if (strFamily == "edge") {
        cursor.m_eFamily = ProjectionRowFamily::kEdge;
    } else {
        strMessage = "投影游标 family 未知";
        return false;
    }
    std::string strAfterB64;
    if (!readString(jsCursor, "after_key_b64", strAfterB64) ||
        !base64UrlDecode(strAfterB64, cursor.m_strAfterCanonicalKey)) {
        strMessage = "投影游标 after_key_b64 非法";
        return false;
    }
    return true;
}

struct JobState {
    ProjectionJobIdentity m_identity;
    bool m_bComplete = false;
    std::uint64_t m_u64PageSeq = 0;
    ProjectionCursor m_cursor;
    ProjectionCursor m_pageStartCursor;
    std::size_t m_nPageMaxRows = 0;
    std::uint64_t m_u64PageMaxBytes = 0;
};

std::string encodeJobRecord(const JobState &state) {
    if (!isNonEmptyId(state.m_identity.m_strJobId) ||
        !isNonEmptyId(state.m_identity.m_strProjectId) ||
        state.m_identity.m_u64TargetProjectionGeneration == 0 ||
        state.m_identity.m_u64CanonicalVisibleGeneration == 0 ||
        state.m_u64PageSeq == 0 || state.m_nPageMaxRows == 0 ||
        state.m_u64PageMaxBytes == 0) {
        return std::string();
    }
    const std::string strCursor = encodeProjectionCursor(state.m_cursor);
    const std::string strPageStartCursor =
        encodeProjectionCursor(state.m_pageStartCursor);
    if (strCursor.empty() || strPageStartCursor.empty()) {
        return std::string();
    }
    return canonicalJson(
        {{"schema_version", kLineageProjectionSchemaVersion},
         {"job_id", state.m_identity.m_strJobId},
         {"project_id", state.m_identity.m_strProjectId},
         {"target_projection_generation",
          state.m_identity.m_u64TargetProjectionGeneration},
         {"canonical_visible_generation",
          state.m_identity.m_u64CanonicalVisibleGeneration},
         {"status", state.m_bComplete ? "COMPLETE" : "RUNNING"},
         {"page_seq", state.m_u64PageSeq},
         {"cursor", strCursor},
         {"page_start_cursor", strPageStartCursor},
         {"page_max_rows", state.m_nPageMaxRows},
         {"page_max_bytes", state.m_u64PageMaxBytes}});
}

bool parseJobRecord(std::string_view vEncoded, JobState &state, std::string &strMessage) {
    Json jsJob;
    try {
        jsJob = parseJsonStrict(vEncoded, "lineage projection job");
    } catch (const std::exception &) {
        strMessage = "投影作业记录不是合法 JSON";
        return false;
    }
    if (!hasExactKeys(jsJob,
                      {"schema_version", "job_id", "project_id",
                       "target_projection_generation", "canonical_visible_generation",
                       "status", "page_seq", "cursor", "page_start_cursor",
                       "page_max_rows", "page_max_bytes"})) {
        strMessage = "投影作业记录字段集合非法";
        return false;
    }
    std::uint64_t u64Schema = 0;
    if (!readU64(jsJob, "schema_version", u64Schema) ||
        u64Schema != kLineageProjectionSchemaVersion) {
        strMessage = "投影作业 schema_version 不支持";
        return false;
    }
    JobState parsed;
    std::uint64_t u64PageMaxRows = 0;
    if (!readString(jsJob, "job_id", parsed.m_identity.m_strJobId) ||
        !readString(jsJob, "project_id", parsed.m_identity.m_strProjectId) ||
        !readU64(jsJob, "target_projection_generation",
                 parsed.m_identity.m_u64TargetProjectionGeneration) ||
        !readU64(jsJob, "canonical_visible_generation",
                 parsed.m_identity.m_u64CanonicalVisibleGeneration) ||
        !readU64(jsJob, "page_seq", parsed.m_u64PageSeq) ||
        !readU64(jsJob, "page_max_rows", u64PageMaxRows) ||
        !readU64(jsJob, "page_max_bytes", parsed.m_u64PageMaxBytes)) {
        strMessage = "投影作业记录字段类型非法";
        return false;
    }
    std::string strStatus;
    if (!readString(jsJob, "status", strStatus)) {
        strMessage = "投影作业 status 非法";
        return false;
    }
    if (strStatus == "COMPLETE") {
        parsed.m_bComplete = true;
    } else if (strStatus == "RUNNING") {
        parsed.m_bComplete = false;
    } else {
        strMessage = "投影作业 status 未知";
        return false;
    }
    std::string strCursor;
    std::string strPageStartCursor;
    if (!readString(jsJob, "cursor", strCursor) ||
        !decodeProjectionCursor(strCursor, parsed.m_cursor, strMessage) ||
        !readString(jsJob, "page_start_cursor", strPageStartCursor) ||
        !decodeProjectionCursor(strPageStartCursor, parsed.m_pageStartCursor,
                                strMessage)) {
        if (strMessage.empty()) {
            strMessage = "投影作业游标非法";
        }
        return false;
    }
    if (u64PageMaxRows == 0 ||
        u64PageMaxRows > static_cast<std::uint64_t>(
                            std::numeric_limits<std::size_t>::max())) {
        strMessage = "投影作业页条数上界非法";
        return false;
    }
    parsed.m_nPageMaxRows = static_cast<std::size_t>(u64PageMaxRows);
    if (parsed.m_identity.m_u64TargetProjectionGeneration == 0 ||
        parsed.m_identity.m_u64CanonicalVisibleGeneration == 0 ||
        parsed.m_u64PageSeq == 0 ||
        parsed.m_nPageMaxRows > kLineageProjectionMaxPageRows ||
        parsed.m_u64PageMaxBytes == 0 ||
        parsed.m_u64PageMaxBytes > kLineageProjectionMaxPageBytes) {
        strMessage = "投影作业代号/页号/页上界非法";
        return false;
    }
    if (!validateCanonicalCursor(parsed.m_identity.m_strProjectId, parsed.m_cursor,
                                 strMessage) ||
        !validateCanonicalCursor(parsed.m_identity.m_strProjectId,
                                 parsed.m_pageStartCursor, strMessage)) {
        strMessage = "投影作业游标非法：" + strMessage;
        return false;
    }
    state = std::move(parsed);
    return true;
}

std::string encodeSelectorRecord(const std::string &strProjectId,
                                 const LineageProjectionSelector &selector) {
    if (!isNonEmptyId(strProjectId) ||
        selector.m_u64CanonicalVisibleGeneration == 0 ||
        (selector.m_u64ActiveProjectionGeneration != 0 &&
         selector.m_u64ActiveProjectionGeneration ==
             selector.m_u64BuildingProjectionGeneration)) {
        return std::string();
    }
    return canonicalJson(
        {{"schema_version", kLineageProjectionSchemaVersion},
         {"project_id", strProjectId},
         {"canonical_visible_generation", selector.m_u64CanonicalVisibleGeneration},
         {"active_projection_generation", selector.m_u64ActiveProjectionGeneration},
         {"building_projection_generation", selector.m_u64BuildingProjectionGeneration}});
}

bool parseSelectorRecord(std::string_view vEncoded, const std::string &strExpectedProjectId,
                         LineageProjectionSelector &selector, std::string &strMessage) {
    Json jsSelector;
    try {
        jsSelector = parseJsonStrict(vEncoded, "lineage projection selector");
    } catch (const std::exception &) {
        strMessage = "投影选择器不是合法 JSON";
        return false;
    }
    if (!hasExactKeys(jsSelector,
                      {"schema_version", "project_id",
                       "canonical_visible_generation", "active_projection_generation",
                       "building_projection_generation"})) {
        strMessage = "投影选择器字段集合非法";
        return false;
    }
    std::uint64_t u64Schema = 0;
    std::string strProjectId;
    LineageProjectionSelector parsed;
    if (!readU64(jsSelector, "schema_version", u64Schema) ||
        u64Schema != kLineageProjectionSchemaVersion ||
        !readString(jsSelector, "project_id", strProjectId) ||
        !readU64(jsSelector, "canonical_visible_generation",
                 parsed.m_u64CanonicalVisibleGeneration) ||
        !readU64(jsSelector, "active_projection_generation",
                 parsed.m_u64ActiveProjectionGeneration) ||
        !readU64(jsSelector, "building_projection_generation",
                 parsed.m_u64BuildingProjectionGeneration)) {
        strMessage = "投影选择器字段类型非法";
        return false;
    }
    if (strProjectId != strExpectedProjectId ||
        parsed.m_u64CanonicalVisibleGeneration == 0 ||
        (parsed.m_u64ActiveProjectionGeneration != 0 &&
         parsed.m_u64ActiveProjectionGeneration ==
             parsed.m_u64BuildingProjectionGeneration)) {
        strMessage = "投影选择器项目/标签/投影代号非法";
        return false;
    }
    selector = parsed;
    return true;
}

LineageProjectionSelectorRead readSelectorInternal(const MetaStateReadSnapshot &snapshot,
                                                   const std::string &strProjectId) {
    LineageProjectionSelectorRead result;
    if (!isNonEmptyId(strProjectId)) {
        result.m_eStatus = LineageProjectionStatus::kInvalidRequest;
        result.m_strMessage = "项目 ID 非法";
        return result;
    }
    if (!snapshot.valid()) {
        result.m_eStatus = LineageProjectionStatus::kReadError;
        result.m_strMessage = "读快照无效";
        return result;
    }
    const std::string strKey = projectionSelectorKey(strProjectId);
    if (strKey.empty()) {
        result.m_eStatus = LineageProjectionStatus::kInvalidRequest;
        result.m_strMessage = "投影选择器键非法";
        return result;
    }
    std::string strValue;
    const MetaStateReadSnapshot::LookupStatus lookup =
        snapshot.get(MetaState::cfMeta(), strKey, strValue);
    if (lookup == MetaStateReadSnapshot::LookupStatus::kAbsent) {
        result.m_eStatus = LineageProjectionStatus::kAbsent;
        return result;
    }
    if (lookup == MetaStateReadSnapshot::LookupStatus::kError) {
        result.m_eStatus = LineageProjectionStatus::kReadError;
        result.m_strMessage = "投影选择器读取失败";
        return result;
    }
    if (!parseSelectorRecord(strValue, strProjectId, result.m_selector,
                             result.m_strMessage)) {
        result.m_eStatus = LineageProjectionStatus::kMalformedRecord;
        return result;
    }
    result.m_eStatus = LineageProjectionStatus::kOk;
    return result;
}

/**
 * @brief selector 分配新 building 目标代前的有界空目标检查。
 *
 * 空目标判定属于选择器分配边界：begin 成功后活写镜像可以合法地把 canonical 变更写入
 * building 代，因此分页本身不能要求目标代为空。只扫描 1 条即可判定非空。
 */
LineageProjectionStatus requireEmptyTargetGeneration(
    const MetaStateReadSnapshot &snapshot, const std::string &strProjectId,
    std::uint64_t u64TargetGeneration, std::string &strMessage) {
    const std::string strPrefix =
        projectionGenerationPrefix(strProjectId, u64TargetGeneration);
    if (strPrefix.empty()) {
        strMessage = "目标代投影前缀非法";
        return LineageProjectionStatus::kInvalidRequest;
    }
    const MetaStateReadSnapshot::Page page =
        snapshot.scan(MetaState::cfMeta(), strPrefix, std::string(), 1);
    if (!page.m_bOk) {
        strMessage = "目标代既有行检查失败";
        return LineageProjectionStatus::kReadError;
    }
    if (!page.m_vEntries.empty() || page.m_bTruncated) {
        strMessage = "目标代已有投影行，拒绝重新占用";
        return LineageProjectionStatus::kCasConflict;
    }
    return LineageProjectionStatus::kOk;
}

/** @brief finish 安装的单条退役记录。 */
struct RetireState {
    std::uint64_t m_u64RetiredGeneration = 0;
    std::string m_strAfterKey;
    std::string m_strLastPageStartKey;
    std::uint64_t m_u64DeletedKeys = 0;
};

std::string encodeRetireRecord(const std::string &strProjectId, const RetireState &state) {
    if (!isNonEmptyId(strProjectId) || state.m_u64RetiredGeneration == 0) {
        return std::string();
    }
    return canonicalJson(
        {{"schema_version", kLineageProjectionSchemaVersion},
         {"project_id", strProjectId},
         {"retired_generation", state.m_u64RetiredGeneration},
         {"after_key_b64", base64UrlEncode(state.m_strAfterKey)},
         {"last_page_start_key_b64", base64UrlEncode(state.m_strLastPageStartKey)},
         {"deleted_keys", state.m_u64DeletedKeys}});
}

bool parseRetireRecord(std::string_view vEncoded, const std::string &strExpectedProjectId,
                       RetireState &state, std::string &strMessage) {
    Json jsRecord;
    try {
        jsRecord = parseJsonStrict(vEncoded, "lineage projection retire");
    } catch (const std::exception &) {
        strMessage = "退役记录不是合法 JSON";
        return false;
    }
    if (!hasExactKeys(jsRecord,
                      {"schema_version", "project_id", "retired_generation",
                       "after_key_b64", "last_page_start_key_b64", "deleted_keys"})) {
        strMessage = "退役记录字段集合非法";
        return false;
    }
    std::uint64_t u64Schema = 0;
    std::string strProjectId;
    std::string strAfterB64;
    std::string strLastStartB64;
    RetireState parsed;
    if (!readU64(jsRecord, "schema_version", u64Schema) ||
        u64Schema != kLineageProjectionSchemaVersion ||
        !readString(jsRecord, "project_id", strProjectId) ||
        !readU64(jsRecord, "retired_generation", parsed.m_u64RetiredGeneration) ||
        !readString(jsRecord, "after_key_b64", strAfterB64) ||
        !readString(jsRecord, "last_page_start_key_b64", strLastStartB64) ||
        !readU64(jsRecord, "deleted_keys", parsed.m_u64DeletedKeys) ||
        !base64UrlDecode(strAfterB64, parsed.m_strAfterKey) ||
        !base64UrlDecode(strLastStartB64, parsed.m_strLastPageStartKey)) {
        strMessage = "退役记录字段类型非法";
        return false;
    }
    if (strProjectId != strExpectedProjectId ||
        parsed.m_u64RetiredGeneration == 0) {
        strMessage = "退役记录项目/代号非法";
        return false;
    }
    state = std::move(parsed);
    return true;
}

struct RetireStateRead {
    LineageProjectionStatus m_eStatus = LineageProjectionStatus::kInvalidRequest;
    RetireState m_state;
    std::string m_strMessage;
};

RetireStateRead readRetireRecord(const MetaStateReadSnapshot &snapshot,
                                 const std::string &strProjectId) {
    RetireStateRead result;
    if (!isNonEmptyId(strProjectId)) {
        result.m_eStatus = LineageProjectionStatus::kInvalidRequest;
        result.m_strMessage = "项目 ID 非法";
        return result;
    }
    if (!snapshot.valid()) {
        result.m_eStatus = LineageProjectionStatus::kReadError;
        result.m_strMessage = "读快照无效";
        return result;
    }
    const std::string strKey = projectionRetireKey(strProjectId);
    if (strKey.empty()) {
        result.m_eStatus = LineageProjectionStatus::kInvalidRequest;
        result.m_strMessage = "退役记录键非法";
        return result;
    }
    std::string strValue;
    const MetaStateReadSnapshot::LookupStatus lookup =
        snapshot.get(MetaState::cfMeta(), strKey, strValue);
    if (lookup == MetaStateReadSnapshot::LookupStatus::kAbsent) {
        result.m_eStatus = LineageProjectionStatus::kAbsent;
        return result;
    }
    if (lookup == MetaStateReadSnapshot::LookupStatus::kError) {
        result.m_eStatus = LineageProjectionStatus::kReadError;
        result.m_strMessage = "退役记录读取失败";
        return result;
    }
    if (!parseRetireRecord(strValue, strProjectId, result.m_state,
                           result.m_strMessage)) {
        result.m_eStatus = LineageProjectionStatus::kMalformedRecord;
        return result;
    }
    result.m_eStatus = LineageProjectionStatus::kOk;
    return result;
}

bool retireKeyInGenerationPrefix(const std::string &strProjectId,
                                 std::uint64_t u64RetiredGeneration,
                                 const std::string &strKey) {
    const std::string strPrefix =
        projectionGenerationPrefix(strProjectId, u64RetiredGeneration);
    if (strPrefix.empty()) {
        return false;
    }
    return strKey.size() > strPrefix.size() &&
           strKey.compare(0, strPrefix.size(), strPrefix) == 0;
}

bool validatePageRequest(const MetaStateReadSnapshot &snapshot,
                         const ProjectionPageRequest &request, std::string &strMessage) {
    if (!snapshot.valid()) {
        strMessage = "读快照无效";
        return false;
    }
    if (!isNonEmptyId(request.m_identity.m_strProjectId) ||
        !isNonEmptyId(request.m_identity.m_strJobId) ||
        request.m_identity.m_u64TargetProjectionGeneration == 0 ||
        request.m_identity.m_u64CanonicalVisibleGeneration == 0) {
        strMessage = "投影作业身份非法";
        return false;
    }
    if (request.m_nMaxRows == 0 || request.m_nMaxRows > kLineageProjectionMaxPageRows) {
        strMessage = "投影页条数上界非法";
        return false;
    }
    if (request.m_u64MaxBytes == 0 ||
        request.m_u64MaxBytes > kLineageProjectionMaxPageBytes) {
        strMessage = "投影页字节上界非法";
        return false;
    }
    if (request.m_u64ExpectedPageSeq ==
        std::numeric_limits<std::uint64_t>::max()) {
        strMessage = "投影页号已耗尽";
        return false;
    }
    if (!validateCanonicalCursor(request.m_identity.m_strProjectId, request.m_cursor,
                                 strMessage)) {
        return false;
    }
    if (request.m_u64ExpectedPageSeq == 0) {
        if (request.m_cursor.m_eFamily != ProjectionRowFamily::kEntity ||
            !request.m_cursor.m_strAfterCanonicalKey.empty()) {
            strMessage = "首页游标必须为空";
            return false;
        }
        return true;
    }
    if (request.m_cursor.m_strAfterCanonicalKey.empty() &&
        request.m_cursor.m_eFamily == ProjectionRowFamily::kEntity) {
        strMessage = "非首页的实体游标未推进";
        return false;
    }
    return true;
}

}  // namespace

LineageProjectionSelectorRead readLineageProjectionSelector(
    const MetaStateReadSnapshot &snapshot, const std::string &strProjectId) {
    return readSelectorInternal(snapshot, strProjectId);
}

LineageProjectionWriteResult buildLineageProjectionPage(
    const MetaStateReadSnapshot &snapshot, const ProjectionPageRequest &request) {
    LineageProjectionWriteResult result;
    std::string strMessage;
    if (!snapshot.valid()) {
        result.m_eStatus = LineageProjectionStatus::kReadError;
        result.m_strMessage = "读快照无效";
        return result;
    }
    if (!validatePageRequest(snapshot, request, strMessage)) {
        result.m_eStatus = LineageProjectionStatus::kInvalidRequest;
        result.m_strMessage = std::move(strMessage);
        return result;
    }
    const std::string strJobKey =
        projectionJobKey(request.m_identity.m_strProjectId, request.m_identity.m_strJobId);
    if (strJobKey.empty()) {
        result.m_eStatus = LineageProjectionStatus::kInvalidRequest;
        result.m_strMessage = "投影作业键非法";
        return result;
    }

    const LineageProjectionSelectorRead selectorRead =
        readSelectorInternal(snapshot, request.m_identity.m_strProjectId);
    if (selectorRead.m_eStatus == LineageProjectionStatus::kAbsent) {
        result.m_eStatus = LineageProjectionStatus::kCasConflict;
        result.m_strMessage = "投影选择器不存在，作业未绑定";
        return result;
    }
    if (selectorRead.m_eStatus != LineageProjectionStatus::kOk) {
        result.m_eStatus = selectorRead.m_eStatus;
        result.m_strMessage = selectorRead.m_strMessage;
        return result;
    }
    const LineageProjectionSelector &selector = selectorRead.m_selector;
    if (selector.m_u64CanonicalVisibleGeneration !=
        request.m_identity.m_u64CanonicalVisibleGeneration) {
        result.m_eStatus = LineageProjectionStatus::kCasConflict;
        result.m_strMessage = "选择器 canonical 可见标签与作业不一致";
        return result;
    }

    JobState current;
    current.m_identity = request.m_identity;
    current.m_cursor = request.m_cursor;
    current.m_pageStartCursor = request.m_cursor;
    std::string strJobValue;
    const MetaStateReadSnapshot::LookupStatus lookup =
        snapshot.get(MetaState::cfMeta(), strJobKey, strJobValue);
    if (lookup == MetaStateReadSnapshot::LookupStatus::kError) {
        result.m_eStatus = LineageProjectionStatus::kReadError;
        result.m_strMessage = "投影作业读取失败";
        return result;
    }
    if (lookup == MetaStateReadSnapshot::LookupStatus::kAbsent) {
        if (request.m_u64ExpectedPageSeq != 0) {
            result.m_eStatus = LineageProjectionStatus::kCasConflict;
            result.m_strMessage = "投影作业不存在但期望页号非零";
            return result;
        }
        if (selector.m_u64BuildingProjectionGeneration !=
            request.m_identity.m_u64TargetProjectionGeneration) {
            result.m_eStatus = LineageProjectionStatus::kCasConflict;
            result.m_strMessage = "选择器未把目标代登记为 building";
            return result;
        }
    } else {
        if (!parseJobRecord(strJobValue, current, strMessage)) {
            result.m_eStatus = LineageProjectionStatus::kMalformedRecord;
            result.m_strMessage = std::move(strMessage);
            return result;
        }
        if (!(current.m_identity == request.m_identity)) {
            result.m_eStatus = LineageProjectionStatus::kCasConflict;
            result.m_strMessage = "投影作业身份与请求不一致";
            return result;
        }
        const bool bPageAfterReplay =
            request.m_u64ExpectedPageSeq <
                std::numeric_limits<std::uint64_t>::max() &&
            current.m_u64PageSeq == request.m_u64ExpectedPageSeq + 1 &&
            current.m_pageStartCursor == request.m_cursor &&
            current.m_nPageMaxRows == request.m_nMaxRows &&
            current.m_u64PageMaxBytes == request.m_u64MaxBytes;
        if (bPageAfterReplay) {
            result.m_eStatus = LineageProjectionStatus::kReplayed;
            result.m_cursor = current.m_cursor;
            result.m_bComplete = current.m_bComplete;
            result.m_u64NextPageSeq = current.m_u64PageSeq;
            result.m_strMessage = "该投影页已应用";
            return result;
        }
        if (current.m_bComplete) {
            if (current.m_u64PageSeq == request.m_u64ExpectedPageSeq &&
                current.m_cursor == request.m_cursor) {
                result.m_eStatus = LineageProjectionStatus::kReplayed;
                result.m_cursor = current.m_cursor;
                result.m_bComplete = true;
                result.m_u64NextPageSeq = current.m_u64PageSeq;
                result.m_strMessage = "投影作业已完成";
                return result;
            }
            result.m_eStatus = LineageProjectionStatus::kCasConflict;
            result.m_strMessage = "投影作业已完成但页号/游标不匹配";
            return result;
        }
        if (current.m_u64PageSeq != request.m_u64ExpectedPageSeq ||
            !(current.m_cursor == request.m_cursor)) {
            result.m_eStatus = LineageProjectionStatus::kCasConflict;
            result.m_strMessage = "投影作业页号/游标 CAS 不匹配";
            return result;
        }
        if (selector.m_u64BuildingProjectionGeneration !=
            request.m_identity.m_u64TargetProjectionGeneration) {
            result.m_eStatus = LineageProjectionStatus::kCasConflict;
            result.m_strMessage = "选择器 building 代与作业目标不一致";
            return result;
        }
    }

    std::vector<MetaState::RawWrite> vLocalWrites;
    std::set<std::string> setProjectionKeys;
    ProjectionRowFamily eFamily = request.m_cursor.m_eFamily;
    std::string strFamilyAfter = request.m_cursor.m_strAfterCanonicalKey;
    ProjectionCursor nextCursor = request.m_cursor;
    std::size_t nRows = 0;
    std::size_t nPuts = 0;
    std::size_t nDeletes = 0;
    std::uint64_t u64Bytes = 0;
    bool bComplete = false;

    for (;;) {
        if (nRows >= request.m_nMaxRows) {
            nextCursor = ProjectionCursor{eFamily, strFamilyAfter};
            bComplete = false;
            break;
        }
        const std::string strPrefix =
            canonicalFamilyPrefix(request.m_identity.m_strProjectId, eFamily);
        const MetaStateReadSnapshot::Page page = snapshot.scan(
            MetaState::cfMeta(), strPrefix, strFamilyAfter,
            request.m_nMaxRows - nRows);
        if (!page.m_bOk) {
            result.m_eStatus = LineageProjectionStatus::kReadError;
            result.m_strMessage = "投影权威行扫描失败";
            return result;
        }

        bool bStopped = false;
        for (const MetaStateReadSnapshot::Entry &entry : page.m_vEntries) {
            ProjectionRowFamily eEntryFamily = ProjectionRowFamily::kEntity;
            std::string strRowId;
            std::uint64_t u64RowGeneration = 0;
            if (!parseCanonicalRowKey(request.m_identity.m_strProjectId, entry.m_strKey,
                                      eEntryFamily, strRowId, strMessage) ||
                eEntryFamily != eFamily ||
                !parseCanonicalRowValue(eEntryFamily, strRowId, entry.m_strValue,
                                        u64RowGeneration, strMessage)) {
                result.m_eStatus = LineageProjectionStatus::kMalformedRecord;
                result.m_strMessage = std::move(strMessage);
                return result;
            }
            const std::string strProjectionKey = projectionRowKey(
                request.m_identity.m_strProjectId,
                request.m_identity.m_u64TargetProjectionGeneration, eEntryFamily,
                strRowId);
            if (strProjectionKey.empty()) {
                result.m_eStatus = LineageProjectionStatus::kInvalidRequest;
                result.m_strMessage = "投影行键构造失败";
                return result;
            }
            const bool bVisible =
                u64RowGeneration == request.m_identity.m_u64CanonicalVisibleGeneration;
            const std::uint64_t u64AddBytes =
                static_cast<std::uint64_t>(strProjectionKey.size()) +
                (bVisible ? static_cast<std::uint64_t>(entry.m_strValue.size()) : 0);
            if (nRows > 0 &&
                (u64AddBytes > request.m_u64MaxBytes ||
                 u64Bytes > request.m_u64MaxBytes - u64AddBytes)) {
                bStopped = true;
                break;
            }
            if (!setProjectionKeys.insert(strProjectionKey).second) {
                result.m_eStatus = LineageProjectionStatus::kWriteConflict;
                result.m_strMessage = "同一页出现重复投影行";
                return result;
            }
            if (bVisible) {
                vLocalWrites.push_back(MetaState::rawPut(
                    MetaState::cfMeta(), strProjectionKey, entry.m_strValue));
                ++nPuts;
            } else {
                vLocalWrites.push_back(
                    MetaState::rawDelete(MetaState::cfMeta(), strProjectionKey));
                ++nDeletes;
            }
            strFamilyAfter = entry.m_strKey;
            ++nRows;
            u64Bytes += u64AddBytes;
        }
        if (bStopped) {
            nextCursor = ProjectionCursor{eFamily, strFamilyAfter};
            bComplete = false;
            break;
        }
        if (page.m_bTruncated) {
            if (strFamilyAfter.empty()) {
                result.m_eStatus = LineageProjectionStatus::kReadError;
                result.m_strMessage = "投影扫描未前进";
                return result;
            }
            nextCursor = ProjectionCursor{eFamily, strFamilyAfter};
            bComplete = false;
            break;
        }
        if (eFamily == ProjectionRowFamily::kEntity) {
            eFamily = ProjectionRowFamily::kEdge;
            strFamilyAfter.clear();
            continue;
        }
        nextCursor = ProjectionCursor{eFamily, strFamilyAfter};
        bComplete = true;
        break;
    }

    JobState next = current;
    next.m_bComplete = bComplete;
    next.m_u64PageSeq = request.m_u64ExpectedPageSeq + 1;
    next.m_cursor = nextCursor;
    next.m_pageStartCursor = request.m_cursor;
    next.m_nPageMaxRows = request.m_nMaxRows;
    next.m_u64PageMaxBytes = request.m_u64MaxBytes;
    const std::string strEncodedJob = encodeJobRecord(next);
    if (strEncodedJob.empty()) {
        result.m_eStatus = LineageProjectionStatus::kInvalidRequest;
        result.m_strMessage = "投影作业记录无法编码";
        return result;
    }
    vLocalWrites.push_back(
        MetaState::rawPut(MetaState::cfMeta(), strJobKey, strEncodedJob));

    result.m_eStatus = LineageProjectionStatus::kStored;
    result.m_vWrites = std::move(vLocalWrites);
    result.m_cursor = nextCursor;
    result.m_bComplete = bComplete;
    result.m_u64NextPageSeq = next.m_u64PageSeq;
    result.m_nRows = nRows;
    result.m_nPuts = nPuts;
    result.m_nDeletes = nDeletes;
    return result;
}

LineageProjectionWriteResult buildLineageProjectionMirrorWrites(
    const LineageProjectionMirrorRequest &request) {
    LineageProjectionWriteResult result;
    if (!isNonEmptyId(request.m_strProjectId) ||
        request.m_u64CanonicalVisibleGeneration == 0) {
        result.m_eStatus = LineageProjectionStatus::kInvalidRequest;
        result.m_strMessage = "镜像项目/canonical 标签非法";
        return result;
    }
    if (!request.m_bFeatureActive) {
        result.m_eStatus = LineageProjectionStatus::kFeatureInactive;
        result.m_strMessage = "血缘投影功能未启用";
        return result;
    }
    if (request.m_u64VisibleProjectionGeneration == 0 &&
        request.m_u64HiddenProjectionGeneration == 0) {
        result.m_eStatus = LineageProjectionStatus::kInvalidRequest;
        result.m_strMessage = "镜像至少需要一个目标投影代";
        return result;
    }

    struct Action {
        ProjectionRowFamily m_eFamily = ProjectionRowFamily::kEntity;
        std::string m_strRowId;
        bool m_bDelete = true;
        std::string m_strValue;
    };
    std::vector<Action> vActions;
    std::map<std::string, std::size_t> mapSeen;
    for (const LineageCanonicalRowChange &change : request.m_vChanges) {
        ProjectionRowFamily eFamily = ProjectionRowFamily::kEntity;
        std::string strRowId;
        std::string strMessage;
        if (!parseCanonicalRowKey(request.m_strProjectId, change.m_strCanonicalKey,
                                  eFamily, strRowId, strMessage)) {
            result.m_eStatus = LineageProjectionStatus::kInvalidRequest;
            result.m_strMessage = std::move(strMessage);
            return result;
        }
        Action action;
        action.m_eFamily = eFamily;
        action.m_strRowId = strRowId;
        if (change.m_bDelete) {
            if (!change.m_strValue.empty()) {
                result.m_eStatus = LineageProjectionStatus::kInvalidRequest;
                result.m_strMessage = "镜像删除不得携带正文";
                return result;
            }
            action.m_bDelete = true;
        } else {
            std::uint64_t u64RowGeneration = 0;
            if (!parseCanonicalRowValue(eFamily, strRowId, change.m_strValue,
                                        u64RowGeneration, strMessage)) {
                result.m_eStatus = LineageProjectionStatus::kMalformedRecord;
                result.m_strMessage = std::move(strMessage);
                return result;
            }
            if (u64RowGeneration == request.m_u64CanonicalVisibleGeneration) {
                action.m_bDelete = false;
                action.m_strValue = change.m_strValue;
            } else {
                // 旧/隐藏 canonical 行：确保投影不可见。
                action.m_bDelete = true;
            }
        }
        const auto iterSeen = mapSeen.find(change.m_strCanonicalKey);
        if (iterSeen != mapSeen.end()) {
            const Action &existing = vActions[iterSeen->second];
            if (existing.m_bDelete == action.m_bDelete &&
                existing.m_strValue == action.m_strValue) {
                continue;
            }
            result.m_eStatus = LineageProjectionStatus::kWriteConflict;
            result.m_strMessage = "同一 canonical 键出现冲突的镜像结果";
            return result;
        }
        mapSeen.emplace(change.m_strCanonicalKey, vActions.size());
        vActions.push_back(std::move(action));
    }
    if (vActions.empty()) {
        result.m_eStatus = LineageProjectionStatus::kOk;
        result.m_strMessage = "没有需要镜像的 canonical 结果";
        return result;
    }

    std::vector<std::uint64_t> vTargets;
    if (request.m_u64VisibleProjectionGeneration != 0) {
        vTargets.push_back(request.m_u64VisibleProjectionGeneration);
    }
    if (request.m_u64HiddenProjectionGeneration != 0 &&
        request.m_u64HiddenProjectionGeneration !=
            request.m_u64VisibleProjectionGeneration) {
        vTargets.push_back(request.m_u64HiddenProjectionGeneration);
    }
    if (vTargets.empty()) {
        result.m_eStatus = LineageProjectionStatus::kInvalidRequest;
        result.m_strMessage = "镜像至少需要一个目标投影代";
        return result;
    }

    std::vector<MetaState::RawWrite> vLocalWrites;
    std::set<std::string> setProjectionKeys;
    for (const Action &action : vActions) {
        for (const std::uint64_t u64Generation : vTargets) {
            const std::string strProjectionKey = projectionRowKey(
                request.m_strProjectId, u64Generation, action.m_eFamily,
                action.m_strRowId);
            if (strProjectionKey.empty()) {
                result.m_eStatus = LineageProjectionStatus::kInvalidRequest;
                result.m_strMessage = "投影镜像键构造失败";
                return result;
            }
            if (!setProjectionKeys.insert(strProjectionKey).second) {
                result.m_eStatus = LineageProjectionStatus::kWriteConflict;
                result.m_strMessage = "同一页出现重复投影镜像键";
                return result;
            }
            if (action.m_bDelete) {
                vLocalWrites.push_back(
                    MetaState::rawDelete(MetaState::cfMeta(), strProjectionKey));
                ++result.m_nDeletes;
            } else {
                vLocalWrites.push_back(MetaState::rawPut(
                    MetaState::cfMeta(), strProjectionKey, action.m_strValue));
                ++result.m_nPuts;
            }
        }
    }

    result.m_eStatus = LineageProjectionStatus::kStored;
    result.m_vWrites = std::move(vLocalWrites);
    result.m_nRows = vActions.size();
    return result;
}

LineageProjectionWriteResult buildLineageProjectionFirstMigrationSelector(
    const MetaStateReadSnapshot &snapshot, const LineageProjectionMigrationRequest &request) {
    LineageProjectionWriteResult result;
    if (!isNonEmptyId(request.m_strProjectId) ||
        request.m_u64CanonicalVisibleGeneration == 0 ||
        request.m_u64TargetProjectionGeneration == 0) {
        result.m_eStatus = LineageProjectionStatus::kInvalidRequest;
        result.m_strMessage = "首迁移选择器请求非法";
        return result;
    }
    const LineageProjectionSelector expected{
        request.m_u64CanonicalVisibleGeneration, 0,
        request.m_u64TargetProjectionGeneration};
    const LineageProjectionSelectorRead current =
        readSelectorInternal(snapshot, request.m_strProjectId);
    if (current.m_eStatus == LineageProjectionStatus::kOk) {
        if (current.m_selector == expected) {
            result.m_eStatus = LineageProjectionStatus::kReplayed;
            result.m_strMessage = "首迁移选择器已存在";
            return result;
        }
        result.m_eStatus = LineageProjectionStatus::kCasConflict;
        result.m_strMessage = "首迁移选择器与既有状态冲突";
        return result;
    }
    if (current.m_eStatus != LineageProjectionStatus::kAbsent) {
        result.m_eStatus = current.m_eStatus;
        result.m_strMessage = current.m_strMessage;
        return result;
    }
    std::string strTargetMessage;
    const LineageProjectionStatus eTargetStatus = requireEmptyTargetGeneration(
        snapshot, request.m_strProjectId,
        request.m_u64TargetProjectionGeneration, strTargetMessage);
    if (eTargetStatus != LineageProjectionStatus::kOk) {
        result.m_eStatus = eTargetStatus;
        result.m_strMessage = std::move(strTargetMessage);
        return result;
    }
    const std::string strEncoded = encodeSelectorRecord(request.m_strProjectId, expected);
    const std::string strKey = projectionSelectorKey(request.m_strProjectId);
    if (strEncoded.empty() || strKey.empty()) {
        result.m_eStatus = LineageProjectionStatus::kInvalidRequest;
        result.m_strMessage = "首迁移选择器无法编码";
        return result;
    }
    result.m_vWrites.push_back(
        MetaState::rawPut(MetaState::cfMeta(), strKey, strEncoded));
    result.m_eStatus = LineageProjectionStatus::kStored;
    result.m_nRows = 1;
    return result;
}

LineageProjectionWriteResult buildLineageProjectionRebuildSelector(
    const MetaStateReadSnapshot &snapshot, const LineageProjectionRebuildRequest &request) {
    LineageProjectionWriteResult result;
    if (!isNonEmptyId(request.m_strProjectId) ||
        request.m_u64CanonicalVisibleGeneration == 0 ||
        request.m_u64ExpectedActiveProjectionGeneration == 0 ||
        request.m_u64TargetProjectionGeneration == 0) {
        result.m_eStatus = LineageProjectionStatus::kInvalidRequest;
        result.m_strMessage = "repeat rebuild 选择器请求非法";
        return result;
    }
    if (request.m_u64TargetProjectionGeneration <=
        request.m_u64ExpectedActiveProjectionGeneration) {
        result.m_eStatus = LineageProjectionStatus::kCasConflict;
        result.m_strMessage = "repeat rebuild 目标代必须严格大于 active";
        return result;
    }
    if (!snapshot.valid()) {
        result.m_eStatus = LineageProjectionStatus::kReadError;
        result.m_strMessage = "读快照无效";
        return result;
    }
    const RetireStateRead retire =
        readRetireRecord(snapshot, request.m_strProjectId);
    if (retire.m_eStatus == LineageProjectionStatus::kOk) {
        result.m_eStatus = LineageProjectionStatus::kCasConflict;
        result.m_strMessage = "存在待清理退役记录，拒绝启动新重建";
        return result;
    }
    if (retire.m_eStatus != LineageProjectionStatus::kAbsent) {
        result.m_eStatus = retire.m_eStatus;
        result.m_strMessage = retire.m_strMessage;
        return result;
    }
    const LineageProjectionSelectorRead current =
        readSelectorInternal(snapshot, request.m_strProjectId);
    if (current.m_eStatus == LineageProjectionStatus::kAbsent) {
        result.m_eStatus = LineageProjectionStatus::kCasConflict;
        result.m_strMessage = "选择器不存在，首迁移必须使用首迁移构造器";
        return result;
    }
    if (current.m_eStatus != LineageProjectionStatus::kOk) {
        result.m_eStatus = current.m_eStatus;
        result.m_strMessage = current.m_strMessage;
        return result;
    }

    const LineageProjectionSelector expected{
        request.m_u64CanonicalVisibleGeneration,
        request.m_u64ExpectedActiveProjectionGeneration, 0};
    LineageProjectionSelector target = expected;
    target.m_u64BuildingProjectionGeneration =
        request.m_u64TargetProjectionGeneration;
    if (current.m_selector == target) {
        result.m_eStatus = LineageProjectionStatus::kReplayed;
        result.m_strMessage = "repeat rebuild 目标已登记为 building";
        return result;
    }
    if (!(current.m_selector == expected)) {
        result.m_eStatus = LineageProjectionStatus::kCasConflict;
        result.m_strMessage = "选择器 active/canonical/building CAS 不匹配";
        return result;
    }

    std::string strTargetMessage;
    const LineageProjectionStatus eTargetStatus = requireEmptyTargetGeneration(
        snapshot, request.m_strProjectId,
        request.m_u64TargetProjectionGeneration, strTargetMessage);
    if (eTargetStatus != LineageProjectionStatus::kOk) {
        result.m_eStatus = eTargetStatus;
        result.m_strMessage = std::move(strTargetMessage);
        return result;
    }

    const std::string strEncoded =
        encodeSelectorRecord(request.m_strProjectId, target);
    const std::string strKey = projectionSelectorKey(request.m_strProjectId);
    if (strEncoded.empty() || strKey.empty()) {
        result.m_eStatus = LineageProjectionStatus::kInvalidRequest;
        result.m_strMessage = "repeat rebuild 选择器无法编码";
        return result;
    }
    result.m_vWrites.push_back(
        MetaState::rawPut(MetaState::cfMeta(), strKey, strEncoded));
    result.m_eStatus = LineageProjectionStatus::kStored;
    result.m_nRows = 1;
    return result;
}

LineageProjectionWriteResult buildLineageProjectionFinishSelector(
    const MetaStateReadSnapshot &snapshot, const LineageProjectionFinishRequest &request) {
    LineageProjectionWriteResult result;
    if (!isNonEmptyId(request.m_strProjectId) || !isNonEmptyId(request.m_strJobId) ||
        request.m_u64TargetProjectionGeneration == 0 ||
        request.m_u64ExpectedPageSeq == 0) {
        result.m_eStatus = LineageProjectionStatus::kInvalidRequest;
        result.m_strMessage = "投影 finish 请求非法";
        return result;
    }
    if (!snapshot.valid()) {
        result.m_eStatus = LineageProjectionStatus::kReadError;
        result.m_strMessage = "读快照无效";
        return result;
    }
    const std::string strJobKey =
        projectionJobKey(request.m_strProjectId, request.m_strJobId);
    if (strJobKey.empty()) {
        result.m_eStatus = LineageProjectionStatus::kInvalidRequest;
        result.m_strMessage = "投影作业键非法";
        return result;
    }
    std::string strJobValue;
    const MetaStateReadSnapshot::LookupStatus jobLookup =
        snapshot.get(MetaState::cfMeta(), strJobKey, strJobValue);
    if (jobLookup == MetaStateReadSnapshot::LookupStatus::kAbsent) {
        result.m_eStatus = LineageProjectionStatus::kCasConflict;
        result.m_strMessage = "投影作业不存在，不能切换";
        return result;
    }
    if (jobLookup == MetaStateReadSnapshot::LookupStatus::kError) {
        result.m_eStatus = LineageProjectionStatus::kReadError;
        result.m_strMessage = "投影作业读取失败";
        return result;
    }
    JobState job;
    if (!parseJobRecord(strJobValue, job, result.m_strMessage)) {
        result.m_eStatus = LineageProjectionStatus::kMalformedRecord;
        return result;
    }
    if (job.m_identity.m_strProjectId != request.m_strProjectId ||
        job.m_identity.m_strJobId != request.m_strJobId ||
        job.m_identity.m_u64TargetProjectionGeneration !=
            request.m_u64TargetProjectionGeneration) {
        result.m_eStatus = LineageProjectionStatus::kCasConflict;
        result.m_strMessage = "投影作业身份与 finish 请求不一致";
        return result;
    }
    if (!job.m_bComplete || job.m_u64PageSeq != request.m_u64ExpectedPageSeq) {
        result.m_eStatus = LineageProjectionStatus::kCasConflict;
        result.m_strMessage = "投影作业尚未 EOF";
        return result;
    }

    const LineageProjectionSelectorRead current =
        readSelectorInternal(snapshot, request.m_strProjectId);
    if (current.m_eStatus == LineageProjectionStatus::kAbsent) {
        result.m_eStatus = LineageProjectionStatus::kCasConflict;
        result.m_strMessage = "投影选择器不存在，不能切换";
        return result;
    }
    if (current.m_eStatus != LineageProjectionStatus::kOk) {
        result.m_eStatus = current.m_eStatus;
        result.m_strMessage = current.m_strMessage;
        return result;
    }
    if (current.m_selector.m_u64CanonicalVisibleGeneration !=
        job.m_identity.m_u64CanonicalVisibleGeneration) {
        result.m_eStatus = LineageProjectionStatus::kCasConflict;
        result.m_strMessage = "选择器 canonical 标签与作业不一致";
        return result;
    }
    if (current.m_selector.m_u64ActiveProjectionGeneration ==
            request.m_u64TargetProjectionGeneration &&
        current.m_selector.m_u64BuildingProjectionGeneration == 0) {
        result.m_eStatus = LineageProjectionStatus::kReplayed;
        result.m_strMessage = "目标代已是可见投影代";
        return result;
    }
    if (current.m_selector.m_u64BuildingProjectionGeneration !=
        request.m_u64TargetProjectionGeneration) {
        result.m_eStatus = LineageProjectionStatus::kCasConflict;
        result.m_strMessage = "选择器 building 代与目标不一致";
        return result;
    }
    if (current.m_selector.m_u64ActiveProjectionGeneration != 0 &&
        request.m_u64TargetProjectionGeneration <=
            current.m_selector.m_u64ActiveProjectionGeneration) {
        result.m_eStatus = LineageProjectionStatus::kCasConflict;
        result.m_strMessage = "finish 目标代必须严格大于旧 active";
        return result;
    }
    const RetireStateRead pendingRetire =
        readRetireRecord(snapshot, request.m_strProjectId);
    if (pendingRetire.m_eStatus == LineageProjectionStatus::kOk) {
        result.m_eStatus = LineageProjectionStatus::kCasConflict;
        result.m_strMessage = "已有待清理退役记录，拒绝再次切换";
        return result;
    }
    if (pendingRetire.m_eStatus != LineageProjectionStatus::kAbsent) {
        result.m_eStatus = pendingRetire.m_eStatus;
        result.m_strMessage = pendingRetire.m_strMessage;
        return result;
    }

    LineageProjectionSelector next = current.m_selector;
    next.m_u64ActiveProjectionGeneration =
        request.m_u64TargetProjectionGeneration;
    next.m_u64BuildingProjectionGeneration = 0;
    const std::string strEncoded = encodeSelectorRecord(request.m_strProjectId, next);
    const std::string strSelectorKey = projectionSelectorKey(request.m_strProjectId);
    if (strEncoded.empty() || strSelectorKey.empty()) {
        result.m_eStatus = LineageProjectionStatus::kInvalidRequest;
        result.m_strMessage = "投影选择器无法编码";
        return result;
    }
    std::vector<MetaState::RawWrite> vLocalWrites;
    if (current.m_selector.m_u64ActiveProjectionGeneration != 0) {
        RetireState retire;
        retire.m_u64RetiredGeneration =
            current.m_selector.m_u64ActiveProjectionGeneration;
        const std::string strEncodedRetire =
            encodeRetireRecord(request.m_strProjectId, retire);
        const std::string strRetireKey =
            projectionRetireKey(request.m_strProjectId);
        if (strEncodedRetire.empty() || strRetireKey.empty()) {
            result.m_eStatus = LineageProjectionStatus::kInvalidRequest;
            result.m_strMessage = "退役记录无法编码";
            return result;
        }
        vLocalWrites.push_back(
            MetaState::rawPut(MetaState::cfMeta(), strRetireKey, strEncodedRetire));
    }
    vLocalWrites.push_back(
        MetaState::rawPut(MetaState::cfMeta(), strSelectorKey, strEncoded));
    result.m_vWrites = std::move(vLocalWrites);
    result.m_eStatus = LineageProjectionStatus::kStored;
    result.m_nRows = current.m_selector.m_u64ActiveProjectionGeneration != 0 ? 2 : 1;
    return result;
}

LineageProjectionRetireResult buildLineageProjectionRetireWrites(
    const MetaStateReadSnapshot &snapshot, const LineageProjectionRetireRequest &request) {
    LineageProjectionRetireResult result;
    if (!isNonEmptyId(request.m_strProjectId) ||
        request.m_u64RetiredGeneration == 0 ||
        request.m_nMaxKeys == 0 ||
        request.m_nMaxKeys > kLineageProjectionMaxPageRows) {
        result.m_eStatus = LineageProjectionStatus::kInvalidRequest;
        result.m_strMessage = "退役请求非法";
        return result;
    }
    if (!snapshot.valid()) {
        result.m_eStatus = LineageProjectionStatus::kReadError;
        result.m_strMessage = "读快照无效";
        return result;
    }
    const std::string strPrefix =
        projectionGenerationPrefix(request.m_strProjectId,
                                   request.m_u64RetiredGeneration);
    if (strPrefix.empty()) {
        result.m_eStatus = LineageProjectionStatus::kInvalidRequest;
        result.m_strMessage = "退役代前缀非法";
        return result;
    }
    if (!request.m_strExpectedAfterKey.empty() &&
        !retireKeyInGenerationPrefix(request.m_strProjectId,
                                     request.m_u64RetiredGeneration,
                                     request.m_strExpectedAfterKey)) {
        result.m_eStatus = LineageProjectionStatus::kInvalidRequest;
        result.m_strMessage = "退役游标不属于目标代前缀";
        return result;
    }

    const LineageProjectionSelectorRead selector =
        readSelectorInternal(snapshot, request.m_strProjectId);
    if (selector.m_eStatus != LineageProjectionStatus::kOk) {
        result.m_eStatus =
            selector.m_eStatus == LineageProjectionStatus::kAbsent
                ? LineageProjectionStatus::kCasConflict
                : selector.m_eStatus;
        result.m_strMessage = selector.m_strMessage.empty()
                                  ? "退役前选择器不可用"
                                  : selector.m_strMessage;
        return result;
    }
    if (selector.m_selector.m_u64ActiveProjectionGeneration == 0 ||
        selector.m_selector.m_u64ActiveProjectionGeneration <=
            request.m_u64RetiredGeneration ||
        selector.m_selector.m_u64ActiveProjectionGeneration ==
            request.m_u64RetiredGeneration ||
        selector.m_selector.m_u64BuildingProjectionGeneration ==
            request.m_u64RetiredGeneration ||
        selector.m_selector.m_u64BuildingProjectionGeneration != 0) {
        result.m_eStatus = LineageProjectionStatus::kCasConflict;
        result.m_strMessage = "退役代必须严格小于 active 且不同于 active/building；building 必须为空";
        return result;
    }

    const RetireStateRead current =
        readRetireRecord(snapshot, request.m_strProjectId);
    if (current.m_eStatus == LineageProjectionStatus::kAbsent) {
        result.m_eStatus = LineageProjectionStatus::kReplayed;
        result.m_strMessage = "退役记录已清理";
        result.m_strNextAfterKey = request.m_strExpectedAfterKey;
        result.m_bComplete = true;
        return result;
    }
    if (current.m_eStatus != LineageProjectionStatus::kOk) {
        result.m_eStatus = current.m_eStatus;
        result.m_strMessage = current.m_strMessage;
        return result;
    }
    if (current.m_state.m_u64RetiredGeneration !=
        request.m_u64RetiredGeneration) {
        result.m_eStatus = LineageProjectionStatus::kCasConflict;
        result.m_strMessage = "退役记录代号与请求不一致";
        return result;
    }
    if ((!current.m_state.m_strAfterKey.empty() &&
         !retireKeyInGenerationPrefix(request.m_strProjectId,
                                      request.m_u64RetiredGeneration,
                                      current.m_state.m_strAfterKey)) ||
        (!current.m_state.m_strLastPageStartKey.empty() &&
         !retireKeyInGenerationPrefix(request.m_strProjectId,
                                      request.m_u64RetiredGeneration,
                                      current.m_state.m_strLastPageStartKey))) {
        result.m_eStatus = LineageProjectionStatus::kMalformedRecord;
        result.m_strMessage = "退役记录游标不属于目标代前缀";
        return result;
    }

    if (current.m_state.m_strAfterKey != request.m_strExpectedAfterKey) {
        if (current.m_state.m_strLastPageStartKey ==
            request.m_strExpectedAfterKey) {
            result.m_eStatus = LineageProjectionStatus::kReplayed;
            result.m_strMessage = "该退役页已应用";
            result.m_strNextAfterKey = current.m_state.m_strAfterKey;
            result.m_bComplete = false;
            result.m_u64DeletedTotal = current.m_state.m_u64DeletedKeys;
            return result;
        }
        result.m_eStatus = LineageProjectionStatus::kCasConflict;
        result.m_strMessage = "退役游标 CAS 不匹配";
        return result;
    }

    const MetaStateReadSnapshot::Page page = snapshot.scan(
        MetaState::cfMeta(), strPrefix, request.m_strExpectedAfterKey,
        request.m_nMaxKeys);
    if (!page.m_bOk) {
        result.m_eStatus = LineageProjectionStatus::kReadError;
        result.m_strMessage = "退役代扫描失败";
        return result;
    }
    for (const MetaStateReadSnapshot::Entry &entry : page.m_vEntries) {
        if (!retireKeyInGenerationPrefix(request.m_strProjectId,
                                         request.m_u64RetiredGeneration,
                                         entry.m_strKey)) {
            result.m_eStatus = LineageProjectionStatus::kMalformedRecord;
            result.m_strMessage = "退役页命中目标代前缀之外的键";
            return result;
        }
    }
    const std::uint64_t u64ThisBatch =
        static_cast<std::uint64_t>(page.m_vEntries.size());
    if (current.m_state.m_u64DeletedKeys >
        std::numeric_limits<std::uint64_t>::max() - u64ThisBatch) {
        result.m_eStatus = LineageProjectionStatus::kInvalidRequest;
        result.m_strMessage = "退役累计计数溢出";
        return result;
    }
    const std::uint64_t u64DeletedTotal =
        current.m_state.m_u64DeletedKeys + u64ThisBatch;
    const std::string strNextAfterKey =
        page.m_vEntries.empty() ? current.m_state.m_strAfterKey
                                : page.m_vEntries.back().m_strKey;

    std::vector<MetaState::RawWrite> vLocalWrites;
    for (const MetaStateReadSnapshot::Entry &entry : page.m_vEntries) {
        vLocalWrites.push_back(
            MetaState::rawDelete(MetaState::cfMeta(), entry.m_strKey));
    }
    if (page.m_bTruncated) {
        RetireState next = current.m_state;
        next.m_strAfterKey = strNextAfterKey;
        next.m_strLastPageStartKey = request.m_strExpectedAfterKey;
        next.m_u64DeletedKeys = u64DeletedTotal;
        const std::string strEncoded =
            encodeRetireRecord(request.m_strProjectId, next);
        const std::string strRetireKey =
            projectionRetireKey(request.m_strProjectId);
        if (strEncoded.empty() || strRetireKey.empty()) {
            result.m_eStatus = LineageProjectionStatus::kInvalidRequest;
            result.m_strMessage = "退役记录无法编码";
            return result;
        }
        vLocalWrites.push_back(
            MetaState::rawPut(MetaState::cfMeta(), strRetireKey, strEncoded));
        result.m_bComplete = false;
    } else {
        const std::string strRetireKey =
            projectionRetireKey(request.m_strProjectId);
        if (strRetireKey.empty()) {
            result.m_eStatus = LineageProjectionStatus::kInvalidRequest;
            result.m_strMessage = "退役记录键非法";
            return result;
        }
        vLocalWrites.push_back(
            MetaState::rawDelete(MetaState::cfMeta(), strRetireKey));
        result.m_bComplete = true;
    }

    result.m_vWrites = std::move(vLocalWrites);
    result.m_eStatus = LineageProjectionStatus::kStored;
    result.m_strNextAfterKey = strNextAfterKey;
    result.m_nDeletedThisBatch = page.m_vEntries.size();
    result.m_u64DeletedTotal = u64DeletedTotal;
    return result;
}

}  // namespace sp::engine::lineage_projection
