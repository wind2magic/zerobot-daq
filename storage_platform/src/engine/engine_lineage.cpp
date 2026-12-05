/**
 * @file engine_lineage.cpp
 * @brief cv=11 血缘命令的 apply 与引擎读取入口。
 *
 * 约束：
 *   - apply 只依赖命令载荷与状态机内容，不读时钟、文件、网络或本机配置。
 *   - 功能开关、事实批次与报告发布都整批提交；失败返回 storage_failure，不推进 lastApplied。
 *   - 查询在引擎侧冻结登记水位后构图；报告正文与摘要一次发布，导出与清理读取同一份记录。
 */

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "common/crypto.h"
#include "common/log.h"
#include "common/timeutil.h"
#include "engine/command.h"
#include "engine/distributed_engine.h"
#include "engine/engine_internal.h"
#include "engine/keycodec.h"
#include "engine/lineage.h"
#include "engine/lineage_adapters.h"
#include "engine/lineage_auth.h"
#include "engine/lineage_external.h"
#include "engine/lineage_import.h"
#include "engine/lineage_query.h"
#include "engine/lineage_store.h"
#include "engine/metastate.h"
#include "engine/metastate_internal.h"

namespace sp::engine {
namespace {

/**
 * @brief 外部调用身份；缺 user 或会话返回 nullopt，绝不隐式降为 internal。
 *
 * @param strPermission 仅作记录；apply 按 op 重新派生必需权限。
 */
std::optional<Json> lineageUserAuth(const std::string &strProjectId, const std::string &strUserId,
                                    const std::string &strSessionDigest,
                                    const std::string &strPermission) {
    if (strUserId.empty() || strSessionDigest.empty()) {
        return std::nullopt;
    }
    return lineage::makeAuth(strProjectId, lineage::kActorUser, strUserId, strSessionDigest,
                             strPermission, 0, epochMsNow());
}

/** @brief 内部投影身份。 */
Json lineageInternalAuth(const std::string &strProjectId) {
    return lineage::makeAuth(strProjectId, lineage::kActorInternal, std::string(), std::string(),
                             std::string(), 0, 0);
}

/** @brief 缺凭据的统一响应。 */
EngineResult lineageAuthRequired() {
    return {401, {{"error", {{"code", "authentication_required"},
                             {"message", "血缘写操作需要登录会话"}}}}};
}

/** @brief 查询预算（与 capability.limits 一致）。 */
inline constexpr size_t kMaxScanEdges = 100000;
inline constexpr int64_t kQueryTimeoutMs = 2000;
inline constexpr size_t kMaxReportBytes = 16777216;
inline constexpr size_t kMaxReportsPerProject = 10000;
inline constexpr size_t kMaxActiveImportsPerProject = 1000;

/** @brief 读权限：查询与导出。 */
inline constexpr char kLineageReadPermission[] = "data.read";
/** @brief 管理权限：导入、purge、矛盾处理、补登记、重建、开关。 */
inline constexpr char kLineageManagePermission[] = "data.manage";


constexpr size_t kDefaultQueryLimit = 50;
constexpr size_t kMaxQueryLimit = 200;
constexpr size_t kDefaultMaxDepth = 16;
constexpr size_t kHardMaxDepth = 32;
constexpr size_t kDefaultMaxNodes = 1000;
constexpr size_t kHardMaxNodes = 5000;
constexpr size_t kDefaultMaxEdges = 5000;
constexpr size_t kHardMaxEdges = 20000;

EngineResult lineageError(int nStatus, const std::string &strCode, const std::string &strMessage,
                          Json jsDetails = Json::object()) {
    Json jsError = {{"code", strCode}, {"message", strMessage}};
    if (!jsDetails.empty()) {
        jsError["details"] = std::move(jsDetails);
    }
    return {nStatus, {{"error", std::move(jsError)}}};
}

bool isLowerHexText(const std::string &strValue, size_t nLength) {
    if (strValue.size() != nLength) {
        return false;
    }
    for (const char cChar : strValue) {
        if (!((cChar >= '0' && cChar <= '9') || (cChar >= 'a' && cChar <= 'f'))) {
            return false;
        }
    }
    return true;
}

/** @brief 固定实体引用的 id/version/digest 三元组；用于查询时核对派生端点 pin。 */
struct PinnedRef {
    std::string m_strId;
    uint64_t m_u64Version = 0;
    std::string m_strDigest;
};

bool readNonNegativeUint(const Json &jsValue, uint64_t &u64Out) {
    if (jsValue.is_number_unsigned()) {
        u64Out = jsValue.get<uint64_t>();
        return true;
    }
    if (jsValue.is_number_integer()) {
        const int64_t i64Value = jsValue.get<int64_t>();
        if (i64Value < 0) {
            return false;
        }
        u64Out = static_cast<uint64_t>(i64Value);
        return true;
    }
    return false;
}

/** @brief 严格 typed entity_ref：只接受 kind/id/version/digest，不用 source_ref 别名。 */
bool readTypedPinnedRef(const Json &jsRef, const char *szKind, PinnedRef &out) {
    out = PinnedRef{};
    if (!jsRef.is_object() || jsRef.value("kind", "") != szKind) {
        return false;
    }
    const auto iterId = jsRef.find("id");
    const auto iterVersion = jsRef.find("version");
    const auto iterDigest = jsRef.find("digest");
    if (iterId == jsRef.end() || !iterId->is_string() ||
        !isLowerHexText(iterId->get<std::string>(), 32) || iterVersion == jsRef.end() ||
        iterDigest == jsRef.end() || !iterDigest->is_string() ||
        !isLowerHexText(iterDigest->get<std::string>(), 64)) {
        return false;
    }
    uint64_t u64Version = 0;
    if (!readNonNegativeUint(*iterVersion, u64Version) || u64Version == 0) {
        return false;
    }
    out.m_strId = iterId->get<std::string>();
    out.m_u64Version = u64Version;
    out.m_strDigest = iterDigest->get<std::string>();
    return true;
}

bool samePinnedRef(const PinnedRef &left, const PinnedRef &right) {
    return left.m_strId == right.m_strId && left.m_u64Version == right.m_u64Version &&
           left.m_strDigest == right.m_strDigest;
}

EngineResult translateLineageCommit(const std::optional<std::string> &optResult,
                                    const std::string &strWhat) {
    if (!optResult.has_value()) {
        return lineageError(503, "database_unavailable", strWhat + "：提交失败，请重试");
    }
    try {
        const Json jsResult = parseJsonStrict(*optResult, strWhat);
        if (jsResult.value("ok", false)) {
            return {200, jsResult.value("response", Json::object())};
        }
        const std::string strCode = jsResult.value("code", std::string("lineage_command_failed"));
        int nStatus = 500;
        if (strCode == "invalid_request") {
            nStatus = 422;
        } else if (strCode == "lineage_revision_conflict" ||
                   strCode == "idempotency_conflict") {
            nStatus = 409;
        } else if (strCode == "not_found") {
            nStatus = 404;
        } else if (strCode == "invalid_state") {
            nStatus = 409;
        } else if (strCode == "forbidden") {
            nStatus = 403;
        } else if (strCode == "database_unavailable") {
            nStatus = 503;
        } else if (strCode == "cluster_version_too_old" ||
                   strCode == "predecessor_conf_in_flight" ||
                   strCode == "lineage_quota_reconciling") {
            // 版本门控/在途配置/分页校正都是"当前不可提交、稍后重试"，保留错误码。
            nStatus = 503;
        } else if (strCode == "lineage_quota_exceeded") {
            nStatus = 429;
        } else if (strCode == "lineage_purge_upgrade_required") {
            nStatus = 409;
        }
        return lineageError(nStatus, strCode, jsResult.value("message", std::string()));
    } catch (const std::exception &) {
        return lineageError(503, "database_unavailable", strWhat + "：结果不可解析");
    }
}

Json capabilityLimits() {
    return {
        {"max_depth_default", 16},      {"max_depth", 32},
        {"max_nodes_default", 1000},    {"max_nodes", 5000},
        {"max_edges_default", 5000},    {"max_edges", 20000},
        {"max_scan_edges", 100000},     {"query_timeout_ms", 2000},
        {"max_report_bytes", 16777216}, {"max_index_bytes", 8388608},
        {"max_records_per_import", 10000},
    };
}

Json supportedKinds() {
    return Json::array({"episode", "run", "snapshot", "review", "evaluation", "candidate",
                        "release", "runtime", "deployment", "service", "package",
                        "derived_episode", "annotation", "qc", "checkpoint"});
}

Json purposeValues() {
    return Json::array({"source", "snapshot", "declared", "train", "val", "test", "deployment",
                        "runtime"});
}

std::string queryRecordKey(const std::string &strProjectId, const std::string &strQueryId) {
    return "lineage/query/" + encodeSegment(strProjectId) + "/" + strQueryId;
}

std::optional<Json> readQueryRecord(MetaState &meta, const std::string &strProjectId,
                                    const std::string &strQueryId) {
    const auto optValue =
        meta.getGeneric(metastate_detail::kCfMeta, queryRecordKey(strProjectId, strQueryId));
    if (!optValue.has_value()) {
        return std::nullopt;
    }
    try {
        return parseJsonStrict(*optValue, "血缘报告记录");
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

bool readOptionalSize(const Json &jsRequest, const char *szKey, size_t nDefault, size_t nHardMax,
                      size_t &nOut, std::string &strError) {
    nOut = nDefault;
    const auto iter = jsRequest.find(szKey);
    if (iter == jsRequest.end()) {
        return true;
    }
    if (!iter->is_number_unsigned() && !iter->is_number_integer()) {
        strError = std::string(szKey) + " 必须是非负整数";
        return false;
    }
    if (iter->is_number_integer() && iter->get<int64_t>() < 0) {
        strError = std::string(szKey) + " 必须是非负整数";
        return false;
    }
    const uint64_t u64Value = iter->is_number_unsigned()
                                  ? iter->get<uint64_t>()
                                  : static_cast<uint64_t>(iter->get<int64_t>());
    if (u64Value > nHardMax) {
        strError = std::string(szKey) + " 超过硬上限";
        return false;
    }
    nOut = static_cast<size_t>(u64Value);
    return true;
}

bool readPurposes(const Json &jsRequest, std::vector<std::string> &vPurposes,
                  std::string &strError) {
    std::vector<std::string> vAllowed;
    for (const Json &jsValue : purposeValues()) {
        vAllowed.push_back(jsValue.get<std::string>());
    }
    const auto iter = jsRequest.find("purposes");
    if (iter == jsRequest.end()) {
        vPurposes = vAllowed;
        return true;
    }
    if (!iter->is_array() || iter->empty() || iter->size() > vAllowed.size()) {
        strError = "purposes 必须是 1..8 个非空数组";
        return false;
    }
    vPurposes.clear();
    for (const Json &jsValue : *iter) {
        if (!jsValue.is_string()) {
            strError = "purposes 的元素必须是字符串";
            return false;
        }
        const std::string strPurpose = jsValue.get<std::string>();
        if (std::find(vAllowed.begin(), vAllowed.end(), strPurpose) == vAllowed.end()) {
            strError = "未知 purpose：" + strPurpose;
            return false;
        }
        if (std::find(vPurposes.begin(), vPurposes.end(), strPurpose) != vPurposes.end()) {
            strError = "purposes 重复";
            return false;
        }
        vPurposes.push_back(strPurpose);
    }
    return true;
}

Json availabilityOverlayNow() {
    return {{"checked_at", nowRfc3339()}, {"items", Json::array()}};
}

Json availabilityOverlay(MetaState &meta, const std::string &strProjectId,
                         const std::vector<std::string> &vEvidenceIds) {
    std::vector<std::string> vUnique;
    for (const std::string &strEvidence : vEvidenceIds) {
        if (!strEvidence.empty() &&
            std::find(vUnique.begin(), vUnique.end(), strEvidence) == vUnique.end()) {
            vUnique.push_back(strEvidence);
        }
    }
    Json jsItems = Json::array();
    if (!vUnique.empty()) {
        lineage::LineageStore store(meta);
        std::vector<Json> vFacts;
        if (!store.listFacts(strProjectId, vFacts)) {
            return {{"checked_at", nowRfc3339()}, {"items", Json::array()}};
        }
        std::map<std::string, Json> mapFacts;
        for (const Json &jsFact : vFacts) {
            std::string strProducer = jsFact.contains("producer")
                                          ? jsFact["producer"].value("component", "")
                                          : "";
            if (strProducer.empty()) {
                strProducer = "platform/" + jsFact.value("record_type", "");
            }
            mapFacts[lineage::evidenceId(strProjectId, strProducer,
                                         jsFact.value("record_id", ""),
                                         jsFact.value("record_sha256", ""))] = jsFact;
        }
        for (const std::string &strEvidence : vUnique) {
            if (jsItems.size() >= 20000) {
                break;
            }
            const auto iterFact = mapFacts.find(strEvidence);
            if (iterFact == mapFacts.end()) {
                jsItems.push_back({{"evidence_id", strEvidence},
                                   {"state", "missing"},
                                   {"reason", nullptr}});
                continue;
            }
            Json jsSourceRef = nullptr;
            if (iterFact->second.contains("payload") &&
                iterFact->second["payload"].is_object() &&
                iterFact->second["payload"].contains("source_ref")) {
                jsSourceRef = iterFact->second["payload"]["source_ref"];
            }
            std::string strState = "available";
            Json jsReason;
            if (jsSourceRef.is_object() && jsSourceRef.contains("package_id") &&
                jsSourceRef.contains("version")) {
                const std::string strPackageId = jsSourceRef.value("package_id", "");
                const auto iterVersion = jsSourceRef.find("version");
                uint64_t u64Version = 0;
                if (iterVersion->is_number_unsigned()) {
                    u64Version = iterVersion->get<uint64_t>();
                } else if (iterVersion->is_number_integer()) {
                    u64Version = static_cast<uint64_t>(iterVersion->get<int64_t>());
                }
                const auto optVersion = meta.getPackageVersion(strPackageId, u64Version);
                if (!optVersion.has_value()) {
                    strState = "deleted";
                    jsReason = "SOURCE_VERSION_MISSING";
                } else {
                    try {
                        const Json jsVersion = parseJsonStrict(*optVersion, "package version");
                        if (jsVersion.value("state", "") == "DELETED") {
                            strState = "deleted";
                            jsReason = "SOURCE_VERSION_DELETED";
                        }
                    } catch (const std::exception &) {
                        strState = "unreadable";
                        jsReason = "SOURCE_VERSION_UNREADABLE";
                    }
                }
            }
            jsItems.push_back(
                {{"evidence_id", strEvidence}, {"state", strState}, {"reason", jsReason}});
        }
    }
    return {{"checked_at", nowRfc3339()}, {"items", jsItems}};
}

Json buildReport(const std::string &strProjectId, const std::string &strDirection,
                 const Json &jsRoot, const Json &jsPurposes, uint64_t u64AsOf,
                 const std::string &strObservedAt, const lineage::QueryResult &result) {
    Json jsNodes = Json::array();
    for (const lineage::QueryNode &node : result.m_vNodes) {
        jsNodes.push_back({{"node_id", node.m_strNodeId},
                           {"ref", node.m_jsRef},
                           {"state", node.m_strState}});
    }
    Json jsEdges = Json::array();
    for (const lineage::QueryEdge &edge : result.m_vEdges) {
        jsEdges.push_back({{"relation_id", edge.m_strRelationId},
                           {"type", edge.m_strType},
                           {"from_node_id", edge.m_strFromNodeId},
                           {"to_node_id", edge.m_strToNodeId},
                           {"evidence_ids", edge.m_vEvidenceIds},
                           {"fact_sha256", edge.m_strFactSha256},
                           {"scope", edge.m_strScope},
                           {"input_roles", edge.m_vInputRoles},
                           {"valid_from_seq", edge.m_u64ValidFromSeq},
                           {"valid_to_seq", edge.m_jsValidToSeq}});
    }
    Json jsGaps = Json::array();
    for (const Json &jsGap : result.m_vGaps) {
        jsGaps.push_back(jsGap);
    }
    Json jsImpacts = Json::array();
    for (const lineage::QueryImpact &impact : result.m_vImpacts) {
        jsImpacts.push_back(
            {{"entity", impact.m_jsRef},
             {"classification", impact.m_state.m_strClassification},
             {"training_basis", impact.m_state.m_strTrainingBasis},
             {"runtime_basis", impact.m_state.m_strRuntimeBasis},
             {"is_inherited", impact.m_state.m_bInherited},
             {"input_roles", impact.m_state.m_vInputRoles},
             {"path", impact.m_vPathRelationIds},
             {"evidence_ids", impact.m_vEvidenceIds},
             {"gap_codes", impact.m_vGapCodes}});
    }
    const Json jsCounts = {{"nodes", result.m_counts.m_nNodes},
                           {"edges", result.m_counts.m_nEdges},
                           {"gaps", result.m_counts.m_nGaps},
                           {"impacts", result.m_counts.m_nImpacts}};
    const Json jsCoverage = {
        {"scope", result.m_coverage.m_strScope},
        {"native_backfill_state", result.m_coverage.m_strNativeBackfillState},
        {"usage", result.m_coverage.m_strUsage},
        {"known_training_members", result.m_coverage.m_u64KnownTrainingMembers},
        {"confirmed_training_members",
         result.m_coverage.m_bHasConfirmedTrainingMembers
             ? Json(result.m_coverage.m_u64ConfirmedTrainingMembers)
             : Json(nullptr)},
        {"unconfirmed_training_members",
         result.m_coverage.m_bHasUnconfirmedTrainingMembers
             ? Json(result.m_coverage.m_u64UnconfirmedTrainingMembers)
             : Json(nullptr)},
        {"reasons", result.m_coverage.m_vReasons},
    };
    return {
        {"schema_version", 1},
        {"query_id", ""},
        {"project_id", strProjectId},
        {"direction", strDirection},
        {"root", jsRoot},
        {"purposes", jsPurposes},
        {"as_of_registration_seq", u64AsOf},
        {"observed_at", strObservedAt},
        {"nodes", jsNodes},
        {"edges", jsEdges},
        {"gaps", jsGaps},
        {"impacts", jsImpacts},
        {"coverage", jsCoverage},
        {"counts", jsCounts},
        {"truncated", result.m_bTruncated},
        {"truncation_reasons", result.m_vTruncationReasons},
    };
}

/** @brief POST 首次响应与幂等重放共用：冻结空 overlay 的 checked_at 为报告 observed_at。 */
void freezeQueryPostOverlay(Json &jsPage) {
    jsPage["availability_overlay"] = {
        {"checked_at", jsPage.value("observed_at", std::string())},
        {"items", Json::array()}};
}

bool buildPage(const Json &jsReport, const std::string &strReportSha, size_t nLimit,
               const std::string &strCursor, Json &jsPage, std::string &strError) {
    size_t nOffset = 0;
    if (!strCursor.empty()) {
        try {
            nOffset = static_cast<size_t>(std::stoull(strCursor));
        } catch (const std::exception &) {
            strError = "cursor 非法";
            return false;
        }
    }
    const Json &jsNodes = jsReport["nodes"];
    const Json &jsEdges = jsReport["edges"];
    const Json &jsGaps = jsReport["gaps"];
    const Json &jsImpacts = jsReport["impacts"];
    const size_t nTotal = jsNodes.size() + jsEdges.size() + jsGaps.size() + jsImpacts.size();
    if (nOffset > nTotal) {
        strError = "cursor 越界";
        return false;
    }
    const size_t nEnd = std::min(nOffset + nLimit, nTotal);
    Json jsPageNodes = Json::array();
    Json jsPageEdges = Json::array();
    Json jsPageGaps = Json::array();
    Json jsPageImpacts = Json::array();
    size_t nBase = 0;
    const auto fnTake = [&](const Json &jsSource, Json &jsTarget) {
        const size_t nCategorySize = jsSource.size();
        for (size_t nIndex = 0; nIndex < nCategorySize; ++nIndex) {
            const size_t nAbsolute = nBase + nIndex;
            if (nAbsolute >= nOffset && nAbsolute < nEnd) {
                jsTarget.push_back(jsSource[nIndex]);
            }
        }
        nBase += nCategorySize;
    };
    fnTake(jsNodes, jsPageNodes);
    fnTake(jsEdges, jsPageEdges);
    fnTake(jsGaps, jsPageGaps);
    fnTake(jsImpacts, jsPageImpacts);
    jsPage = {{"query_id", jsReport["query_id"]},
              {"project_id", jsReport["project_id"]},
              {"direction", jsReport["direction"]},
              {"root", jsReport["root"]},
              {"purposes", jsReport["purposes"]},
              {"as_of_registration_seq", jsReport["as_of_registration_seq"]},
              {"observed_at", jsReport["observed_at"]},
              {"nodes", jsPageNodes},
              {"edges", jsPageEdges},
              {"gaps", jsPageGaps},
              {"impacts", jsPageImpacts},
              {"coverage", jsReport["coverage"]},
              {"counts", jsReport["counts"]},
              {"truncated", jsReport["truncated"]},
              {"truncation_reasons", jsReport["truncation_reasons"]},
              {"revision", 1},
              {"report_sha256", strReportSha},
              {"next_cursor", nEnd < nTotal ? Json(std::to_string(nEnd)) : Json(nullptr)},
              {"has_next_page", nEnd < nTotal},
              {"availability_overlay", availabilityOverlayNow()}};
    return true;
}

std::string csvCell(const std::string &strValue) {
    bool bDangerous = !strValue.empty() && (strValue[0] == '=' || strValue[0] == '+' ||
                                            strValue[0] == '-' || strValue[0] == '@');
    for (const char cChar : strValue) {
        const unsigned char uChar = static_cast<unsigned char>(cChar);
        if (uChar < 0x20 && cChar != '\t') {
            bDangerous = true;
        }
    }
    std::string strEscaped;
    if (bDangerous) {
        strEscaped.push_back('\'');
    }
    for (const char cChar : strValue) {
        if (cChar == '"') {
            strEscaped += "\"\"";
        } else {
            strEscaped.push_back(cChar);
        }
    }
    return "\"" + strEscaped + "\"";
}

const char *kCsvHeader =
    "row_type,query_id,as_of_registration_seq,observed_at,entity_json,classification,"
    "training_basis,runtime_basis,is_inherited,path_json,evidence_ids_json,gap_codes_json,"
    "truncated,truncation_reasons_json";

}  // namespace


namespace {

/** @brief 公开 import_task 只保留契约字段；内部字段（epoch/lease/路径）另存。 */
Json publicImportTask(const Json &jsTask) {
    static const char *kDrop[] = {"epoch",       "lease_until", "lease_until_ms",
                                  "index_path",  "index_sha256", "transfer_manifest_path",
                                  "transfer_manifest_sha256"};
    Json jsOut = jsTask;
    for (const char *pszKey : kDrop) {
        jsOut.erase(pszKey);
    }
    return jsOut;
}

std::string importKey(const std::string &strProjectId, const std::string &strImportId) {
    return "lineage/import/" + encodeSegment(strProjectId) + "/" + strImportId;
}

std::string itemKey(const std::string &strProjectId, const std::string &strImportId,
                    size_t nOrdinal) {
    std::string strOrdinal = std::to_string(nOrdinal);
    while (strOrdinal.size() < 6) {
        strOrdinal.insert(strOrdinal.begin(), '0');
    }
    return "lineage/item/" + encodeSegment(strProjectId) + "/" + strImportId + "/" + strOrdinal;
}

std::string quotaKey(const std::string &strProjectId) {
    return "lineage/quota/" + encodeSegment(strProjectId);
}

std::string quotaReconcileKey(const std::string &strProjectId) {
    return "lineage/quota_reconcile/" + encodeSegment(strProjectId);
}

// 退役 building 代回收游标。独立记录：prepare/finish 会用新对象覆盖
// `lineage/generation/<p>`，若把游标塞在 generation 记录里会被旧路径静默丢弃。
std::string generationReclaimKey(const std::string &strProjectId) {
    return "lineage/generation_reclaim/" + encodeSegment(strProjectId);
}

/** @brief 读配额计数（缺省 0）。 */
Json readQuota(MetaState &meta, const std::string &strProjectId) {
    const auto optRaw = meta.getGeneric(metastate_detail::kCfMeta, quotaKey(strProjectId));
    if (!optRaw.has_value()) {
        return Json{{"reports", 0}, {"active_imports", 0}};
    }
    try {
        Json jsQuota = parseJsonStrict(*optRaw, "lineage quota");
        if (!jsQuota.is_object()) {
            jsQuota = Json{{"reports", 0}, {"active_imports", 0}};
        }
        return jsQuota;
    } catch (const std::exception &) {
        return Json{{"reports", 0}, {"active_imports", 0}};
    }
}

std::string importMetaKey(const std::string &strProjectId, const std::string &strImportId) {
    return "lineage/import_meta/" + encodeSegment(strProjectId) + "/" + strImportId;
}

// ---- cv24 维护族常量 ----
// 新租约固定 120s，距到期 30s 起由 Leader 心跳续期；旧 cv11 claim 的 60s 一次性租约不变。
inline constexpr uint64_t kLineageLeaseMs = 120000;
inline constexpr uint64_t kLineageLeaseRenewBeforeMs = 30000;
// 同一租约最多续期 3 次：防止活着的 Leader 对卡死任务无限续租，永久阻止接管。
inline constexpr uint64_t kLineageLeaseMaxRenewals = 3;
// 单次维护命令最多回收的 building staging 键数（有界内存与写批）。
inline constexpr uint64_t kLineageReclaimDefaultMaxKeys = 512;
inline constexpr uint64_t kLineageReclaimMaxKeysLimit = 2048;
// 报告配额校正按页推进，避免历史墓碑无限增长导致永久失败。每页 1024 键，命令有界。
inline constexpr uint64_t kLineageReportReconcilePage = 1024;

/**
 * @brief 读当前 generation.building 指针（null/缺省/0 均为 0）；形状非法返回 false。
 */
bool readBuildingPointer(MetaState &meta, const std::string &strProjectId, uint64_t &u64Building) {
    u64Building = 0;
    const auto optRaw = meta.getGeneric(
        metastate_detail::kCfMeta, "lineage/generation/" + encodeSegment(strProjectId));
    if (!optRaw.has_value()) {
        return true;
    }
    Json jsGen;
    try {
        jsGen = parseJsonStrict(*optRaw, "lineage generation");
    } catch (const std::exception &) {
        return false;
    }
    if (!jsGen.is_object()) {
        return false;
    }
    const auto iter = jsGen.find("building");
    if (iter == jsGen.end() || iter->is_null()) {
        return true;
    }
    if (iter->is_number_unsigned()) {
        u64Building = iter->get<uint64_t>();
        return true;
    }
    if (iter->is_number_integer()) {
        const int64_t i64Value = iter->get<int64_t>();
        if (i64Value < 0) {
            return false;
        }
        u64Building = static_cast<uint64_t>(i64Value);
        return true;
    }
    return false;
}

/**
 * @brief cv24 清理后写入的 per-project 重建围栏标记是否存在。
 *
 * 旧状态（从未发生过 cv24 回收）没有该标记，cv11 重建阶段必须保持原始语义；只有 cv24
 * 写入过标记后，延迟/旧 writer 的 prepare/process/finish 才被新结构围栏约束。
 */
bool hasCv24RebuildFence(MetaState &meta, const std::string &strProjectId) {
    return meta.getGeneric(metastate_detail::kCfMeta,
                           "lineage/rebuild_fence/" + encodeSegment(strProjectId))
        .has_value();
}

/**
 * @brief 读 generation 指针；返回 false 表示记录损坏或形状非法。
 */
bool readGenerationRecord(MetaState &meta, const std::string &strProjectId, Json &jsGeneration,
                          bool &bHasRecord) {    const auto optRaw = meta.getGeneric(
        metastate_detail::kCfMeta, "lineage/generation/" + encodeSegment(strProjectId));
    bHasRecord = optRaw.has_value();
    if (!optRaw.has_value()) {
        jsGeneration = Json{{"active", 1}, {"building", nullptr}, {"reclaimed_through", 0}};
        return true;
    }
    Json jsParsed;
    try {
        jsParsed = parseJsonStrict(*optRaw, "lineage generation");
    } catch (const std::exception &) {
        return false;
    }
    if (!jsParsed.is_object()) {
        return false;
    }
    const auto iterActive = jsParsed.find("active");
    if (iterActive != jsParsed.end() &&
        !(iterActive->is_number_unsigned() ||
          (iterActive->is_number_integer() && iterActive->get<int64_t>() >= 0))) {
        return false;
    }
    jsGeneration = jsParsed;
    return true;
}

/**
 * @brief 严格读配额：缺键按 0，**存在但损坏/字段非法时返回 false（fail closed）**。
 *
 * 旧 `readQuota` 在损坏时回落 0，适合历史读路径；维护与 purge 的计数回写不能用它，
 * 否则会把损坏计数当成 0 再覆盖，等于静默丢失配额状态。
 */
bool readQuotaStrict(MetaState &meta, const std::string &strProjectId, Json &jsQuota,
                     std::string &strError) {
    jsQuota = Json{{"reports", 0}, {"active_imports", 0}};
    const auto optRaw = meta.getGeneric(metastate_detail::kCfMeta, quotaKey(strProjectId));
    if (!optRaw.has_value()) {
        return true;
    }
    Json jsParsed;
    try {
        jsParsed = parseJsonStrict(*optRaw, "lineage quota");
    } catch (const std::exception &) {
        strError = "配额记录损坏";
        return false;
    }
    if (!jsParsed.is_object()) {
        strError = "配额记录不是对象";
        return false;
    }
    const auto fnNumber = [&jsParsed, &strError](const char *pszKey, uint64_t &u64Out) -> bool {
        const auto iter = jsParsed.find(pszKey);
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
                strError = std::string("配额字段为负：") + pszKey;
                return false;
            }
            u64Out = static_cast<uint64_t>(i64Value);
            return true;
        }
        strError = std::string("配额字段类型非法：") + pszKey;
        return false;
    };
    uint64_t u64Reports = 0;
    uint64_t u64ActiveImports = 0;
    if (!fnNumber("reports", u64Reports) || !fnNumber("active_imports", u64ActiveImports)) {
        return false;
    }
    jsQuota = jsParsed;
    jsQuota["reports"] = u64Reports;
    jsQuota["active_imports"] = u64ActiveImports;
    return true;
}

std::string itemPrefix(const std::string &strProjectId, const std::string &strImportId) {
    return "lineage/item/" + encodeSegment(strProjectId) + "/" + strImportId + "/";
}

/**
 * @brief 读首次配额校正标记；缺键为未校正，损坏 fail closed。
 * @param bInProgress 输出：当前是否处于跨页校正中（此时 publish/purge 必须被围栏）。
 */
bool readQuotaReconcileMarker(MetaState &meta, const std::string &strProjectId, Json &jsMarker,
                              bool &bPresent, bool &bInProgress, std::string &strError) {
    jsMarker = Json::object();
    bPresent = false;
    bInProgress = false;
    const auto optRaw =
        meta.getGeneric(metastate_detail::kCfMeta, quotaReconcileKey(strProjectId));
    if (!optRaw.has_value()) {
        return true;
    }
    try {
        jsMarker = parseJsonStrict(*optRaw, "lineage quota reconcile");
    } catch (const std::exception &) {
        strError = "配额校正标记损坏";
        return false;
    }
    if (!jsMarker.is_object()) {
        strError = "配额校正标记形状非法";
        return false;
    }
    bPresent = true;
    bInProgress = jsMarker.value("state", "") == "IN_PROGRESS";
    if (!bInProgress && jsMarker.value("state", "") != "DONE") {
        strError = "配额校正标记状态非法";
        return false;
    }
    return true;
}


Json emptyCounts() {
    return {{"accepted", 0},       {"already_received", 0}, {"pending_reference", 0},
            {"invalid", 0},        {"conflict", 0},         {"unsupported", 0},
            {"canceled", 0}};
}

void bumpCount(Json &jsCounts, const std::string &strStatus) {
    if (jsCounts.contains(strStatus) && jsCounts[strStatus].is_number_unsigned()) {
        jsCounts[strStatus] = jsCounts[strStatus].get<uint64_t>() + 1;
    } else if (jsCounts.contains(strStatus)) {
        jsCounts[strStatus] = 1;
    }
}

std::optional<Json> readMetaJson(MetaState &meta, const std::string &strKey) {
    const auto optValue = meta.getGeneric(metastate_detail::kCfMeta, strKey);
    if (!optValue.has_value()) {
        return std::nullopt;
    }
    try {
        return parseJsonStrict(*optValue, strKey);
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

std::string recordShaOf(const lineage::ProjectedRecord &record) {
    const Json jsEnvelope = {
        {"record_type", record.m_strRecordType},
        {"record_id", record.m_strRecordId},
        {"producer",
         {{"component", record.m_strProducerComponent}, {"version", record.m_strProducerVersion}}},
        {"occurred_at", record.m_jsOccurredAt},
        {"event_seq", record.m_jsEventSeq},
        {"correction", record.m_jsCorrection},
        {"payload", record.m_jsPayload},
    };
    return sha256Hex(canonicalJson(jsEnvelope));
}

bool selectPayload(const std::string &strBytes, const Json &jsLocator, Json &jsOut,
                   std::string &strError) {
    const std::string strKind = jsLocator.value("kind", "");
    if (strKind == "jsonl_line") {
        const auto iter = jsLocator.find("value");
        if (iter == jsLocator.end() ||
            !(iter->is_number_unsigned() || iter->is_number_integer())) {
            strError = "jsonl_line 定位非法";
            return false;
        }
        const uint64_t u64Line = iter->is_number_unsigned()
                                     ? iter->get<uint64_t>()
                                     : static_cast<uint64_t>(iter->get<int64_t>());
        if (u64Line == 0) {
            strError = "jsonl_line 从 1 开始";
            return false;
        }
        size_t nStart = 0;
        uint64_t u64Current = 1;
        while (nStart <= strBytes.size()) {
            const size_t nEnd = strBytes.find('\n', nStart);
            const size_t nLength =
                nEnd == std::string::npos ? std::string::npos : nEnd - nStart;
            if (u64Current == u64Line) {
                try {
                    jsOut = parseJsonStrict(strBytes.substr(nStart, nLength), "JSONL 行");
                    return true;
                } catch (const std::exception &) {
                    strError = "JSONL 行不是合法 JSON";
                    return false;
                }
            }
            if (nEnd == std::string::npos) {
                break;
            }
            nStart = nEnd + 1;
            ++u64Current;
        }
        strError = "JSONL 行不存在";
        return false;
    }
    if (strKind != "json_pointer") {
        strError = "未知 locator.kind";
        return false;
    }
    Json jsDocument;
    try {
        jsDocument = parseJsonStrict(strBytes, "来源文件");
    } catch (const std::exception &) {
        strError = "来源文件不是合法 JSON";
        return false;
    }
    const std::string strPointer = jsLocator.value("value", "");
    Json jsCurrent = jsDocument;
    size_t nStart = 0;
    while (nStart < strPointer.size()) {
        const size_t nSlash = strPointer.find('/', nStart + 1);
        const std::string strRaw = strPointer.substr(
            nStart + 1, nSlash == std::string::npos ? std::string::npos : nSlash - nStart - 1);
        std::string strToken;
        for (size_t nIndex = 0; nIndex < strRaw.size(); ++nIndex) {
            if (strRaw[nIndex] == '~' && nIndex + 1 < strRaw.size()) {
                strToken.push_back(strRaw[nIndex + 1] == '0' ? '~' : '/');
                ++nIndex;
            } else {
                strToken.push_back(strRaw[nIndex]);
            }
        }
        if (jsCurrent.is_object()) {
            const auto iter = jsCurrent.find(strToken);
            if (iter == jsCurrent.end()) {
                strError = "JSON Pointer 路径不存在";
                return false;
            }
            jsCurrent = *iter;
        } else if (jsCurrent.is_array()) {
            uint64_t u64Index = 0;
            const auto result =
                std::from_chars(strToken.data(), strToken.data() + strToken.size(), u64Index);
            if (result.ec != std::errc() || result.ptr != strToken.data() + strToken.size() ||
                u64Index >= jsCurrent.size()) {
                strError = "JSON Pointer 数组下标非法";
                return false;
            }
            jsCurrent = jsCurrent[static_cast<size_t>(u64Index)];
        } else {
            strError = "JSON Pointer 不能穿过标量";
            return false;
        }
        if (nSlash == std::string::npos) {
            break;
        }
        nStart = nSlash;
    }
    jsOut = jsCurrent;
    return true;
}

}  // namespace



bool DistributedEngine::lineageOutboxSweep() {
    if (m_meta == nullptr) {
        return false;
    }
    lineage::LineageStore store(*m_meta);
    lineage::FeatureState feature;
    if (!store.readFeature(feature) || !feature.m_bEnabled) {
        return false;
    }
    // 从 outbox 键解析项目：lineage/outbox/<seg(project)>/<id>。
    std::set<std::string> setProjects;
    for (const MetaState::RawEntry &entry :
         m_meta->scanGenericWithKeys(metastate_detail::kCfMeta, "lineage/outbox/")) {
        const std::string strRest = entry.m_strKey.substr(std::string("lineage/outbox/").size());
        const std::size_t nSlash = strRest.find('/');
        if (nSlash == std::string::npos) {
            continue;
        }
        if (const auto optProject = decodeSegment(strRest.substr(0, nSlash));
            optProject.has_value()) {
            setProjects.insert(*optProject);
        }
        if (setProjects.size() >= 3) {
            break;
        }
    }
    bool bDrained = false;
    for (const std::string &strProject : setProjects) {
        if (drainLineageOutbox(strProject) > 0) {
            bDrained = true;
        }
    }
    return bDrained;
}

bool DistributedEngine::lineageImportSweep() {
    if (m_meta == nullptr) {
        return false;
    }
    lineage::LineageStore store(*m_meta);
    lineage::FeatureState feature;
    if (!store.readFeature(feature) || !feature.m_bEnabled) {
        return false;
    }
    const auto tpNow = nowUtc();
    const std::string strNow = formatRfc3339(tpNow);
    size_t nHandled = 0;
    for (const MetaState::RawEntry &entry :
         m_meta->scanGenericWithKeys(metastate_detail::kCfMeta, "lineage/import/")) {
        if (nHandled >= 3) {
            break;
        }
        Json jsTask;
        try {
            jsTask = parseJsonStrict(entry.m_strValue, "import task");
        } catch (const std::exception &) {
            continue;
        }
        if (jsTask.value("state", "") != "QUEUED" && jsTask.value("state", "") != "RUNNING") {
            continue;
        }
        const auto optMeta = readMetaJson(
            *m_meta, importMetaKey(jsTask.value("project_id", ""),
                                   jsTask.value("import_id", "")));
        if (!optMeta.has_value()) {
            continue;
        }
        const Json &jsImportMeta = *optMeta;
        if (jsTask.value("state", "") == "RUNNING" &&
            jsImportMeta.value("lease_until_ms", uint64_t{0}) >
                static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          tpNow.time_since_epoch())
                                          .count())) {
            continue;
        }
        // 只接管创建者已放弃的任务：QUEUED 超过 30 秒仍未被创建请求终结。
        const auto fnStr = [](const Json &js, const char *pszKey) -> std::string {
            const auto iter = js.find(pszKey);
            return (iter != js.end() && iter->is_string()) ? iter->get<std::string>()
                                                           : std::string();
        };
        const auto optCreated = parseRfc3339(fnStr(jsTask, "created_at"));
        if (!optCreated.has_value() ||
            tpNow - *optCreated < std::chrono::seconds(1)) {
            continue;
        }
        const std::string strProjectId = jsTask.value("project_id", "");
        const std::string strImportId = jsTask.value("import_id", "");
        if (strProjectId.empty() || strImportId.size() != 32) {
            continue;
        }
        const Json jsRequest = {
            {"source_ref", jsImportMeta.value("source_ref", Json::object())},
            {"index_path", jsImportMeta.value("index_path", std::string())},
            {"index_sha256", jsImportMeta.value("index_sha256", std::string())},
            {"transfer_manifest_path",
             jsImportMeta.value("transfer_manifest_path", std::string())},
            {"transfer_manifest_sha256",
             jsImportMeta.value("transfer_manifest_sha256", std::string())},
            {"transfer_id", jsImportMeta.value("transfer_id", std::string())}};
        // 先 claim：QUEUED 或租约过期的 RUNNING → RUNNING（epoch+1、attempt+1、租约）。
        const auto i64NowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  tpNow.time_since_epoch())
                                  .count();
        const uint64_t u64EpochBefore = jsImportMeta.value("epoch", uint64_t{1});
        // 领取时一次性捕获本 Leader 任期：后续续期/终结必须仍是同一任期，绝不改用更新任期。
        const uint64_t u64ClaimTerm = m_raft != nullptr ? m_raft->currentTerm() : 0;
        const Json jsClaim = {
            {"import_id", strImportId},
            {"project_id", strProjectId},
            {"revision", jsTask.value("revision", uint64_t{0})},
            {"state", "RUNNING"},
            {"attempt", jsTask.value("attempt", uint64_t{0})},
            {"now_ms", static_cast<uint64_t>(i64NowMs)},
            {"started_at", strNow}};
        const EngineResult claimed = translateLineageCommit(
            commitLineage(cmd::encodeLineageImportState(strProjectId, strImportId, "claim",
                                                        jsClaim, Json(), Json(), u64EpochBefore),
                          lineageInternalAuth(strProjectId)),
            "导入领取");
        if (claimed.m_nStatus != 200) {
            continue;
        }
        const uint64_t u64Epoch = u64EpochBefore + 1;
        const auto optClaimedMeta =
            readMetaJson(*m_meta, importMetaKey(strProjectId, strImportId));
        const uint64_t u64ClaimedAttempt =
            optClaimedMeta.has_value() ? optClaimedMeta->value("attempt", uint64_t{0}) : 0;
        const uint64_t u64LeaseUntil =
            optClaimedMeta.has_value() ? optClaimedMeta->value("lease_until_ms", uint64_t{0}) : 0;
        // 窄心跳：120s 租约，每 15s 唤醒，仅当剩余 <=30s 时续期；最多 3 次续期。
        // 最坏持续约 120s + 3*120s 的租约窗口（每次续期严格延长），之后不再续租，
        // 允许其他 Leader 接管。std::jthread + stop_token：物化抛异常/停机时 RAII 请求
        // 停止并唤醒等待，析构 join，不会因未 join 的可 join 线程触发 std::terminate。
        std::mutex mtxHeartbeat;
        std::condition_variable_any cvHeartbeat;
        bool bLeaseRenewed = false;
        uint64_t u64HeartbeatDeadline = u64LeaseUntil;
        const auto fnStillLeader = [&]() {
            return m_raft != nullptr && m_raft->isLeader() &&
                   m_raft->currentTerm() == u64ClaimTerm;
        };
        std::jthread threadHeartbeat([&](std::stop_token tokenStop) {
            std::unique_lock<std::mutex> lkHeartbeat(mtxHeartbeat);
            while (!tokenStop.stop_requested()) {
                if (cvHeartbeat.wait_for(lkHeartbeat, tokenStop, std::chrono::seconds(15),
                                         [] { return false; })) {
                    // wait_for 在 stop 与超时都返回 false；显式复核 stop，避免取消后立刻心跳。
                    if (tokenStop.stop_requested()) {
                        break;
                    }
                }
                if (tokenStop.stop_requested() || !fnStillLeader()) {
                    break;
                }
                const uint64_t u64Deadline = u64HeartbeatDeadline;
                lkHeartbeat.unlock();
                const uint64_t u64RenewNow = static_cast<uint64_t>(epochMsNow());
                if (u64Deadline != 0 && u64RenewNow < u64Deadline &&
                    u64Deadline - u64RenewNow <= kLineageLeaseRenewBeforeMs) {
                    const EngineResult renewed = translateLineageCommit(
                        commitLineage(
                            cmd::encodeLineageRenewImportLease(
                                strProjectId, strImportId, u64Epoch, u64ClaimedAttempt,
                                u64ClaimTerm, u64RenewNow, kLineageLeaseMs),
                            lineageInternalAuth(strProjectId)),
                        "导入租约续期");
                    if (renewed.m_nStatus == 200) {
                        std::lock_guard<std::mutex> lkState(mtxHeartbeat);
                        u64HeartbeatDeadline =
                            renewed.m_jsBody.value("lease_until_ms", u64HeartbeatDeadline);
                        bLeaseRenewed = true;
                    }
                }
                lkHeartbeat.lock();
            }
        });
        struct HeartbeatScopeGuard {
            std::jthread &m_thread;
            std::condition_variable_any &m_cv;
            ~HeartbeatScopeGuard() {
                m_thread.request_stop();
                m_cv.notify_all();
            }
        } guardHeartbeat{threadHeartbeat, cvHeartbeat};
        const auto fnStopHeartbeat = [&]() {
            threadHeartbeat.request_stop();
            cvHeartbeat.notify_all();
            if (threadHeartbeat.joinable()) {
                threadHeartbeat.join();
            }
        };
        // 终结路径：若本 worker 实际续期过，则走 cv24 带 epoch/attempt/term/截止时间围栏的
        // 终态命令；否则保持 cv11 旧路径（混跑 cv23 未接受 cv24 时不受影响）。
        const auto fnCommitTerminal = [&](const std::string &strOutcome, const Json &jsTaskFinal,
                                          const Json &jsRecords, const Json &jsItems) {
            fnStopHeartbeat();
            // 换主/换任期后不得再用转发的 commit() 终结旧 epoch 的任务：让租约自然过期，
            // 由新 Leader 以更高 epoch 接管。保留原始 claim 任期，不替换为更新任期。
            if (!fnStillLeader()) {
                return std::optional<std::string>(std::nullopt);
            }
            uint64_t u64FinalDeadline = 0;
            bool bRenewed = false;
            {
                std::lock_guard<std::mutex> lkState(mtxHeartbeat);
                u64FinalDeadline = u64HeartbeatDeadline;
                bRenewed = bLeaseRenewed;
            }
            if (bRenewed && u64ClaimedAttempt != 0) {
                return commitLineage(
                    cmd::encodeLineageCompleteImportLease(
                        strProjectId, strImportId, strOutcome, jsTaskFinal, jsRecords, jsItems,
                        u64Epoch, u64ClaimedAttempt, u64ClaimTerm, u64FinalDeadline,
                        static_cast<uint64_t>(epochMsNow())),
                    lineageInternalAuth(strProjectId));
            }
            if (strOutcome == "fail") {
                return commitLineage(
                    cmd::encodeLineageImportState(strProjectId, strImportId, "fail", jsTaskFinal,
                                                  Json(), Json(), u64Epoch),
                    lineageInternalAuth(strProjectId));
            }
            return commitLineage(
                cmd::encodeLineageImportState(strProjectId, strImportId, "finish", jsTaskFinal,
                                              jsRecords, jsItems, u64Epoch),
                lineageInternalAuth(strProjectId));
        };
        Json vRecords = Json::array();
        Json vItems = Json::array();
        std::string strErrorCode;
        std::string strError;
        Json jsFinal = jsTask;
        jsFinal["created_at"] = fnStr(jsTask, "created_at");
        jsFinal["started_at"] = strNow;
        jsFinal["completed_at"] = strNow;
        jsFinal["attempt"] = u64ClaimedAttempt;
        jsFinal["revision"] = jsTask.value("revision", uint64_t{0}) + 1;
        if (!materializeImportTask(strProjectId, jsRequest, vRecords, vItems, strErrorCode,
                                   strError)) {
            jsFinal["state"] = "FAILED";
            jsFinal["last_error_code"] = strErrorCode.empty() ? "IMPORT_FAILED" : strErrorCode;
            (void)fnCommitTerminal("fail", jsFinal, Json(), Json());
            ++nHandled;
            continue;
        }
        // 逐项规范化为 import_item 契约形状（后台路径与 commit 分支一致）。
        bool bItemShapeOk = true;
        for (Json &jsItem : vItems) {
            // 物化层以 planner 生成的 ordinal 标识项（0 基、非负）；finish apply 只认
            // index_ordinal，缺省会被 itemKey 折成 0 而让同批项互相覆盖。此处按契约
            // 显式落 index_ordinal，不设默认值：缺失即视为物化层契约被破坏。
            const auto iterOrdinal = jsItem.find("ordinal");
            if (iterOrdinal == jsItem.end() || !iterOrdinal->is_number_unsigned() ||
                iterOrdinal->get<uint64_t>() > 9999) {
                bItemShapeOk = false;
                break;
            }
            jsItem["index_ordinal"] = iterOrdinal->get<uint64_t>();
            jsItem["import_id"] = strImportId;
            if (!jsItem.contains("status") || !jsItem["status"].is_string()) {
                jsItem["status"] = "invalid";
            }
            if (!jsItem.contains("reason_code")) {
                jsItem["reason_code"] = nullptr;
            }
            const int64_t i64RecordIndex = jsItem.value("record_index", int64_t{-1});
            std::string strSha;
            std::string strEvidence;
            if (i64RecordIndex >= 0 &&
                static_cast<size_t>(i64RecordIndex) < vRecords.size()) {
                const Json &jsRecord = vRecords[static_cast<size_t>(i64RecordIndex)];
                lineage::ProjectedRecord record;
                record.m_strRecordType = jsRecord.value("record_type", "");
                record.m_strRecordId = jsRecord.value("record_id", "");
                record.m_strProducerComponent = jsRecord.value("producer_component", "");
                record.m_strProducerVersion = jsRecord.value("producer_version", "");
                record.m_jsOccurredAt = jsRecord.value("occurred_at", Json());
                record.m_jsEventSeq = jsRecord.value("event_seq", Json());
                record.m_jsCorrection = jsRecord.value("correction", Json());
                record.m_jsPayload = jsRecord.value("payload", Json::object());
                strSha = recordShaOf(record);
                strEvidence = lineage::evidenceId(strProjectId, record.m_strProducerComponent,
                                                  record.m_strRecordId, strSha);
            }
            // 预判接收状态：与 finish apply 内的身份判定一致（同摘要已接收、异摘要冲突）。
            if (jsItem["status"] == "accepted" && !strSha.empty() &&
                i64RecordIndex >= 0 && static_cast<size_t>(i64RecordIndex) < vRecords.size()) {
                const auto optIdentity = store.readIdentity(
                    strProjectId,
                    vRecords[static_cast<size_t>(i64RecordIndex)].value("producer_component",
                                                                        std::string()),
                    vRecords[static_cast<size_t>(i64RecordIndex)].value("record_id",
                                                                        std::string()));
                if (optIdentity.has_value()) {
                    jsItem["status"] =
                        optIdentity->value("record_sha256", std::string()) == strSha
                            ? "already_received"
                            : "conflict";
                }
            }
            jsItem["initial_status"] = jsItem["status"];
            jsItem["record_sha256"] = strSha.empty() ? Json() : Json(strSha);
            jsItem["evidence_id"] = strEvidence.empty() ? Json() : Json(strEvidence);
            jsItem["registration_seq"] = nullptr;
            jsItem["revision"] = 1;
            // record_index 关联已用完；ordinal 已折叠为 index_ordinal。两者都是物化层
            // 临时键，import_item 契约 additionalProperties=false，必须在出厂前擦除。
            jsItem.erase("ordinal");
            jsItem.erase("record_index");
        }
        if (!bItemShapeOk) {
            // 物化层契约被破坏（缺 ordinal）：不推进半成品 item，按失败终结本任务。
            jsFinal["state"] = "FAILED";
            jsFinal["last_error_code"] = "IMPORT_FAILED";
            jsFinal["processed"] = 0;
            jsFinal["total"] = vItems.size();
            (void)fnCommitTerminal("fail", jsFinal, Json(), Json());
            ++nHandled;
            continue;
        }
        // worker 局部：让计数桶以 uint64_t 起算，bumpCount 才会走累加分支。
        // 不改 emptyCounts/bumpCount 语义，也不影响 legacy commit apply 的计数。
        Json jsCounts = emptyCounts();
        for (const char *pszBucket :
             {"accepted", "already_received", "pending_reference", "invalid", "conflict",
              "unsupported", "canceled"}) {
            jsCounts[pszBucket] = uint64_t{0};
        }
        for (const Json &jsItem : vItems) {
            bumpCount(jsCounts, jsItem.value("status", "invalid"));
        }
        const bool bClean = jsCounts["invalid"].get<uint64_t>() == 0 &&
                            jsCounts["unsupported"].get<uint64_t>() == 0 &&
                            jsCounts["conflict"].get<uint64_t>() == 0 &&
                            jsCounts["pending_reference"].get<uint64_t>() == 0;
        jsFinal["state"] = bClean ? "SUCCEEDED" : "PARTIAL";
        jsFinal["processed"] = vItems.size();
        jsFinal["total"] = vItems.size();
        jsFinal["initial_counts"] = jsCounts;
        jsFinal["current_counts"] = jsCounts;
        jsFinal["last_error_code"] = nullptr;
        (void)fnCommitTerminal("finish", jsFinal, vRecords, vItems);
        ++nHandled;
    }
    return nHandled > 0;
}

bool DistributedEngine::lineageMaintenanceSweep() {
    if (m_meta == nullptr) {
        return false;
    }
    lineage::LineageStore store(*m_meta);
    lineage::FeatureState feature;
    if (!store.readFeature(feature) || !feature.m_bEnabled) {
        return false;
    }
    // 有界轮转：每轮最多检查 64 个 generation 键，最多提交 3 个**真正待回收**的项目。
    // 已回收/有在途 building 的项目被跳过，不会占满前 3 个名额；游标推进保证后续项目
    // 在后续轮次得到处理，不会被永久饿死。
    std::vector<std::string> vEligible;
    std::set<std::string> setSeen;
    const MetaState::ScanPage page = m_meta->scanGenericWithKeysFrom(
        metastate_detail::kCfMeta, "lineage/generation/", m_strLineageMaintenanceAfterKey, 64);
    if (page.m_bError) {
        return false;
    }
    for (const MetaState::RawEntry &entry : page.m_vEntries) {
        std::string strProject;
        try {
            const Json jsGen = parseJsonStrict(entry.m_strValue, "lineage generation");
            strProject = jsGen.value("project_id", std::string());
        } catch (const std::exception &) {
            continue;
        }
        if (strProject.empty() || !setSeen.insert(strProject).second) {
            continue;
        }
        Json jsGeneration;
        bool bHasRecord = false;
        if (!readGenerationRecord(*m_meta, strProject, jsGeneration, bHasRecord) ||
            !bHasRecord) {
            continue;
        }
        uint64_t u64Building = 0;
        if (!readBuildingPointer(*m_meta, strProject, u64Building) || u64Building != 0) {
            continue;
        }
        const uint64_t u64Active = jsGeneration.value("active", uint64_t{1});
        const Json jsCursor = readMetaJson(*m_meta, generationReclaimKey(strProject))
                                  .value_or(Json::object());
        const uint64_t u64Through = jsCursor.value("reclaimed_through", uint64_t{0});
        if (u64Through >= u64Active) {
            continue;
        }
        if (vEligible.size() < 3) {
            vEligible.push_back(strProject);
        }
    }
    if (page.m_bTruncated && !page.m_vEntries.empty()) {
        m_strLineageMaintenanceAfterKey = page.m_vEntries.back().m_strKey;
    } else {
        m_strLineageMaintenanceAfterKey.clear();
    }
    const std::string strNow = nowRfc3339();
    bool bSubmitted = false;
    for (const std::string &strProject : vEligible) {
        Json jsGeneration;
        bool bHasRecord = false;
        if (!readGenerationRecord(*m_meta, strProject, jsGeneration, bHasRecord) ||
            !bHasRecord) {
            continue;
        }
        uint64_t u64Building = 0;
        if (!readBuildingPointer(*m_meta, strProject, u64Building) || u64Building != 0) {
            continue;
        }
        const uint64_t u64Active = jsGeneration.value("active", uint64_t{1});
        const Json jsCursor = readMetaJson(*m_meta, generationReclaimKey(strProject))
                                  .value_or(Json::object());
        const uint64_t u64Through = jsCursor.value("reclaimed_through", uint64_t{0});
        if (u64Through >= u64Active) {
            continue;
        }
        const uint64_t u64TermNow = m_raft != nullptr ? m_raft->currentTerm() : 0;
        const EngineResult reclaimed = translateLineageCommit(
            commitLineage(cmd::encodeLineageReclaimGeneration(
                              strProject, u64Through + 1, u64Active, 0, u64TermNow,
                              kLineageReclaimDefaultMaxKeys, strNow),
                          lineageInternalAuth(strProject)),
            "退役代回收");
        if (reclaimed.m_nStatus == 200) {
            bSubmitted = true;
        }
    }
    // 报告配额校正分页续跑：不依赖昂贵的图查询路径，IN_PROGRESS 标记也可由本维护扫描
    // 推进（每轮最多 2 页）。apply 内用实际 apply 索引保证崩溃重放不重复推进。
    const MetaState::ScanPage qpage = m_meta->scanGenericWithKeysFrom(
        metastate_detail::kCfMeta, "lineage/quota_reconcile/", m_strQuotaReconcileAfterKey, 64);
    if (!qpage.m_bError) {
        size_t nReconcileSubmitted = 0;
        for (const MetaState::RawEntry &entry : qpage.m_vEntries) {
            if (nReconcileSubmitted >= 2) {
                break;
            }
            std::string strProject;
            try {
                const Json jsMarker = parseJsonStrict(entry.m_strValue, "quota reconcile marker");
                if (jsMarker.value("state", "") != "IN_PROGRESS") {
                    continue;
                }
                strProject = jsMarker.value("project_id", std::string());
            } catch (const std::exception &) {
                continue;
            }
            if (strProject.empty()) {
                continue;
            }
            const EngineResult continued = translateLineageCommit(
                commitLineage(cmd::encodeLineageReconcileReportQuota(strProject, nowRfc3339(),
                                                                     "maintenance_page"),
                              lineageInternalAuth(strProject)),
                "配额校正续页");
            if (continued.m_nStatus == 200) {
                ++nReconcileSubmitted;
                bSubmitted = true;
            }
        }
        if (qpage.m_bTruncated && !qpage.m_vEntries.empty()) {
            m_strQuotaReconcileAfterKey = qpage.m_vEntries.back().m_strKey;
        } else {
            m_strQuotaReconcileAfterKey.clear();
        }
    }
    return bSubmitted;
}

bool DistributedEngine::lineageReviewSweep() {
    if (m_meta == nullptr) {
        return false;
    }
    lineage::LineageStore store(*m_meta);
    lineage::FeatureState feature;
    if (!store.readFeature(feature) || !feature.m_bEnabled) {
        return false;
    }
    // 从 review 键解析项目：lineage/review/<seg(project)>/<seq>。
    std::set<std::string> setProjects;
    for (const MetaState::RawEntry &entry :
         m_meta->scanGenericWithKeys(metastate_detail::kCfMeta, "lineage/review/")) {
        const std::string strRest = entry.m_strKey.substr(std::string("lineage/review/").size());
        const std::size_t nSlash = strRest.find('/');
        if (nSlash == std::string::npos) {
            continue;
        }
        const auto optProject = decodeSegment(strRest.substr(0, nSlash));
        if (optProject.has_value()) {
            setProjects.insert(*optProject);
        }
        if (setProjects.size() >= 3) {
            break;
        }
    }
    if (setProjects.empty()) {
        return false;
    }
    bool bSubmitted = false;
    for (const std::string &strProject : setProjects) {
        const auto optResult = commitLineage(
            cmd::encodeLineageReviewDrain(strProject, 100, nowRfc3339()),
            lineageInternalAuth(strProject));
        if (optResult.has_value()) {
            bSubmitted = true;
        }
    }
    return bSubmitted;
}

void DistributedEngine::maybeAutoRegisterLineageConversion(const std::string &strProjectId,
                                                          const std::string &strTaskId,
                                                          const std::string &strResultPackageId,
                                                          int nResultVersion) {
    if (m_meta == nullptr || nResultVersion <= 0) {
        return;
    }
    lineage::LineageStore store(*m_meta);
    lineage::FeatureState feature;
    if (!store.readFeature(feature) || !feature.m_bEnabled) {
        return;
    }
    const auto optVersion = m_meta->getPackageVersion(strResultPackageId,
                                                      static_cast<uint64_t>(nResultVersion));
    if (!optVersion.has_value()) {
        return;
    }
    try {
        const Json jsVersion = parseJsonStrict(*optVersion, "package version");
        if (jsVersion.value("state", "") != "PUBLISHED") {
            return;
        }
        Json jsReport;
        std::string strReportSha;
        for (const Json &jsEntry :
             jsVersion.value("manifest", Json::object()).value("entries", Json::array())) {
            if (jsEntry.value("path", "") != "conversion/report.json") {
                continue;
            }
            std::string strBytes;
            if (!readBlobFromMetadata(strProjectId, jsEntry.value("blob_id", ""), strBytes,
                                      8ULL << 20)) {
                return;
            }
            strReportSha = sha256Hex(strBytes);
            jsReport = parseJsonStrict(strBytes, "conversion report");
        }
        if (jsReport.is_null() || strReportSha.empty()) {
            return;
        }
        // 权威来源是成功任务冻结的 source_package_id/source_version；报告的声明只能
        // 与它一致或被补齐，不能反过来覆盖任务记录。
        const auto optTaskRaw = m_meta->getConversion(strTaskId);
        if (!optTaskRaw.has_value()) {
            return;
        }
        const Json jsTask = parseJsonStrict(*optTaskRaw, "conversion task");
        if (jsTask.value("project_id", "") != strProjectId ||
            jsTask.value("state", "") != "SUCCEEDED" ||
            jsTask.value("result_package_id", "") != strResultPackageId ||
            jsTask.value("result_version", 0) != nResultVersion) {
            logWarn("engine.lineage_auto_conversion_task_mismatch",
                    {{"task_id", strTaskId}, {"result_package_id", strResultPackageId}});
            return;
        }
        const std::string strSourcePackageId = jsTask.value("source_package_id", "");
        const int nSourceVersion = jsTask.value("source_version", 0);
        if (strSourcePackageId.empty() || nSourceVersion <= 0) {
            logWarn("engine.lineage_auto_conversion_source_missing",
                    {{"task_id", strTaskId}});
            return;
        }
        const auto optSourceMeta = readPackageMetaStrict(*m_meta, strSourcePackageId);
        if (!optSourceMeta.has_value() ||
            packageFromJson(*optSourceMeta).m_strProjectId != strProjectId) {
            logWarn("engine.lineage_auto_conversion_source_package_invalid",
                    {{"task_id", strTaskId}, {"source_package_id", strSourcePackageId}});
            return;
        }
        const auto optSourceVersion = m_meta->getPackageVersion(
            strSourcePackageId, static_cast<uint64_t>(nSourceVersion));
        if (!optSourceVersion.has_value()) {
            logWarn("engine.lineage_auto_conversion_source_version_missing",
                    {{"task_id", strTaskId},
                     {"source_package_id", strSourcePackageId},
                     {"source_version", nSourceVersion}});
            return;
        }
        const Json jsSourceVersion = parseJsonStrict(*optSourceVersion, "source package version");
        const std::string strSourceDigest = jsSourceVersion.value("manifest_digest", "");
        if (jsSourceVersion.value("state", "") != "PUBLISHED" || strSourceDigest.empty()) {
            logWarn("engine.lineage_auto_conversion_source_version_invalid",
                    {{"task_id", strTaskId}, {"source_package_id", strSourcePackageId}});
            return;
        }
        const Json jsResultRef = {
            {"package_id", strResultPackageId},
            {"version", static_cast<uint64_t>(nResultVersion)},
            {"manifest_digest", jsVersion.value("manifest_digest", "")}};
        const std::string strConverter = jsTask.value("converter", "");
        const bool bHdf5Converter = strConverter == "hdf5-to-lerobot-v3";
        const Json jsTaskSource = {{"package_id", strSourcePackageId},
                                   {"version", static_cast<uint64_t>(nSourceVersion)}};
        // 实际 HDF5 Worker 报告只写 hdf5_path/digest/size；在内存副本中按任务来源补齐
        // package_id/version，不重写已发布报告字节，也不改变报告摘要。
        Json jsPreparedReport;
        std::string strPrepareError;
        if (!lineage::prepareConversionReportSource(jsReport, jsTaskSource, bHdf5Converter,
                                                    jsPreparedReport, strPrepareError)) {
            logWarn("engine.lineage_auto_conversion_source_rejected",
                    {{"task_id", strTaskId}, {"error", strPrepareError}});
            return;
        }
        const Json jsSourceRef = {{"package_id", strSourcePackageId},
                                  {"version", static_cast<uint64_t>(nSourceVersion)},
                                  {"manifest_digest", strSourceDigest}};
        lineage::AdapterContext ctx;
        ctx.m_jsConversionSources = {
            {"state", "SUCCEEDED"}, {"source_ref", jsSourceRef}, {"result_ref", jsResultRef}};
        ctx.m_jsSourceSha256 = {{"conversion/report.json", strReportSha}};
        if (bHdf5Converter) {
            lineage::AdapterContext sourceCtx;
            lineage::OnlineFeedbackSource onlineSource;
            std::string strOnlineError;
            const lineage::OnlineFeedbackStatus eOnline = resolveOnlineFeedbackManifestFromState(
                *m_meta, strProjectId, jsSourceVersion.value("manifest", Json::object()),
                sourceCtx, onlineSource, strOnlineError);
            if (eOnline == lineage::OnlineFeedbackStatus::kResolved &&
                lineage::conversionReportMatchesOnlineFeedbackSource(
                    jsPreparedReport, onlineSource.m_strPath, onlineSource.m_strSha256)) {
                ctx.m_jsEpisodeMap = sourceCtx.m_jsEpisodeMap;
            } else if (eOnline == lineage::OnlineFeedbackStatus::kInvalid) {
                logWarn("engine.lineage_auto_conversion_online_feedback_invalid",
                        {{"task_id", strTaskId}, {"error", strOnlineError}});
            }
        }
        Json jsFact;
        std::string strAdapterError;
        if (!lineage::projectPlatformConversion(jsPreparedReport, {{"result_ref", jsResultRef}},
                                                ctx, jsFact, strAdapterError)) {
            logWarn("engine.lineage_auto_conversion_failed",
                    {{"task_id", strTaskId}, {"error", strAdapterError}});
            return;
        }
        std::string strValidateError;
        if (!lineage::validateNativeFact(jsFact, strValidateError)) {
            logWarn("engine.lineage_auto_conversion_invalid",
                    {{"task_id", strTaskId}, {"error", strValidateError}});
            return;
        }
        EngineResult ingested = lineageIngest(strProjectId, {jsFact});
        if (ingested.m_nStatus != 200) {
            logWarn("engine.lineage_auto_conversion_deferred",
                    {{"task_id", strTaskId}, {"status", ingested.m_nStatus}});
        }
    } catch (const std::exception &ex) {
        logWarn("engine.lineage_auto_conversion_error",
                {{"task_id", strTaskId}, {"error", ex.what()}});
    }
}


size_t DistributedEngine::drainLineageOutbox(const std::string &strProjectId) {
    const std::string strPrefix = "lineage/outbox/" + encodeSegment(strProjectId) + "/";
    std::vector<Json> vFacts;
    Json vIds = Json::array();
    for (const std::string &strValue : m_meta->scanGeneric(metastate_detail::kCfMeta, strPrefix)) {
        try {
            const Json jsEntry = parseJsonStrict(strValue, "lineage outbox");
            if (jsEntry.value("acked", false) || !jsEntry.contains("fact") ||
                !jsEntry["fact"].is_object()) {
                continue;
            }
            vFacts.push_back(jsEntry["fact"]);
            vIds.push_back(jsEntry.value("outbox_id", ""));
            if (vFacts.size() >= 100) {
                break;
            }
        } catch (const std::exception &) {
            continue;
        }
    }
    if (vFacts.empty()) {
        return 0;
    }
    EngineResult ingested = lineageIngest(strProjectId, vFacts);
    if (ingested.m_nStatus != 200) {
        logWarn("engine.lineage_outbox_deferred",
                {{"project_id", strProjectId}, {"status", ingested.m_nStatus}});
        return 0;
    }
    (void)translateLineageCommit(commitLineage(cmd::encodeLineageOutboxAck(strProjectId, vIds),
                                                  lineageInternalAuth(strProjectId)),
                                     "outbox 确认");
    return vFacts.size();
}

void DistributedEngine::maybeAutoRegisterLineagePackage(const std::string &strProjectId,
                                                       const std::string &strPackageId,
                                                       int nVersion) {
    if (m_meta == nullptr || nVersion <= 0) {
        return;
    }
    lineage::LineageStore store(*m_meta);
    lineage::FeatureState feature;
    if (!store.readFeature(feature) || !feature.m_bEnabled) {
        return;
    }
    const auto optMeta = m_meta->getPackageMeta(strPackageId);
    const auto optVersion = m_meta->getPackageVersion(strPackageId,
                                                      static_cast<uint64_t>(nVersion));
    if (!optMeta.has_value() || !optVersion.has_value()) {
        return;
    }
    try {
        const Json jsMeta = parseJsonStrict(*optMeta, "package meta");
        const Json jsVersion = parseJsonStrict(*optVersion, "package version");
        if (jsVersion.value("state", "") != "PUBLISHED") {
            return;
        }
        const Json jsIdentity = {
            {"package_id", jsMeta.value("package_id", "")},
            {"version", jsVersion.value("version", uint64_t{0})},
            {"manifest_digest", jsVersion.value("manifest_digest", "")}};
        lineage::AdapterContext ctx;
        lineage::OnlineFeedbackSource onlineSource;
        std::string strOnlineError;
        const lineage::OnlineFeedbackStatus eOnline = resolveOnlineFeedbackManifestFromState(
            *m_meta, strProjectId, jsVersion.value("manifest", Json::object()), ctx, onlineSource,
            strOnlineError);
        if (eOnline == lineage::OnlineFeedbackStatus::kInvalid) {
            logWarn("engine.lineage_online_feedback_invalid",
                    {{"package_id", strPackageId},
                     {"version", static_cast<uint64_t>(nVersion)},
                     {"error", strOnlineError}});
        }
        Json jsFact;
        std::string strAdapterError;
        if (!lineage::projectPlatformPackage(jsIdentity,
                                             jsVersion.value("manifest", Json::object()), ctx,
                                             jsFact, strAdapterError)) {
            logWarn("engine.lineage_auto_register_failed",
                    {{"project_id", strProjectId}, {"package_id", strPackageId},
                     {"version", nVersion}, {"error", strAdapterError}});
            return;
        }
        std::string strValidateError;
        if (!lineage::validateNativeFact(jsFact, strValidateError)) {
            logWarn("engine.lineage_auto_register_invalid",
                    {{"package_id", strPackageId}, {"error", strValidateError}});
            return;
        }
        EngineResult ingested = lineageIngest(strProjectId, {jsFact});
        if (ingested.m_nStatus != 200) {
            logWarn("engine.lineage_auto_register_deferred",
                    {{"project_id", strProjectId}, {"package_id", strPackageId},
                     {"status", ingested.m_nStatus}});
        }
    } catch (const std::exception &ex) {
        logWarn("engine.lineage_auto_register_error",
                {{"package_id", strPackageId}, {"error", ex.what()}});
    }
}

std::optional<std::string> DistributedEngine::commitLineage(const std::string &strCommand,
                                                          const Json &jsAuth,
                                                          const std::string &strIdempotencyKey,
                                                          const std::string &strIdempotencyFp) {
    Json jsCommand;
    try {
        jsCommand = parseJsonStrict(strCommand, "lineage command");
    } catch (const std::exception &) {
        return std::nullopt;
    }
    if (!jsCommand.is_object()) {
        return std::nullopt;
    }
    jsCommand[lineage::kAuthField] = jsAuth;
    if (!strIdempotencyKey.empty()) {
        jsCommand["lineage_idempotency"] = {{"tenant", "lineage"},
                                            {"key", strIdempotencyKey},
                                            {"fingerprint", strIdempotencyFp}};
    }
    return commit(dumpJson(jsCommand));
}

/**
 * @brief 血缘写命令的授权复核（apply 内唯一入口，先于幂等读取）。
 *
 * - 缺上下文即拒；结构非法即拒。
 * - internal 只允许四类内部投影命令，且项目必须与命令一致。
 * - 外部身份按 op 派生必需权限，忽略命令自带的 permission，实时查会话与授权。
 */
std::optional<std::string> DistributedEngine::authorizeLineageCommand(const Json &jsCmd,
                                                                     const std::string &strOp) {
    const auto iterAuth = jsCmd.find(lineage::kAuthField);
    if (iterAuth == jsCmd.end()) {
        return "authorization_context_missing";
    }
    std::string strAuthError;
    if (!lineage::authWellFormed(*iterAuth, strAuthError)) {
        return "invalid_request";
    }
    const Json &jsAuth = *iterAuth;
    const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
    if (!strProjectId.empty() && jsAuth.value("project_id", "") != strProjectId) {
        return "forbidden";
    }
    const std::string strActorType = jsAuth.value("actor_type", "");
    if (strActorType == lineage::kActorInternal) {
        if (!lineage::internalMayRun(strOp)) {
            return std::string("forbidden");
        }
        return std::nullopt;
    }
    const std::string strRequired = lineage::requiredPermissionFor(strOp);
    if (strRequired.empty()) {
        // 无外部入口的命令不接受外部身份。
        return "forbidden";
    }
    const bool bAllowed =
        workflowActorAllowed(strProjectId, jsAuth.value("user_id", ""),
                                    jsAuth.value("session_digest", ""), strRequired,
                                    jsAuth.value("issued_at_ms", int64_t{0}));
    if (!bAllowed) {
        return std::string("forbidden");
    }
    return std::nullopt;
}

/** @brief internal 执行维护命令前必须绑定已登记任务（项目/状态/epoch）。 */
bool internalTaskBound(MetaState &meta, const Json &jsCmd, const std::string &strProjectId,
                       std::string &strError) {
    const auto iterRef = jsCmd.find("task_ref");
    if (iterRef == jsCmd.end() || !iterRef->is_object()) {
        strError = "内部维护命令缺少 task_ref";
        return false;
    }
    const std::string strTaskId = iterRef->value("maintenance_id", "");
    const auto iterEpoch = iterRef->find("epoch");
    if (strTaskId.size() != 32 || iterEpoch == iterRef->end() ||
        !iterEpoch->is_number_unsigned()) {
        strError = "task_ref 字段非法";
        return false;
    }
    const auto optRaw = meta.getGeneric(metastate_detail::kCfMeta,
                                        "lineage/maintenance/" + encodeSegment(strProjectId) +
                                            "/" + strTaskId);
    if (!optRaw.has_value()) {
        strError = "维护任务未登记";
        return false;
    }
    try {
        const Json jsTask = parseJsonStrict(*optRaw, "maintenance task");
        if (jsTask.value("project_id", "") != strProjectId) {
            strError = "维护任务不属于该项目";
            return false;
        }
        if (jsTask.value("epoch", uint64_t{0}) != iterEpoch->get<uint64_t>()) {
            strError = "维护任务 epoch 已过期";
            return false;
        }
        if (jsTask.value("state", "") == "COMPLETE") {
            strError = "维护任务已完成";
            return false;
        }
    } catch (const std::exception &) {
        strError = "维护任务记录损坏";
        return false;
    }
    return true;
}

std::string DistributedEngine::applyLineageCommand(const Json &jsCmd) {
    // 统一幂等（§9.3）：外部写命令携带 lineage_idempotency{tenant,key,fingerprint}。
    // 命中同指纹回放原状态码与原响应；命中异指纹返回 idempotency_conflict；
    // 首次成功在本 apply 内写记录，与业务写入同一确定性路径。
    // 授权先于幂等：命中缓存也不得绕过撤权与身份复核。
    if (m_meta == nullptr) {
        return applyStorageFailureResult("血缘命令：元数据未打开");
    }
    const std::string strOp = stringOrEmpty(jsCmd, "op");
    if (const auto optDenied = authorizeLineageCommand(jsCmd, strOp);
        optDenied.has_value()) {
        if (*optDenied == "authorization_context_missing") {
            return applyResult(false, *optDenied, "血缘写命令缺少授权上下文", Json::object());
        }
        if (*optDenied == "invalid_request") {
            return applyResult(false, *optDenied, "血缘命令授权上下文非法", Json::object());
        }
        return applyResult(false, "forbidden", "权限或登录在操作生效前已改变", Json::object());
    }
    const auto iterIdem = jsCmd.find("lineage_idempotency");
    if (iterIdem == jsCmd.end() || !iterIdem->is_object()) {
        return applyLineageCommandInner(jsCmd);
    }
    const std::string strTenant = iterIdem->value("tenant", "lineage");
    const std::string strKey = iterIdem->value("key", "");
    const std::string strFingerprint = iterIdem->value("fingerprint", "");
    if (strKey.empty()) {
        return applyLineageCommandInner(jsCmd);
    }
    if (const auto optRecord = m_meta->getIdempotencyRecord(strTenant, strKey);
        optRecord.has_value()) {
        if (optRecord->value("fingerprint", std::string()) != strFingerprint) {
            return applyResult(false, "idempotency_conflict", "同一幂等键的请求内容不同",
                               Json::object());
        }
        return applyResult(true, std::string(), std::string(),
                           {{"http_status", optRecord->value("status", 200)},
                            {"replayed", true},
                            {"response", optRecord->value("response", Json::object())}});
    }
    const std::string strResult = applyLineageCommandInner(jsCmd);
    try {
        const Json jsResult = parseJsonStrict(strResult, "lineage apply result");
        if (jsResult.value("ok", false)) {
            (void)m_meta->putGeneric(
                MetaState::cfIdempotency(), keyIdempotency(strTenant, strKey),
                dumpJson({{"status", 200},
                          {"response", jsResult.value("response", Json::object())},
                          {"fingerprint", strFingerprint}}));
        }
    } catch (const std::exception &) {
        // 非 JSON 结果（存储失败形状）：不缓存，交由重试重新裁决。
    }
    return strResult;
}

std::string DistributedEngine::applyLineageCommandInner(const Json &jsCmd) {
    const std::string strOp = stringOrEmpty(jsCmd, "op");
    // cv24 分页/回收的崩溃重放幂等：engine_apply 对 cv24 注入实际 apply 索引。
    const uint64_t u64ApplyIndex = jsCmd.value("apply_index", uint64_t{0});
    lineage::LineageStore store(*m_meta);
    if (strOp == cmd::kLineageAdmin) {
        const std::string strIdemTenant = stringOrEmpty(jsCmd, "idempotency_tenant");
        const std::string strIdemKey = stringOrEmpty(jsCmd, "idempotency_key");
        const std::string strIdemFp = stringOrEmpty(jsCmd, "idempotency_fingerprint");
        if (!strIdemTenant.empty() && !strIdemKey.empty()) {
            const auto optExisting = m_meta->getIdempotencyRecord(strIdemTenant, strIdemKey);
            if (optExisting.has_value()) {
                if (optExisting->value("fingerprint", "") != strIdemFp) {
                    return applyResult(false, "idempotency_conflict",
                                       "同一幂等键的请求内容不同", Json::object());
                }
                return applyResult(true, std::string(), std::string(),
                                   optExisting->value("response", Json::object()));
            }
        }
        const auto iterEnabled = jsCmd.find("enabled");
        const auto iterRevision = jsCmd.find("expected_revision");
        if (iterEnabled == jsCmd.end() || !iterEnabled->is_boolean() ||
            iterRevision == jsCmd.end() || !iterRevision->is_number_unsigned()) {
            return applyResult(false, "invalid_request", "lineage_admin 字段缺失或类型错误",
                               Json::object());
        }
        const uint64_t u64ExpectedRevision = iterRevision->get<uint64_t>();
        const bool bEnabled = iterEnabled->get<bool>();
        uint64_t u64NewRevision = 0;
        if (!store.writeFeature(bEnabled, u64ExpectedRevision, u64NewRevision)) {
            lineage::FeatureState state;
            if (!store.readFeature(state)) {
                return applyStorageFailureResult("血缘功能状态读取失败");
            }
            return applyResult(false, "lineage_revision_conflict",
                               "功能开关已被其他请求修改，请刷新后重试",
                               Json{{"current_revision", state.m_u64Revision}});
        }
        const Json jsResponse = {{"enabled", bEnabled}, {"revision", u64NewRevision}};
        if (!strIdemTenant.empty() && !strIdemKey.empty()) {
            (void)m_meta->putGeneric(
                MetaState::cfIdempotency(), keyIdempotency(strIdemTenant, strIdemKey),
                dumpJson({{"status", 200},
                          {"response", jsResponse},
                          {"fingerprint", strIdemFp},
                          {"created_at_ms", jsCmd.value("now_ms", int64_t{0})},
                          {"tenant", strIdemTenant},
                          {"key", strIdemKey}}));
        }
        return applyResult(true, std::string(), std::string(), jsResponse);
    }
    if (strOp == cmd::kLineageIngest) {
        const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
        const auto iterFacts = jsCmd.find("facts");
        if (strProjectId.empty() || iterFacts == jsCmd.end() || !iterFacts->is_array() ||
            iterFacts->empty() || iterFacts->size() > 10000) {
            return applyResult(false, "invalid_request", "lineage_ingest 字段缺失或超过上限",
                               Json::object());
        }
        std::vector<Json> vFacts(iterFacts->begin(), iterFacts->end());
        lineage::IngestOutcome outcome;
        std::string strError;
        if (!store.ingestFacts(strProjectId, vFacts, stringOrEmpty(jsCmd, "created_at"), outcome,
                               strError)) {
            if (strError == "血缘批次落盘失败" || strError == "登记序号读取失败") {
                return applyStorageFailureResult(strError);
            }
            return applyResult(false, "invalid_request", strError, Json::object());
        }
        // 批次登记后尝试排空待复核队列（父已到达的更正）。有界 100 项，best-effort：
        // 失败不回滚已提交的事实，队列保留待下次。
        size_t nReviewed = 0;
        std::string strReviewError;
        (void)store.processReviewQueue(strProjectId, stringOrEmpty(jsCmd, "created_at"),
                                       nReviewed, strReviewError);
        return applyResult(true, std::string(), std::string(),
                           Json{{"registration_seq", outcome.m_u64RegistrationSeq},
                                {"accepted", outcome.m_nAccepted},
                                {"already_received", outcome.m_nAlreadyReceived},
                                {"conflicts", outcome.m_nConflicts},
                                {"reviewed", nReviewed},
                                {"entities", outcome.m_nEntities},
                                {"edges", outcome.m_nEdges}});
    }

    if (strOp == cmd::kLineageImportTransition) {
        const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
        const std::string strImportId = stringOrEmpty(jsCmd, "import_id");
        const std::string strAction = stringOrEmpty(jsCmd, "action");
        const std::string strActor = stringOrEmpty(jsCmd, "actor_id");
        const std::string strNow = stringOrEmpty(jsCmd, "now");
        const auto iterEpoch = jsCmd.find("expected_epoch");
        if (strProjectId.empty() || strImportId.size() != 32 ||
            (strAction != "cancel" && strAction != "retry") || iterEpoch == jsCmd.end() ||
            !iterEpoch->is_number_unsigned() || strActor.empty()) {
            return applyResult(false, "invalid_request", "导入任务动作字段非法", Json::object());
        }
        const auto optTask = readMetaJson(*m_meta, importKey(strProjectId, strImportId));
        const auto optMeta = readMetaJson(*m_meta, importMetaKey(strProjectId, strImportId));
        if (!optTask.has_value() || !optMeta.has_value()) {
            return applyResult(false, "not_found", "导入任务不存在", Json::object());
        }
        Json jsTask = *optTask;
        Json jsImportMeta = *optMeta;
        const uint64_t u64Epoch = jsImportMeta.value("epoch", uint64_t{0});
        if (u64Epoch != iterEpoch->get<uint64_t>()) {
            return applyResult(false, "lineage_revision_conflict", "导入任务 epoch 已变化",
                               Json{{"current_epoch", u64Epoch}});
        }
        const std::string strState = jsTask.value("state", "");
        const bool bTerminal = strState == "SUCCEEDED" || strState == "PARTIAL" ||
                               strState == "FAILED" || strState == "CANCELED";
        if (strAction == "cancel") {
            if (bTerminal) {
                return applyResult(false, "lineage_invalid_state", "任务已终结，不能取消",
                                   Json::object());
            }
            jsTask["state"] = "CANCELED";
            jsTask["cancel_requested"] = true;
            jsTask["completed_at"] = strNow;
        } else {
            const uint64_t u64Attempt = jsTask.value("attempt", uint64_t{0});
            const uint64_t u64Max = jsTask.value("max_attempts", uint64_t{3});
            if (strState != "FAILED" && strState != "PARTIAL") {
                return applyResult(false, "lineage_invalid_state", "只有失败/部分任务可重试",
                                   Json::object());
            }
            if (u64Attempt >= u64Max) {
                return applyResult(false, "lineage_invalid_state", "重试次数已耗尽",
                                   Json::object());
            }
            jsTask["state"] = "QUEUED";
            jsImportMeta["epoch"] = u64Epoch + 1;
            jsImportMeta["lease_until_ms"] = 0;
            jsTask["attempt"] = u64Attempt + 1;
            jsTask["processed"] = 0;
            jsTask["initial_counts"] = emptyCounts();
            jsTask["current_counts"] = emptyCounts();
            jsTask["completed_at"] = nullptr;
            jsTask["last_error_code"] = nullptr;
        }
        jsTask["revision"] = jsTask.value("revision", uint64_t{0}) + 1;
        Json jsQuota = readQuota(*m_meta, strProjectId);
        const uint64_t u64Active = jsQuota.value("active_imports", uint64_t{0});
        if (strAction == "cancel") {
            jsQuota["active_imports"] = u64Active > 0 ? u64Active - 1 : 0;
        } else {
            jsQuota["active_imports"] = u64Active + 1;
        }
        if (!m_meta->putGenericBatch(metastate_detail::kCfMeta,
                                     {{importKey(strProjectId, strImportId),
                                       dumpJson(publicImportTask(jsTask))},
                                      {importMetaKey(strProjectId, strImportId),
                                       dumpJson(jsImportMeta)},
                                      {quotaKey(strProjectId), dumpJson(jsQuota)}})) {
            return applyStorageFailureResult("导入任务动作落盘失败");
        }
        return applyResult(true, std::string(), std::string(), jsTask);
    }

    if (strOp == cmd::kLineageImportState) {
        const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
        const std::string strImportId = stringOrEmpty(jsCmd, "import_id");
        const std::string strAction = stringOrEmpty(jsCmd, "action");
        const auto iterEpoch = jsCmd.find("expected_epoch");
        const auto iterTask = jsCmd.find("task");
        if (strProjectId.empty() || strImportId.size() != 32 ||
            iterTask == jsCmd.end() || !iterTask->is_object() ||
            iterEpoch == jsCmd.end() || !iterEpoch->is_number_unsigned()) {
            return applyResult(false, "invalid_request", "导入状态命令字段缺失", Json::object());
        }
        const uint64_t u64ExpectedEpoch = iterEpoch->get<uint64_t>();
        Json jsTask = *iterTask;
        if (jsTask.value("import_id", "") != strImportId) {
            return applyResult(false, "invalid_request", "任务编号不一致", Json::object());
        }
        const auto optExisting = readMetaJson(*m_meta, importKey(strProjectId, strImportId));
        if (strAction == "enqueue") {
            if (optExisting.has_value()) {
                return applyResult(false, "lineage_invalid_state", "导入任务已存在",
                                   Json::object());
            }
            // 任务本身严格按 import_task 契约，内部状态放独立记录。
            const Json jsMeta = {{"project_id", strProjectId},
                                 {"import_id", strImportId},
                                 {"epoch", jsTask.value("epoch", uint64_t{1})},
                                 {"attempt", jsTask.value("attempt", uint64_t{0})},
                                 {"lease_until_ms", jsTask.value("lease_until_ms", uint64_t{0})},
                                 {"index_path", jsTask.value("index_path", "")},
                                 {"index_sha256", jsTask.value("index_sha256", "")},
                                 {"transfer_manifest_path", jsTask.value("transfer_manifest_path", "")},
                                 {"transfer_manifest_sha256",
                                  jsTask.value("transfer_manifest_sha256", "")},
                                 {"transfer_id", jsTask.value("transfer_id", "")},
                                 {"source_ref", jsTask.value("source_ref", Json::object())}};
            Json jsQuota = readQuota(*m_meta, strProjectId);
            if (jsQuota.value("active_imports", uint64_t{0}) >= 1000) {
                return applyResult(false, "lineage_quota_exceeded", "活动导入任务达到上限",
                                   Json{{"limit", 1000}});
            }
            jsQuota["active_imports"] = jsQuota.value("active_imports", uint64_t{0}) + 1;
            if (!m_meta->putGenericBatch(
                    metastate_detail::kCfMeta,
                    {{importKey(strProjectId, strImportId),
                      dumpJson(publicImportTask(jsTask))},
                     {importMetaKey(strProjectId, strImportId), dumpJson(jsMeta)},
                     {quotaKey(strProjectId), dumpJson(jsQuota)}})) {
                return applyStorageFailureResult("导入入队落盘失败");
            }
            return applyResult(true, std::string(), std::string(),
                               publicImportTask(jsTask));
        }
        if (!optExisting.has_value()) {
            return applyResult(false, "not_found", "导入任务不存在", Json::object());
        }
        Json jsCurrent = *optExisting;
        const auto optMetaCur = readMetaJson(*m_meta,
                                             importMetaKey(strProjectId, strImportId));
        const uint64_t u64CurrentEpoch =
            optMetaCur.has_value() ? optMetaCur->value("epoch", uint64_t{0}) : 0;
        if (u64CurrentEpoch != u64ExpectedEpoch ||
            jsCurrent.value("state", "") == "SUCCEEDED" ||
            jsCurrent.value("state", "") == "PARTIAL" ||
            jsCurrent.value("state", "") == "FAILED" ||
            jsCurrent.value("state", "") == "CANCELED") {
            return applyResult(false, "lineage_invalid_state", "导入任务状态或 epoch 已变化",
                               Json{{"current_epoch", u64CurrentEpoch},
                                    {"current_state", jsCurrent.value("state", "")}});
        }
        if (strAction == "claim") {
            // 领取：QUEUED 或租约过期的 RUNNING → RUNNING，epoch+1、attempt+1、写租约。
            const auto optTaskNow = readMetaJson(*m_meta, importKey(strProjectId, strImportId));
            const auto optMetaNow = readMetaJson(*m_meta,
                                                 importMetaKey(strProjectId, strImportId));
            if (!optTaskNow.has_value() || !optMetaNow.has_value()) {
                return applyResult(false, "not_found", "导入任务不存在", Json::object());
            }
            const std::string strStateNow = optTaskNow->value("state", "");
            const uint64_t u64Lease = optMetaNow->value("lease_until_ms", uint64_t{0});
            const uint64_t u64NowMs = jsTask.value("now_ms", uint64_t{0});
            if (strStateNow != "QUEUED" &&
                (strStateNow != "RUNNING" || u64Lease > u64NowMs)) {
                return applyResult(false, "lineage_invalid_state", "任务不可领取",
                                   Json{{"current_state", strStateNow}});
            }
            Json jsClaimed = *optTaskNow;
            jsClaimed["state"] = "RUNNING";
            jsClaimed["attempt"] = jsClaimed.value("attempt", uint64_t{0}) + 1;
            jsClaimed["started_at"] = jsTask.value("started_at", Json());
            jsClaimed["revision"] = jsClaimed.value("revision", uint64_t{0}) + 1;
            Json jsMetaNext = *optMetaNow;
            jsMetaNext["epoch"] = jsMetaNext.value("epoch", uint64_t{1}) + 1;
            jsMetaNext["attempt"] = jsClaimed["attempt"];
            jsMetaNext["lease_until_ms"] = u64NowMs + 60000;
            if (!m_meta->putGenericBatch(metastate_detail::kCfMeta,
                                         {{importKey(strProjectId, strImportId),
                                           dumpJson(publicImportTask(jsClaimed))},
                                          {importMetaKey(strProjectId, strImportId),
                                           dumpJson(jsMetaNext)}})) {
                return applyStorageFailureResult("导入领取落盘失败");
            }
            return applyResult(true, std::string(), std::string(), jsClaimed);
        }
        if (strAction == "fail") {
            Json jsQuota = readQuota(*m_meta, strProjectId);
            const uint64_t u64Active = jsQuota.value("active_imports", uint64_t{0});
            jsQuota["active_imports"] = u64Active > 0 ? u64Active - 1 : 0;
            if (!m_meta->putGenericBatch(
                    metastate_detail::kCfMeta,
                    {{importKey(strProjectId, strImportId),
                      dumpJson(publicImportTask(jsTask))},
                     {quotaKey(strProjectId), dumpJson(jsQuota)}})) {
                return applyStorageFailureResult("导入失败状态落盘失败");
            }
            return applyResult(true, std::string(), std::string(), jsTask);
        }
        if (strAction != "finish") {
            return applyResult(false, "invalid_request", "未知的导入状态动作", Json::object());
        }
        // finish：后台领取者已解析完批次，携带记录与逐项状态推进到终态。
        {
            const auto iterRecords = jsCmd.find("records");
            const auto iterItems = jsCmd.find("items");
            if (iterRecords == jsCmd.end() || !iterRecords->is_array() ||
                iterItems == jsCmd.end() || !iterItems->is_array()) {
                return applyResult(false, "invalid_request", "导入结果字段缺失", Json::object());
            }
            std::vector<lineage::ProjectedRecord> vRecords;
            for (const Json &jsRecord : *iterRecords) {
                lineage::ProjectedRecord record;
                record.m_strRecordType = jsRecord.value("record_type", "");
                record.m_strRecordId = jsRecord.value("record_id", "");
                record.m_strProducerComponent = jsRecord.value("producer_component", "");
                record.m_strProducerVersion = jsRecord.value("producer_version", "");
                record.m_jsOccurredAt = jsRecord.value("occurred_at", Json());
                record.m_jsEventSeq = jsRecord.value("event_seq", Json());
                record.m_jsCorrection = jsRecord.value("correction", Json());
                record.m_jsSource = jsRecord.value("source", Json::object());
                record.m_jsSubject = jsRecord.value("subject", Json());
                record.m_vLinks = jsRecord.value("links", Json::array());
                record.m_vGaps = jsRecord.value("gaps", Json::array());
                record.m_jsPayload = jsRecord.value("payload", Json::object());
                vRecords.push_back(std::move(record));
            }
            std::vector<std::pair<std::string, std::string>> vExtraPuts;
            vExtraPuts.emplace_back(importKey(strProjectId, strImportId), dumpJson(jsTask));
            for (const Json &jsItem : *iterItems) {
                vExtraPuts.emplace_back(
                    itemKey(strProjectId, strImportId, jsItem.value("index_ordinal", size_t{0})),
                    dumpJson(jsItem));
            }
            lineage::IngestOutcome outcome;
            std::string strIngestError;
            Json jsQuotaDone = readQuota(*m_meta, strProjectId);
            const uint64_t u64ActiveDone = jsQuotaDone.value("active_imports", uint64_t{0});
            jsQuotaDone["active_imports"] = u64ActiveDone > 0 ? u64ActiveDone - 1 : 0;
            vExtraPuts.emplace_back(quotaKey(strProjectId), dumpJson(jsQuotaDone));
            if (!vRecords.empty() &&
                !store.ingestRecords(strProjectId, vRecords,
                                     jsTask.value("completed_at", std::string()), vExtraPuts,
                                     outcome, strIngestError)) {
                if (strIngestError == "血缘批次落盘失败" ||
                    strIngestError == "登记序号读取失败") {
                    return applyStorageFailureResult(strIngestError);
                }
                return applyResult(false, "invalid_request", strIngestError, Json::object());
            }
            if (vRecords.empty() &&
                !m_meta->putGenericBatch(metastate_detail::kCfMeta, vExtraPuts)) {
                return applyStorageFailureResult("导入结果落盘失败");
            }
            return applyResult(true, std::string(), std::string(), jsTask);
        }
    }

    if (strOp == cmd::kLineageImportCommit) {
        const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
        const std::string strImportId = stringOrEmpty(jsCmd, "import_id");
        const std::string strTransferId = stringOrEmpty(jsCmd, "transfer_id");
        const std::string strCreatedAt = stringOrEmpty(jsCmd, "created_at");
        const auto iterRecords = jsCmd.find("records");
        const auto iterItems = jsCmd.find("items");
        if (strProjectId.empty() || strImportId.size() != 32 || strTransferId.empty() ||
            iterRecords == jsCmd.end() || !iterRecords->is_array() ||
            iterItems == jsCmd.end() || !iterItems->is_array() || iterItems->empty() ||
            iterItems->size() > 10000) {
            return applyResult(false, "invalid_request", "导入提交字段缺失", Json::object());
        }
        // 是否由异步状态机推进：带 expected_epoch 时校验任务处于 QUEUED/RUNNING 且 epoch 一致。
        uint64_t u64ExpectedEpoch = 0;
        bool bEpochChecked = false;
        if (const auto iterEpoch = jsCmd.find("expected_epoch");
            iterEpoch != jsCmd.end() && iterEpoch->is_number_unsigned()) {
            u64ExpectedEpoch = iterEpoch->get<uint64_t>();
            bEpochChecked = u64ExpectedEpoch > 0;
        }
        uint64_t u64TaskEpoch = 1;
        uint64_t u64TaskAttempt = 1;
        if (bEpochChecked) {
            const auto optMeta = readMetaJson(*m_meta, importMetaKey(strProjectId, strImportId));
            const auto optTask = readMetaJson(*m_meta, importKey(strProjectId, strImportId));
            if (!optMeta.has_value() || !optTask.has_value()) {
                return applyResult(false, "not_found", "导入任务不存在", Json::object());
            }
            const std::string strState = optTask->value("state", "");
            if (optMeta->value("epoch", uint64_t{0}) != u64ExpectedEpoch ||
                (strState != "QUEUED" && strState != "RUNNING")) {
                return applyResult(false, "lineage_invalid_state", "导入任务状态或 epoch 已变化",
                                   Json{{"current_epoch", optMeta->value("epoch", uint64_t{0})},
                                        {"current_state", strState}});
            }
            u64TaskEpoch = u64ExpectedEpoch;
            u64TaskAttempt = optTask->value("attempt", uint64_t{1});
        }
        std::vector<lineage::ProjectedRecord> vRecords;
        vRecords.reserve(iterRecords->size());
        for (const Json &jsRecord : *iterRecords) {
            lineage::ProjectedRecord record;
            record.m_strRecordType = jsRecord.value("record_type", "");
            record.m_strRecordId = jsRecord.value("record_id", "");
            record.m_strProducerComponent = jsRecord.value("producer_component", "");
            record.m_strProducerVersion = jsRecord.value("producer_version", "");
            record.m_jsOccurredAt = jsRecord.value("occurred_at", Json());
            record.m_jsEventSeq = jsRecord.value("event_seq", Json());
            record.m_jsCorrection = jsRecord.value("correction", Json());
            record.m_jsSource = jsRecord.value("source", Json::object());
            record.m_jsSubject = jsRecord.value("subject", Json());
            record.m_vLinks = jsRecord.value("links", Json::array());
            record.m_vGaps = jsRecord.value("gaps", Json::array());
            record.m_jsPayload = jsRecord.value("payload", Json::object());
            vRecords.push_back(std::move(record));
        }
        std::vector<std::string> vRecordStatus(vRecords.size(), "accepted");
        std::vector<std::string> vRecordSha(vRecords.size());
        for (size_t nIndex = 0; nIndex < vRecords.size(); ++nIndex) {
            vRecordSha[nIndex] = recordShaOf(vRecords[nIndex]);
            const auto optIdentity = store.readIdentity(
                strProjectId, vRecords[nIndex].m_strProducerComponent,
                vRecords[nIndex].m_strRecordId);
            if (optIdentity.has_value()) {
                vRecordStatus[nIndex] = optIdentity->value("record_sha256", "") == vRecordSha[nIndex]
                                            ? "already_received"
                                            : "conflict";
            }
        }
        Json jsInitial = emptyCounts();
        Json jsCurrent = emptyCounts();
        Json jsItems = Json::array();
        for (const Json &jsItem : *iterItems) {
            const std::string strStatus = jsItem.value("status", "invalid");
            const int64_t i64RecordIndex = jsItem.value("record_index", int64_t{-1});
            std::string strFinal = strStatus;
            std::string strSha;
            std::string strEvidence;
            if (strStatus == "accepted" && i64RecordIndex >= 0 &&
                static_cast<size_t>(i64RecordIndex) < vRecords.size()) {
                strFinal = vRecordStatus[static_cast<size_t>(i64RecordIndex)];
                strSha = vRecordSha[static_cast<size_t>(i64RecordIndex)];
                strEvidence = lineage::evidenceId(
                    strProjectId, vRecords[static_cast<size_t>(i64RecordIndex)].m_strProducerComponent,
                    vRecords[static_cast<size_t>(i64RecordIndex)].m_strRecordId, strSha);
            }
            bumpCount(jsInitial, strFinal);
            bumpCount(jsCurrent, strFinal);
            jsItems.push_back({{"import_id", strImportId},
                               {"index_ordinal", jsItem.value("ordinal", size_t{0})},
                               {"record_type", jsItem.value("record_type", "")},
                               {"record_id", jsItem.value("record_id", "")},
                               {"initial_status", strFinal},
                               {"status", strFinal},
                               {"reason_code", jsItem.value("reason_code", Json())},
                               {"record_sha256", strSha.empty() ? Json() : Json(strSha)},
                               {"evidence_id", strEvidence.empty() ? Json() : Json(strEvidence)},
                               {"registration_seq", nullptr},
                               {"revision", 1}});
        }
        const bool bClean = jsInitial["invalid"].get<uint64_t>() == 0 &&
                            jsInitial["unsupported"].get<uint64_t>() == 0 &&
                            jsInitial["conflict"].get<uint64_t>() == 0 &&
                            jsInitial["pending_reference"].get<uint64_t>() == 0;
        Json jsTask = {{"import_id", strImportId},
                       {"project_id", strProjectId},
                       {"revision", 1},
                       {"state", bClean ? "SUCCEEDED" : "PARTIAL"},
                       {"source_ref", jsCmd.value("source_ref", Json::object())},
                       {"transfer_id", strTransferId},
                       {"processed", jsItems.size()},
                       {"total", jsItems.size()},
                       {"initial_counts", jsInitial},
                       {"current_counts", jsCurrent},
                       {"attempt", u64TaskAttempt},
                       {"max_attempts", 3},
                       {"cancel_requested", false},
                       {"last_error_code", Json()},
                       {"created_at", strCreatedAt},
                       {"started_at", strCreatedAt},
                       {"completed_at", strCreatedAt}};
        std::vector<std::pair<std::string, std::string>> vExtraPuts;
        vExtraPuts.emplace_back(importKey(strProjectId, strImportId),
                                dumpJson(publicImportTask(jsTask)));
        vExtraPuts.emplace_back(
            importMetaKey(strProjectId, strImportId),
            dumpJson({{"project_id", strProjectId},
                      {"import_id", strImportId},
                      {"epoch", u64TaskEpoch},
                      {"attempt", u64TaskAttempt},
                      {"lease_until_ms", 0},
                      {"state", jsTask.value("state", "")}}));
        for (const Json &jsItem : jsItems) {
            vExtraPuts.emplace_back(
                itemKey(strProjectId, strImportId, jsItem.value("index_ordinal", size_t{0})),
                dumpJson(jsItem));
        }
        lineage::IngestOutcome outcome;
        std::string strIngestError;
        if (!store.ingestRecords(strProjectId, vRecords, strCreatedAt, vExtraPuts, outcome,
                                 strIngestError)) {
            if (strIngestError == "血缘批次落盘失败" || strIngestError == "登记序号读取失败") {
                return applyStorageFailureResult(strIngestError);
            }
            return applyResult(false, "invalid_request", strIngestError, Json::object());
        }
        return applyResult(true, std::string(), std::string(), jsTask);
    }

    if (strOp == cmd::kLineageConflictResolve) {
        const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
        const std::string strConflictId = stringOrEmpty(jsCmd, "conflict_id");
        const auto iterRevision = jsCmd.find("expected_revision");
        const std::string strDecision = stringOrEmpty(jsCmd, "decision");
        const std::string strReason = stringOrEmpty(jsCmd, "reason");
        const std::string strActor = stringOrEmpty(jsCmd, "actor_id");
        const std::string strRecordedAt = stringOrEmpty(jsCmd, "recorded_at");
        if (strProjectId.empty() || strConflictId.size() != 32 || iterRevision == jsCmd.end() ||
            (strDecision != "SELECT_DECLARATION" && strDecision != "REJECT_ALL") ||
            strReason.empty() || strReason.size() > 512 || strActor.empty()) {
            return applyResult(false, "invalid_request", "矛盾处理字段非法", Json::object());
        }
        const auto optConflict = store.readConflict(strProjectId, strConflictId);
        if (!optConflict.has_value()) {
            return applyResult(false, "not_found", "矛盾组不存在", Json::object());
        }
        Json jsConflict = *optConflict;
        if (jsConflict.value("state", "") == "RESOLVED") {
            return applyResult(false, "invalid_state", "矛盾组已处理", Json::object());
        }
        const uint64_t u64Revision = jsConflict.value("revision", uint64_t{0});
        const uint64_t u64Expected = iterRevision->is_number_unsigned()
                                         ? iterRevision->get<uint64_t>()
                                         : static_cast<uint64_t>(iterRevision->get<int64_t>());
        if (u64Expected != u64Revision) {
            return applyResult(false, "lineage_revision_conflict", "矛盾组 revision 已变化",
                               Json{{"current_revision", u64Revision}});
        }
        Json jsSelected = jsCmd.value("selected_record_sha256", Json());
        if (strDecision == "REJECT_ALL") {
            if (!jsSelected.is_null()) {
                return applyResult(false, "invalid_request", "REJECT_ALL 不允许选择声明",
                                   Json::object());
            }
        } else {
            if (!jsSelected.is_string()) {
                return applyResult(false, "invalid_request", "SELECT_DECLARATION 必须选择摘要",
                                   Json::object());
            }
            bool bFound = false;
            for (const Json &jsVariant : jsConflict["variants"]) {
                if (jsVariant.value("record_sha256", "") == jsSelected.get<std::string>()) {
                    bFound = true;
                }
            }
            if (!bFound) {
                return applyResult(false, "invalid_request", "所选声明不在矛盾组内",
                                   Json::object());
            }
        }
        uint64_t u64Seq = 0;
        if (!store.readRegistrationSeq(strProjectId, u64Seq)) {
            return applyStorageFailureResult("登记序号读取失败");
        }
        const uint64_t u64NextSeq = u64Seq + 1;
        const Json jsResolution = {{"revision", u64Revision + 1},
                                   {"decision", strDecision},
                                   {"selected_record_sha256", jsSelected},
                                   {"reason", strReason},
                                   {"actor_id", strActor},
                                   {"recorded_at", strRecordedAt},
                                   {"registration_seq", u64NextSeq}};
        jsConflict["history"].push_back(jsResolution);
        jsConflict["revision"] = u64Revision + 1;
        jsConflict["state"] = "RESOLVED";
        // 决定投影到边可见区间：未采用变体的边自决策水位起关闭；
        // SELECT_DECLARATION 选中的变体自决策水位起生效。
        std::vector<Json> vNodesForDecision;
        std::vector<Json> vEdgesForDecision;
        std::map<std::string, std::string> mapEdgePuts;
        const std::string strSelectedSha =
            jsSelected.is_string() ? jsSelected.get<std::string>() : std::string();
        if (store.scanGraph(strProjectId, vNodesForDecision, vEdgesForDecision)) {
            for (const Json &jsEdge : vEdgesForDecision) {
                const std::string strSha = jsEdge.value("fact_sha256", "");
                if (strSha.empty()) {
                    continue;
                }
                const bool bOwnVariant = [&]() {
                    for (const Json &jsVariant : jsConflict["variants"]) {
                        if (jsVariant.value("record_sha256", "") == strSha) {
                            return true;
                        }
                    }
                    return false;
                }();
                if (!bOwnVariant) {
                    continue;
                }
                if (jsEdge.contains("valid_to_seq") && jsEdge["valid_to_seq"].is_number_unsigned()) {
                    continue;  // 已关闭的边保持原状
                }
                Json jsUpdated = jsEdge;
                if (strDecision == "SELECT_DECLARATION" && strSha == strSelectedSha) {
                    jsUpdated["valid_from_seq"] = u64NextSeq;
                } else {
                    jsUpdated["valid_to_seq"] = u64NextSeq;
                }
                mapEdgePuts[lineage::LineageStore::edgeKey(
                    strProjectId, jsEdge.value("relation_id", ""))] = dumpJson(jsUpdated);
            }
        }
        std::vector<std::pair<std::string, std::string>> vDecisionPuts = {
            {store.conflictKey(strProjectId, strConflictId), dumpJson(jsConflict)},
            {lineage::LineageStore::seqKey(strProjectId), std::to_string(u64NextSeq)}};
        for (const auto &pairEdge : mapEdgePuts) {
            vDecisionPuts.emplace_back(pairEdge.first, pairEdge.second);
        }
        if (!m_meta->putGenericBatch(metastate_detail::kCfMeta, vDecisionPuts)) {
            return applyStorageFailureResult("矛盾处理落盘失败");
        }
        return applyResult(true, std::string(), std::string(), jsConflict);
    }



    if (strOp == cmd::kLineageOutboxAck) {
        const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
        const auto iterIds = jsCmd.find("outbox_ids");
        if (strProjectId.empty() || iterIds == jsCmd.end() || !iterIds->is_array()) {
            return applyResult(false, "invalid_request", "outbox ack 字段非法", Json::object());
        }
        std::vector<std::pair<std::string, std::string>> vPuts;
        for (const Json &jsId : *iterIds) {
            if (!jsId.is_string() || jsId.get<std::string>().size() != 32) {
                continue;
            }
            vPuts.emplace_back("lineage/outbox/" + encodeSegment(strProjectId) + "/" +
                                   jsId.get<std::string>(),
                               dumpJson({{"acked", true}}));
        }
        if (vPuts.empty()) {
            return applyResult(true, std::string(), std::string(), Json{{"acked", 0}});
        }
        if (!m_meta->putGenericBatch(metastate_detail::kCfMeta, vPuts)) {
            return applyStorageFailureResult("outbox 确认落盘失败");
        }
        return applyResult(true, std::string(), std::string(), Json{{"acked", vPuts.size()}});
    }
    if (strOp == cmd::kLineageReviewDrain) {
        const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
        const auto iterLimit = jsCmd.find("limit");
        if (strProjectId.empty() || iterLimit == jsCmd.end() ||
            !iterLimit->is_number_unsigned()) {
            return applyResult(false, "invalid_request", "lineage_review_drain 字段缺失",
                               Json::object());
        }
        // feature 关闭时不推进图认知；队列保留，等重新启用后再消费。
        lineage::FeatureState feature;
        if (!store.readFeature(feature)) {
            return applyStorageFailureResult("血缘功能状态读取失败");
        }
        if (!feature.m_bEnabled) {
            return applyResult(true, std::string(), std::string(),
                               Json{{"reviewed", 0}, {"skipped", "lineage_disabled"}});
        }
        size_t nProcessed = 0;
        std::string strReviewError;
        if (!store.processReviewQueue(strProjectId, stringOrEmpty(jsCmd, "now"), nProcessed,
                                      strReviewError)) {
            if (strReviewError == "血缘批次落盘失败" || strReviewError == "登记序号读取失败" ||
                strReviewError == "待复核队列失效失败") {
                return applyStorageFailureResult(strReviewError);
            }
            return applyResult(false, "invalid_request", strReviewError, Json::object());
        }
        return applyResult(true, std::string(), std::string(), Json{{"reviewed", nProcessed}});
    }

    if (strOp == cmd::kLineageBackfillTask) {
        const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
        const auto iterTask = jsCmd.find("task");
        if (strProjectId.empty() || iterTask == jsCmd.end() || !iterTask->is_object() ||
            iterTask->value("kind", "") != "BACKFILL" ||
            iterTask->value("maintenance_id", "").size() != 32) {
            return applyResult(false, "invalid_request", "补登记任务字段非法", Json::object());
        }
        const std::string strTaskId = iterTask->value("maintenance_id", "");
        if (!m_meta->putGeneric(metastate_detail::kCfMeta,
                                "lineage/maintenance/" + encodeSegment(strProjectId) + "/" +
                                    strTaskId,
                                dumpJson(*iterTask))) {
            return applyStorageFailureResult("补登记任务落盘失败");
        }
        return applyResult(true, std::string(), std::string(), *iterTask);
    }
    if (strOp == cmd::kLineageRebuild && jsCmd.contains("phase")) {
        const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
        const std::string strRebuildId = stringOrEmpty(jsCmd, "rebuild_id");
        const std::string strPhase = stringOrEmpty(jsCmd, "phase");
        const std::string strNow = stringOrEmpty(jsCmd, "now");
        const uint64_t u64Cursor = jsCmd.value("cursor", uint64_t{0});
        const uint64_t u64Batch = jsCmd.value("batch", uint64_t{200});
        if (strProjectId.empty() || strRebuildId.size() != 32 ||
            (strPhase != "prepare" && strPhase != "process" && strPhase != "finish")) {
            return applyResult(false, "invalid_request", "重建阶段字段非法", Json::object());
        }
        const std::string strGenKey = "lineage/generation/" + encodeSegment(strProjectId);
        const std::string strTaskKey =
            "lineage/maintenance/" + encodeSegment(strProjectId) + "/" + strRebuildId;
        uint64_t u64Active = 1;
        bool bBuildingInFlight = false;
        if (const auto optGen = readMetaJson(*m_meta, strGenKey); optGen.has_value()) {
            u64Active = optGen->value("active", uint64_t{1});
            if (const auto iterBuilding = optGen->find("building");
                iterBuilding != optGen->end() && !iterBuilding->is_null()) {
                if (iterBuilding->is_number_unsigned()) {
                    bBuildingInFlight = iterBuilding->get<uint64_t>() != 0;
                } else if (iterBuilding->is_number_integer()) {
                    bBuildingInFlight = iterBuilding->get<int64_t>() > 0;
                } else {
                    return applyResult(false, "lineage_invalid_state",
                                       "generation.building 形状非法", Json::object());
                }
            }
        }
        if (strPhase == "prepare") {
            // 结构性围栏：已有 building 指针时不覆盖，避免旧 prepare 把在途重建的代号改掉。
            // 仅在 cv24 清理标记存在后启用；旧状态/旧日志保持原 cv11 覆盖语义。
            if (bBuildingInFlight && hasCv24RebuildFence(*m_meta, strProjectId)) {
                return applyResult(false, "lineage_rebuild_in_flight",
                                   "已有在途 building 代，拒绝新的准备", Json::object());
            }
            const uint64_t u64Building = u64Active + 1;
            const Json jsTask = {{"maintenance_id", strRebuildId},
                                 {"project_id", strProjectId},
                                 {"kind", "REBUILD"},
                                 {"state", "RUNNING"},
                                 {"revision", 1},
                                 {"scan_watermark", 0},
                                 {"covered_watermark", 0},
                                 {"processed", 0},
                                 {"gap_count", 0},
                                 {"building", u64Building},
                                 {"builder_cursor", 0},
                                 {"created_at", strNow},
                                 {"completed_at", nullptr},
                                 {"error_code", nullptr}};
            if (!m_meta->putGenericBatch(
                    metastate_detail::kCfMeta,
                    {{strGenKey,
                      dumpJson({{"project_id", strProjectId},
                                {"active", u64Active},
                                {"building", u64Building},
                                {"covered_seq", 0},
                                {"updated_at", strNow}})},
                     {strTaskKey, dumpJson(jsTask)}})) {
                return applyStorageFailureResult("重建准备落盘失败");
            }
            return applyResult(true, std::string(), std::string(), jsTask);
        }
        const auto optTask = readMetaJson(*m_meta, strTaskKey);
        if (!optTask.has_value()) {
            return applyResult(false, "not_found", "重建任务不存在", Json::object());
        }
        if (strPhase == "process") {
            if (optTask->value("state", "") != "RUNNING") {
                return applyResult(false, "lineage_invalid_state", "重建任务不在运行状态",
                                   Json::object());
            }
            const uint64_t u64Building = optTask->value("building", uint64_t{0});
            if (u64Building == 0) {
                return applyResult(false, "lineage_invalid_state", "重建任务缺少 building 代",
                                   Json::object());
            }
            // 结构性围栏：任务必须仍持有当前 building 指针；否则它的 building 前缀可能已被
            // 回收，继续写 staging 会制造不可达的半代。仅在 cv24 清理标记存在后启用。
            if (hasCv24RebuildFence(*m_meta, strProjectId)) {
                uint64_t u64CurrentBuilding = 0;
                if (!readBuildingPointer(*m_meta, strProjectId, u64CurrentBuilding)) {
                    return applyResult(false, "lineage_invalid_state",
                                       "generation.building 形状非法", Json::object());
                }
                if (u64CurrentBuilding != u64Building) {
                    return applyResult(false, "lineage_invalid_state",
                                       "重建任务已不再持有 building 代",
                                       Json{{"current_building", u64CurrentBuilding}});
                }
            }
            std::vector<Json> vFacts;
            if (!store.listFacts(strProjectId, vFacts)) {
                return applyStorageFailureResult("事实扫描失败");
            }
            std::sort(vFacts.begin(), vFacts.end(), [](const Json &jsLeft, const Json &jsRight) {
                return jsLeft.value("first_seq", uint64_t{0}) <
                       jsRight.value("first_seq", uint64_t{0});
            });
            const uint64_t u64Total = vFacts.size();
            const uint64_t u64End = std::min<uint64_t>(u64Cursor + u64Batch, u64Total);
            std::map<std::string, std::string> mapPuts;
            for (uint64_t u64Index = u64Cursor; u64Index < u64End; ++u64Index) {
                const Json &jsFact = vFacts[static_cast<size_t>(u64Index)];
                const uint64_t u64Seq = jsFact.value("first_seq", uint64_t{1});
                const std::string strSha = jsFact.value("record_sha256", "");
                const std::string strProducer =
                    jsFact.contains("producer") ? jsFact["producer"].value("component", "")
                                                : "";
                const std::string strRecordId = jsFact.value("record_id", "");
                const Json jsSubject = jsFact.value("subject", Json());
                std::vector<std::pair<Json, bool>> vRefs;
                if (!jsSubject.is_null()) {
                    vRefs.emplace_back(jsSubject, true);
                }
                const Json jsLinks = jsFact.value("links", Json::array());
                for (const Json &jsLink : jsLinks) {
                    vRefs.emplace_back(jsLink["from"], false);
                    vRefs.emplace_back(jsLink["to"], false);
                }
                for (const auto &pairRef : vRefs) {
                    const std::string strNodeId = lineage::nodeId(strProjectId, pairRef.first);
                    mapPuts[lineage::LineageStore::buildingEntityKey(strProjectId, u64Building,
                                                                     strNodeId)] =
                        dumpJson({{"schema_version", 1},
                                  {"node_id", strNodeId},
                                  {"ref", pairRef.first},
                                  {"state", pairRef.second ? "KNOWN" : "PENDING_REFERENCE"},
                                  {"first_seq", u64Seq},
                                  {"generation", u64Building}});
                }
                for (const Json &jsLink : jsLinks) {
                    const std::string strRelationId =
                        lineage::relationId(strProjectId, jsLink["from"], jsLink["to"],
                                            jsLink["type"].get<std::string>(),
                                            jsLink["scope"].get<std::string>(), strSha);
                    mapPuts[lineage::LineageStore::buildingEdgeKey(strProjectId, u64Building,
                                                                   strRelationId)] =
                        dumpJson({{"schema_version", 1},
                                  {"relation_id", strRelationId},
                                  {"type", jsLink["type"]},
                                  {"from_node_id", lineage::nodeId(strProjectId, jsLink["from"])},
                                  {"to_node_id", lineage::nodeId(strProjectId, jsLink["to"])},
                                  {"scope", jsLink["scope"]},
                                  {"input_roles", jsLink["input_roles"]},
                                  {"producer_component", strProducer},
                                  {"record_id", strRecordId},
                                  {"evidence_id", lineage::evidenceId(strProjectId, strProducer,
                                                                      strRecordId, strSha)},
                                  {"fact_sha256", strSha},
                                  {"valid_from_seq", u64Seq},
                                  {"valid_to_seq", nullptr},
                                  {"generation", u64Building}});
                }
            }
            std::vector<std::pair<std::string, std::string>> vPuts;
            for (const auto &pairPut : mapPuts) {
                vPuts.emplace_back(pairPut.first, pairPut.second);
            }
            Json jsTaskNext = *optTask;
            jsTaskNext["builder_cursor"] = u64End;
            jsTaskNext["processed"] = u64End;
            jsTaskNext["revision"] = optTask->value("revision", uint64_t{0}) + 1;
            if (u64End >= u64Total) {
                jsTaskNext["builder_done"] = true;
            }
            if (!vPuts.empty() && !m_meta->putGenericBatch(metastate_detail::kCfMeta, vPuts)) {
                return applyStorageFailureResult("重建批次落盘失败");
            }
            if (!m_meta->putGeneric(metastate_detail::kCfMeta, strTaskKey,
                                    dumpJson(jsTaskNext))) {
                return applyStorageFailureResult("重建任务落盘失败");
            }
            return applyResult(true, std::string(), std::string(), jsTaskNext);
        }
        // finish：把 building 代合并到当前键并原子切换 active。
        const uint64_t u64Building = optTask->value("building", uint64_t{0});
        if (u64Building == 0) {
            return applyResult(false, "lineage_invalid_state", "重建任务缺少 building 代",
                               Json::object());
        }
        // 结构性围栏：旧 finish 不得消费已切换/已回收的 building 前缀。
        // 1) 任务必须仍是 RUNNING；已完成/取消的任务不得再次合并。
        // 2) 当前 generation.building 必须仍等于任务持有的代号；finish 之后指针被清空，
        //    再次调用即被拒，不可能把 active 回退到已被回收的旧代。
        // 仅在 cv24 清理标记存在后启用；旧状态保持原 cv11 行为（可重复合并同一 building）。
        if (hasCv24RebuildFence(*m_meta, strProjectId)) {
            if (optTask->value("state", "") != "RUNNING") {
                return applyResult(false, "lineage_invalid_state", "重建任务不在运行状态",
                                   Json{{"current_state", optTask->value("state", "")}});
            }
            uint64_t u64CurrentBuilding = 0;
            if (!readBuildingPointer(*m_meta, strProjectId, u64CurrentBuilding)) {
                return applyResult(false, "lineage_invalid_state",
                                   "generation.building 形状非法", Json::object());
            }
            if (u64CurrentBuilding != u64Building) {
                return applyResult(false, "lineage_invalid_state",
                                   "重建任务已不再持有 building 代",
                                   Json{{"current_building", u64CurrentBuilding}});
            }
        }
        std::vector<std::pair<std::string, std::string>> vMerge;
        const std::string strPrefix =
            lineage::LineageStore::buildingPrefix(strProjectId, u64Building);
        for (const MetaState::RawEntry &entry :
             m_meta->scanGenericWithKeys(metastate_detail::kCfMeta, strPrefix)) {
            try {
                const Json jsRecord = parseJsonStrict(entry.m_strValue, "building record");
                if (jsRecord.contains("node_id") && jsRecord["node_id"].is_string()) {
                    vMerge.emplace_back(
                        lineage::LineageStore::entityKey(strProjectId,
                                                         jsRecord["node_id"].get<std::string>()),
                        entry.m_strValue);
                } else if (jsRecord.contains("relation_id") &&
                           jsRecord["relation_id"].is_string()) {
                    vMerge.emplace_back(
                        lineage::LineageStore::edgeKey(strProjectId,
                                                       jsRecord["relation_id"].get<std::string>()),
                        entry.m_strValue);
                }
            } catch (const std::exception &) {
                continue;
            }
        }
        vMerge.emplace_back(
            strGenKey, dumpJson({{"project_id", strProjectId},
                                 {"active", u64Building},
                                 {"building", nullptr},
                                 {"covered_seq", optTask->value("processed", uint64_t{0})},
                                 {"updated_at", strNow}}));
        Json jsDone = *optTask;
        jsDone["state"] = "COMPLETE";
        jsDone["completed_at"] = strNow;
        jsDone["revision"] = optTask->value("revision", uint64_t{0}) + 1;
        vMerge.emplace_back(strTaskKey, dumpJson(jsDone));
        if (!m_meta->putGenericBatch(metastate_detail::kCfMeta, vMerge)) {
            return applyStorageFailureResult("重建切换落盘失败");
        }
        return applyResult(true, std::string(), std::string(), jsDone);
    }

    if (strOp == cmd::kLineageRebuild) {
        const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
        const std::string strRebuildId = stringOrEmpty(jsCmd, "rebuild_id");
        if (jsCmd.value(lineage::kAuthField, Json::object()).value("actor_type", "") ==
            lineage::kActorInternal) {
            std::string strTaskError;
            if (!internalTaskBound(*m_meta, jsCmd, strProjectId, strTaskError)) {
                return applyResult(false, "forbidden", strTaskError, Json::object());
            }
        }
        const std::string strCreatedAt = stringOrEmpty(jsCmd, "created_at");
        if (strProjectId.empty() || strRebuildId.size() != 32) {
            return applyResult(false, "invalid_request", "重建命令字段缺失", Json::object());
        }
        std::vector<Json> vFacts;
        if (!store.listFacts(strProjectId, vFacts)) {
            return applyStorageFailureResult("事实扫描失败");
        }
        // 索引代次：重建生成新代，实体/边带 generation；查询只读 active 代。
        uint64_t u64ActiveGeneration = 1;
        if (const auto optGen = readMetaJson(
                *m_meta, "lineage/generation/" + encodeSegment(strProjectId));
            optGen.has_value()) {
            u64ActiveGeneration = optGen->value("active", uint64_t{1});
        }
        const uint64_t u64NewGeneration = u64ActiveGeneration + 1;
        std::sort(vFacts.begin(), vFacts.end(), [](const Json &jsLeft, const Json &jsRight) {
            return jsLeft.value("first_seq", uint64_t{0}) <
                   jsRight.value("first_seq", uint64_t{0});
        });
        std::map<std::string, Json> mapEntities;
        std::map<std::string, std::string> mapPuts;
        size_t nGaps = 0;
        for (const Json &jsFact : vFacts) {
            const uint64_t u64Seq = jsFact.value("first_seq", uint64_t{1});
            const std::string strSha = jsFact.value("record_sha256", "");
            const std::string strProducer = jsFact.contains("producer")
                                                ? jsFact["producer"].value("component", "")
                                                : "";
            const std::string strRecordId = jsFact.value("record_id", "");
            const Json jsSubject = jsFact.value("subject", Json());
            std::vector<std::pair<Json, bool>> vRefs;
            if (!jsSubject.is_null()) {
                vRefs.emplace_back(jsSubject, true);
            }
            const Json jsLinks = jsFact.value("links", Json::array());
            for (const Json &jsLink : jsLinks) {
                vRefs.emplace_back(jsLink["from"], false);
                vRefs.emplace_back(jsLink["to"], false);
            }
            for (const auto &pairRef : vRefs) {
                const std::string strNodeId = lineage::nodeId(strProjectId, pairRef.first);
                const std::string strKey = lineage::LineageStore::entityKey(strProjectId, strNodeId);
                Json jsEntity = {{"schema_version", 1},
                                 {"node_id", strNodeId},
                                 {"ref", pairRef.first},
                                 {"state", pairRef.second ? "KNOWN" : "PENDING_REFERENCE"},
                                 {"first_seq", u64Seq},
                                 {"generation", u64NewGeneration}};
                const auto iter = mapEntities.find(strKey);
                if (iter != mapEntities.end()) {
                    if (iter->second.value("state", "") == "KNOWN" || !pairRef.second) {
                        continue;
                    }
                    jsEntity["first_seq"] = iter->second.value("first_seq", uint64_t{0});
                }
                mapEntities[strKey] = std::move(jsEntity);
            }
            for (const Json &jsLink : jsLinks) {
                const std::string strRelationId =
                    lineage::relationId(strProjectId, jsLink["from"], jsLink["to"],
                                        jsLink["type"].get<std::string>(),
                                        jsLink["scope"].get<std::string>(), strSha);
                const Json jsEdge = {
                    {"schema_version", 1},
                    {"relation_id", strRelationId},
                    {"type", jsLink["type"]},
                    {"from_node_id", lineage::nodeId(strProjectId, jsLink["from"])},
                    {"to_node_id", lineage::nodeId(strProjectId, jsLink["to"])},
                    {"scope", jsLink["scope"]},
                    {"input_roles", jsLink["input_roles"]},
                    {"producer_component", strProducer},
                    {"record_id", strRecordId},
                    {"evidence_id", lineage::evidenceId(strProjectId, strProducer, strRecordId,
                                                        strSha)},
                    {"fact_sha256", strSha},
                    {"valid_from_seq", u64Seq},
                    {"valid_to_seq", nullptr},
                    {"generation", u64NewGeneration}};
                mapPuts[lineage::LineageStore::edgeKey(strProjectId, strRelationId)] =
                    dumpJson(jsEdge);
            }
            nGaps += jsFact.value("gaps", Json::array()).size();
        }
        for (const auto &pairEntity : mapEntities) {
            mapPuts[pairEntity.first] = dumpJson(pairEntity.second);
        }
        const Json jsTask = {{"maintenance_id", strRebuildId},
                             {"project_id", strProjectId},
                             {"kind", "REBUILD"},
                             {"state", "COMPLETE"},
                             {"revision", 1},
                             {"scan_watermark", 0},
                             {"covered_watermark", 0},
                             {"processed", vFacts.size()},
                             {"gap_count", nGaps},
                             {"created_at", strCreatedAt},
                             {"completed_at", stringOrEmpty(jsCmd, "completed_at")},
                             {"error_code", nullptr}};
        mapPuts["lineage/maintenance/" + encodeSegment(strProjectId) + "/" + strRebuildId] =
            dumpJson(jsTask);
        uint64_t u64CoveredSeq = 0;
        (void)store.readRegistrationSeq(strProjectId, u64CoveredSeq);
        mapPuts["lineage/generation/" + encodeSegment(strProjectId)] =
            dumpJson({{"project_id", strProjectId},
                      {"active", u64NewGeneration},
                      {"building", nullptr},
                      {"covered_seq", u64CoveredSeq},
                      {"updated_at", stringOrEmpty(jsCmd, "completed_at")}});
        std::vector<std::pair<std::string, std::string>> vPuts;
        vPuts.reserve(mapPuts.size());
        for (const auto &pairPut : mapPuts) {
            vPuts.emplace_back(pairPut.first, pairPut.second);
        }
        if (!m_meta->putGenericBatch(metastate_detail::kCfMeta, vPuts)) {
            return applyStorageFailureResult("索引重建落盘失败");
        }
        return applyResult(true, std::string(), std::string(), jsTask);
    }
    if (strOp == cmd::kLineageQueryPublish) {
        const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
        const std::string strQueryId = stringOrEmpty(jsCmd, "query_id");
        const auto iterReport = jsCmd.find("report");
        const auto iterBlob = jsCmd.find("report_blob_id");
        const auto iterHeader = jsCmd.find("report_header");
        if (strProjectId.empty() || strQueryId.size() != 32) {
            return applyResult(false, "invalid_request", "报告发布字段缺失", Json::object());
        }
        // 首次配额校正分页期间冻结报告键集合；否则累计计数与最终可见数不一致。
        {
            Json jsMarker;
            bool bPresent = false;
            bool bInProgress = false;
            std::string strMarkerError;
            if (!readQuotaReconcileMarker(*m_meta, strProjectId, jsMarker, bPresent,
                                          bInProgress, strMarkerError)) {
                return applyResult(false, "lineage_quota_corrupt", strMarkerError,
                                   Json::object());
            }
            if (bInProgress) {
                return applyResult(false, "lineage_quota_reconciling",
                                   "报告配额校正进行中，拒绝发布", Json::object());
            }
        }
        // 正文走 Blob：命令只带头部与引用，摘要覆盖完整正文。
        if (iterBlob != jsCmd.end() && iterBlob->is_string() &&
            iterHeader != jsCmd.end() && iterHeader->is_object()) {
            const std::string strBlobId = iterBlob->get<std::string>();
            const std::string strSha = stringOrEmpty(jsCmd, "report_sha256");
            if (strBlobId.empty() || strSha.size() != 64) {
                return applyResult(false, "invalid_request", "报告 Blob 引用非法", Json::object());
            }
            const std::string strKey = queryRecordKey(strProjectId, strQueryId);
            if (const auto optExisting = m_meta->getGeneric(metastate_detail::kCfMeta, strKey);
                optExisting.has_value()) {
                try {
                    const Json jsOld = parseJsonStrict(*optExisting, "血缘报告记录");
                    if (jsOld.value("report_sha256", "") == strSha) {
                        return applyResult(true, std::string(), std::string(),
                                           Json{{"query_id", strQueryId},
                                                {"revision", jsOld.value("revision", uint64_t{1})},
                                                {"report_sha256", strSha}});
                    }
                } catch (const std::exception &) {
                    return applyStorageFailureResult("报告记录损坏");
                }
                return applyResult(false, "invalid_request", "同一报告编号的内容不一致",
                                   Json::object());
            }
            const Json jsRecord = {{"schema_version", 2},
                                   {"query_id", strQueryId},
                                   {"revision", 1},
                                   {"header", *iterHeader},
                                   {"report_blob_id", strBlobId},
                                   {"report_sha256", strSha},
                                   {"observed_at", stringOrEmpty(jsCmd, "observed_at")},
                                   {"purged", false}};
            Json jsQuota = readQuota(*m_meta, strProjectId);
            if (jsQuota.value("reports", uint64_t{0}) >= 10000) {
                return applyResult(false, "lineage_quota_exceeded", "项目报告数达到上限",
                                   Json{{"limit", 10000}});
            }
            jsQuota["reports"] = jsQuota.value("reports", uint64_t{0}) + 1;
            if (!m_meta->putGenericBatch(
                    metastate_detail::kCfMeta,
                    {{strKey, dumpJson(jsRecord)}, {quotaKey(strProjectId), dumpJson(jsQuota)}})) {
                return applyStorageFailureResult("报告落盘失败");
            }
            return applyResult(true, std::string(), std::string(),
                               Json{{"query_id", strQueryId},
                                    {"revision", 1},
                                    {"report_sha256", strSha}});
        }
        if (iterReport == jsCmd.end() || !iterReport->is_object()) {
            return applyResult(false, "invalid_request", "报告发布字段缺失", Json::object());
        }
        const std::string strSha = sha256Hex(canonicalJson(*iterReport));
        const std::string strKey = queryRecordKey(strProjectId, strQueryId);
        const auto optExisting = m_meta->getGeneric(metastate_detail::kCfMeta, strKey);
        if (optExisting.has_value()) {
            try {
                const Json jsOld = parseJsonStrict(*optExisting, "血缘报告记录");
                if (jsOld.value("report_sha256", "") == strSha) {
                    return applyResult(true, std::string(), std::string(),
                                       Json{{"query_id", strQueryId},
                                            {"revision", jsOld.value("revision", uint64_t{1})},
                                            {"report_sha256", strSha}});
                }
            } catch (const std::exception &) {
                return applyStorageFailureResult("报告记录损坏");
            }
            return applyResult(false, "invalid_request", "同一报告编号的内容不一致",
                               Json::object());
        }
        const std::string strObservedAt = stringOrEmpty(jsCmd, "observed_at");
        const Json jsRecord = {{"schema_version", 1},
                               {"query_id", strQueryId},
                               {"revision", 1},
                               {"report", *iterReport},
                               {"report_sha256", strSha},
                               {"observed_at", strObservedAt},
                               {"purged", false}};
        Json jsQuota = readQuota(*m_meta, strProjectId);
        if (jsQuota.value("reports", uint64_t{0}) >= 10000) {
            return applyResult(false, "lineage_quota_exceeded", "项目报告数达到上限",
                               Json{{"limit", 10000}});
        }
        jsQuota["reports"] = jsQuota.value("reports", uint64_t{0}) + 1;
        if (!m_meta->putGenericBatch(
                metastate_detail::kCfMeta,
                {{strKey, dumpJson(jsRecord)}, {quotaKey(strProjectId), dumpJson(jsQuota)}})) {
            return applyStorageFailureResult("报告落盘失败");
        }
        return applyResult(true, std::string(), std::string(),
                           Json{{"query_id", strQueryId},
                                {"revision", 1},
                                {"report_sha256", strSha}});
    }
    if (strOp == cmd::kLineageQueryPurge || strOp == cmd::kLineageQueryPurgeV2) {
        const bool bRestoreQuota = strOp == cmd::kLineageQueryPurgeV2;
        const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
        const std::string strQueryId = stringOrEmpty(jsCmd, "query_id");
        const auto iterRevision = jsCmd.find("expected_revision");
        const std::string strReason = stringOrEmpty(jsCmd, "reason");
        if (strProjectId.empty() || strQueryId.size() != 32 || iterRevision == jsCmd.end() ||
            !(iterRevision->is_number_unsigned() ||
              (iterRevision->is_number_integer() && iterRevision->get<int64_t>() >= 0)) ||
            strReason.empty() || strReason.size() > 512) {
            return applyResult(false, "invalid_request", "报告清理字段缺失", Json::object());
        }
        // 校正分页期间冻结墓碑/可见集合，保证累计计数与最终配额一致。
        {
            Json jsMarker;
            bool bPresent = false;
            bool bInProgress = false;
            std::string strMarkerError;
            if (!readQuotaReconcileMarker(*m_meta, strProjectId, jsMarker, bPresent,
                                          bInProgress, strMarkerError)) {
                return applyResult(false, "lineage_quota_corrupt", strMarkerError,
                                   Json::object());
            }
            if (bInProgress) {
                return applyResult(false, "lineage_quota_reconciling",
                                   "报告配额校正进行中，拒绝清理", Json::object());
            }
            // 首次校正成功（DONE 标记存在）后，迟到的 cv11 清理必须被拒：它只写墓碑、
            // 不减计数，会再次制造虚高。没有标记的历史状态仍走原 cv11 语义。
            if (!bRestoreQuota && bPresent) {
                return applyResult(false, "lineage_purge_upgrade_required",
                                   "配额已校正，旧清理路径必须升级到 cv24", Json::object());
            }
        }
        const std::string strKey = queryRecordKey(strProjectId, strQueryId);
        const auto optExisting = m_meta->getGeneric(metastate_detail::kCfMeta, strKey);
        if (!optExisting.has_value()) {
            return applyResult(false, "not_found", "报告不存在", Json::object());
        }
        Json jsOld;
        try {
            jsOld = parseJsonStrict(*optExisting, "血缘报告记录");
        } catch (const std::exception &) {
            return applyStorageFailureResult("报告记录损坏");
        }
        if (jsOld.value("purged", false)) {
            return applyResult(false, "invalid_state", "报告已清理", Json::object());
        }
        const uint64_t u64Revision = jsOld.value("revision", uint64_t{0});
        const uint64_t u64Expected = iterRevision->is_number_unsigned()
                                         ? iterRevision->get<uint64_t>()
                                         : static_cast<uint64_t>(iterRevision->get<int64_t>());
        if (u64Expected != u64Revision) {
            return applyResult(false, "lineage_revision_conflict", "报告 revision 已变化",
                               Json{{"current_revision", u64Revision}});
        }
        const Json jsTombstone = {{"schema_version", 1},
                                  {"query_id", strQueryId},
                                  {"revision", u64Revision + 1},
                                  {"purged", true},
                                  {"purged_at", stringOrEmpty(jsCmd, "purged_at")},
                                  {"reason", strReason}};
        if (!bRestoreQuota) {
            // cv11 旧路径逐字节保持原语义：只写墓碑，不改配额。旧二进制/旧日志重放一致。
            if (!m_meta->putGeneric(metastate_detail::kCfMeta, strKey, dumpJson(jsTombstone))) {
                return applyStorageFailureResult("报告墓碑落盘失败");
            }
            return applyResult(true, std::string(), std::string(), jsTombstone);
        }
        // cv24 路径：墓碑与计数递减同批落盘。`reports` 表达**逻辑可见**报告数，不代表
        // Blob 物理删除（Blob 引用/GC 仍是独立未验收项）。损坏配额 fail closed：不写墓碑、
        // 不猜 0，避免把未知计数静默覆盖。
        Json jsQuota;
        std::string strQuotaError;
        if (!readQuotaStrict(*m_meta, strProjectId, jsQuota, strQuotaError)) {
            return applyResult(false, "lineage_quota_corrupt", strQuotaError, Json::object());
        }
        const uint64_t u64Reports = jsQuota.value("reports", uint64_t{0});
        jsQuota["reports"] = u64Reports > 0 ? u64Reports - 1 : 0;
        // cv24：墓碑、计数与幂等回执必须同一批跨 CF 落盘。崩溃重放时回执已存在，外层
        // 幂等直接返回首次响应，不会二次递减；旧 cv11 仍是单键 best-effort，语义不变。
        std::vector<MetaState::RawWrite> vPurgeWrites;
        vPurgeWrites.push_back(
            MetaState::rawPut(metastate_detail::kCfMeta, strKey, dumpJson(jsTombstone)));
        vPurgeWrites.push_back(
            MetaState::rawPut(metastate_detail::kCfMeta, quotaKey(strProjectId),
                              dumpJson(jsQuota)));
        if (const auto iterIdem = jsCmd.find("lineage_idempotency");
            iterIdem != jsCmd.end() && iterIdem->is_object()) {
            const std::string strIdemTenant = iterIdem->value("tenant", "lineage");
            const std::string strIdemKey = iterIdem->value("key", "");
            if (!strIdemKey.empty()) {
                vPurgeWrites.push_back(MetaState::rawPut(
                    MetaState::cfIdempotency(), keyIdempotency(strIdemTenant, strIdemKey),
                    dumpJson({{"status", 200},
                              {"response", jsTombstone},
                              {"fingerprint", iterIdem->value("fingerprint", "")}})));
            }
        }
        if (!m_meta->applyBatch(vPurgeWrites)) {
            return applyStorageFailureResult("报告墓碑落盘失败");
        }
        return applyResult(true, std::string(), std::string(), jsTombstone);
    }
    if (strOp == cmd::kLineageMaintenanceV1) {
        const std::string strAction = stringOrEmpty(jsCmd, "action");
        const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
        if (strProjectId.empty() || strAction.empty()) {
            return applyResult(false, "invalid_request", "维护命令字段缺失", Json::object());
        }
        if (strAction == "reconcile_report_quota") {
            // 源真值：项目报告前缀中 `purged=false` 的**逻辑可见**记录数。旧墓碑只计为
            // 不可见，不删除、不复活报告键。
            //
            // 首次校正按页推进：每命令最多 1024 键，跨命令保存游标与累计计数；校正期间
            // publish/purge 被围栏（见两处 apply），因此分页期间报告键集合不变，累计结果
            // 与一次性扫描一致。成功后写一次性 DONE 标记与计数，后续维护不再扫描，避免
            // 历史墓碑无限增长把升级项目永久挡在失败里。
            Json jsMarker;
            bool bMarkerPresent = false;
            bool bInProgress = false;
            std::string strMarkerError;
            if (!readQuotaReconcileMarker(*m_meta, strProjectId, jsMarker, bMarkerPresent,
                                          bInProgress, strMarkerError)) {
                return applyResult(false, "lineage_quota_corrupt", strMarkerError,
                                   Json::object());
            }
            // 崩溃重放：同一 Raft 条目（同一 apply 索引）已经写过一页，必须原样返回、
            // 不再推进游标。否则多副本重放会把同一逻辑页各推进一次，提前 DONE。
            if (bMarkerPresent && u64ApplyIndex != 0 &&
                jsMarker.value("apply_index", uint64_t{0}) == u64ApplyIndex) {
                return applyResult(true, std::string(), std::string(),
                                   Json{{"reconciled", true},
                                        {"complete",
                                         jsMarker.value("state", "") == "DONE"},
                                        {"reports", jsMarker.value("reports", uint64_t{0})},
                                        {"scanned", jsMarker.value("scanned", uint64_t{0})},
                                        {"replayed", true}});
            }
            if (bMarkerPresent && !bInProgress) {
                Json jsQuota;
                std::string strQuotaError;
                if (!readQuotaStrict(*m_meta, strProjectId, jsQuota, strQuotaError)) {
                    return applyResult(false, "lineage_quota_corrupt", strQuotaError,
                                       Json::object());
                }
                // 已完成：幂等返回当前计数，不重扫、不覆盖后续 publish/purge 的增量。
                return applyResult(true, std::string(), std::string(),
                                   Json{{"reconciled", true},
                                        {"complete", true},
                                        {"already_reconciled", true},
                                        {"reports", jsQuota.value("reports", uint64_t{0})},
                                        {"scanned", jsMarker.value("scanned", uint64_t{0})}});
            }
            uint64_t u64Visible = 0;
            uint64_t u64Scanned = 0;
            std::string strCursor;
            const std::string strStartedAt = stringOrEmpty(jsCmd, "now");
            if (bInProgress) {
                u64Visible = jsMarker.value("reports", uint64_t{0});
                u64Scanned = jsMarker.value("scanned", uint64_t{0});
                strCursor = jsMarker.value("cursor", std::string());
            }
            const std::string strPrefix =
                "lineage/query/" + encodeSegment(strProjectId) + "/";
            const MetaState::ScanPage page = m_meta->scanGenericWithKeysFrom(
                metastate_detail::kCfMeta, strPrefix, strCursor,
                static_cast<size_t>(kLineageReportReconcilePage));
            if (page.m_bError) {
                return applyStorageFailureResult("报告扫描失败");
            }
            uint64_t u64PageVisible = 0;
            for (const MetaState::RawEntry &entry : page.m_vEntries) {
                Json jsRecord;
                try {
                    jsRecord = parseJsonStrict(entry.m_strValue, "血缘报告记录");
                } catch (const std::exception &) {
                    return applyResult(false, "lineage_corrupt_record",
                                       "报告记录损坏，拒绝校正配额", Json::object());
                }
                if (!jsRecord.is_object()) {
                    return applyResult(false, "lineage_corrupt_record",
                                       "报告记录形状非法，拒绝校正配额", Json::object());
                }
                if (!jsRecord.value("purged", false)) {
                    ++u64PageVisible;
                }
            }
            u64Visible += u64PageVisible;
            u64Scanned += page.m_vEntries.size();
            const bool bComplete = !page.m_bTruncated;
            if (!bComplete && page.m_vEntries.empty()) {
                return applyResult(false, "lineage_scan_limit",
                                   "分页扫描未推进，拒绝校正", Json::object());
            }
            Json jsNextMarker = {{"schema_version", 1},
                                 {"project_id", strProjectId},
                                 {"state", bComplete ? "DONE" : "IN_PROGRESS"},
                                 {"reports", u64Visible},
                                 {"scanned", u64Scanned},
                                 {"apply_index", u64ApplyIndex},
                                 {"started_at", bInProgress
                                                    ? jsMarker.value("started_at", strStartedAt)
                                                    : strStartedAt}};
            if (bComplete) {
                jsNextMarker["completed_at"] = strStartedAt;
                Json jsQuota;
                std::string strQuotaError;
                if (!readQuotaStrict(*m_meta, strProjectId, jsQuota, strQuotaError)) {
                    return applyResult(false, "lineage_quota_corrupt", strQuotaError,
                                       Json::object());
                }
                // 保留 active_imports（不校正、不清零），只覆盖 reports。
                jsQuota["reports"] = u64Visible;
                if (!m_meta->putGenericBatch(
                        metastate_detail::kCfMeta,
                        {{quotaKey(strProjectId), dumpJson(jsQuota)},
                         {quotaReconcileKey(strProjectId), dumpJson(jsNextMarker)}})) {
                    return applyStorageFailureResult("配额校正落盘失败");
                }
            } else {
                jsNextMarker["cursor"] = page.m_vEntries.back().m_strKey;
                if (!m_meta->putGeneric(metastate_detail::kCfMeta,
                                        quotaReconcileKey(strProjectId),
                                        dumpJson(jsNextMarker))) {
                    return applyStorageFailureResult("配额校正游标落盘失败");
                }
            }
            return applyResult(true, std::string(), std::string(),
                               Json{{"reconciled", true},
                                    {"complete", bComplete},
                                    {"reports", u64Visible},
                                    {"scanned", u64Scanned}});
        }
        if (strAction == "renew_import_lease") {
            const std::string strImportId = stringOrEmpty(jsCmd, "import_id");
            const auto iterEpoch = jsCmd.find("expected_epoch");
            const auto iterAttempt = jsCmd.find("expected_attempt");
            const auto iterTerm = jsCmd.find("term");
            const auto iterNow = jsCmd.find("now_ms");
            const auto iterLease = jsCmd.find("lease_ms");
            if (strImportId.size() != 32 || iterEpoch == jsCmd.end() ||
                !iterEpoch->is_number_unsigned() || iterAttempt == jsCmd.end() ||
                !iterAttempt->is_number_unsigned() || iterTerm == jsCmd.end() ||
                !iterTerm->is_number_unsigned() || iterNow == jsCmd.end() ||
                !iterNow->is_number_unsigned() || iterLease == jsCmd.end() ||
                !iterLease->is_number_unsigned() ||
                iterLease->get<uint64_t>() != kLineageLeaseMs) {
                return applyResult(false, "invalid_request", "租约续期字段非法",
                                   Json::object());
            }
            const auto optTask = readMetaJson(*m_meta, importKey(strProjectId, strImportId));
            const auto optMeta = readMetaJson(*m_meta,
                                              importMetaKey(strProjectId, strImportId));
            if (!optTask.has_value() || !optMeta.has_value()) {
                return applyResult(false, "not_found", "导入任务不存在", Json::object());
            }
            Json jsTask = *optTask;
            Json jsImportMeta = *optMeta;
            const uint64_t u64Epoch = jsImportMeta.value("epoch", uint64_t{0});
            const uint64_t u64Attempt = jsTask.value("attempt", uint64_t{0});
            const uint64_t u64ExpectedAttempt = iterAttempt->get<uint64_t>();
            if (u64Epoch != iterEpoch->get<uint64_t>() || u64Attempt != u64ExpectedAttempt ||
                jsImportMeta.value("attempt", uint64_t{0}) != u64ExpectedAttempt) {
                return applyResult(false, "lineage_revision_conflict",
                                   "导入任务 epoch/attempt 已变化",
                                   Json{{"current_epoch", u64Epoch},
                                        {"current_attempt", u64Attempt}});
            }
            if (jsTask.value("state", "") != "RUNNING") {
                return applyResult(false, "lineage_invalid_state", "任务不在运行状态",
                                   Json{{"current_state", jsTask.value("state", "")}});
            }
            const uint64_t u64NowMs = iterNow->get<uint64_t>();
            const uint64_t u64LeaseUntil = jsImportMeta.value("lease_until_ms", uint64_t{0});
            // 与 claim 的过期边界一致：claim 只在 `lease > now` 时视为仍有效，因此
            // `now == deadline` 已过期，续期必须拒绝。
            if (u64NowMs >= u64LeaseUntil) {
                return applyResult(false, "lineage_lease_expired", "导入租约已过期",
                                   Json{{"lease_until_ms", u64LeaseUntil}});
            }
            const uint64_t u64Term = iterTerm->get<uint64_t>();
            const uint64_t u64StoredTerm = jsImportMeta.value("lease_term", uint64_t{0});
            if (u64Term < u64StoredTerm) {
                return applyResult(false, "lineage_stale_term", "续期任期落后于已记录任期",
                                   Json{{"current_term", u64StoredTerm}});
            }
            const uint64_t u64NextTerm = std::max(u64StoredTerm, u64Term);
            // 同一命令重放：签发时间与任期都相同即返回既有状态，不重复累加续期次数。
            if (jsImportMeta.value("lease_renewed_at_ms", uint64_t{0}) == u64NowMs &&
                jsImportMeta.value("lease_term", uint64_t{0}) == u64NextTerm) {
                return applyResult(true, std::string(), std::string(),
                                   Json{{"import_id", strImportId},
                                        {"epoch", u64Epoch},
                                        {"attempt", u64Attempt},
                                        {"lease_until_ms", u64LeaseUntil},
                                        {"lease_term", u64NextTerm},
                                        {"lease_renew_count",
                                         jsImportMeta.value("lease_renew_count", uint64_t{0})},
                                        {"replayed", true}});
            }
            if (u64NowMs > std::numeric_limits<uint64_t>::max() - kLineageLeaseMs) {
                return applyResult(false, "invalid_request", "租约截止时间溢出",
                                   Json::object());
            }
            const uint64_t u64NewLeaseUntil = u64NowMs + kLineageLeaseMs;
            if (u64NewLeaseUntil <= u64LeaseUntil) {
                return applyResult(false, "lineage_lease_not_extended",
                                   "续期必须严格延长租约",
                                   Json{{"current_lease_until_ms", u64LeaseUntil}});
            }
            const uint64_t u64RenewCount = jsImportMeta.value("lease_renew_count", uint64_t{0});
            if (u64RenewCount >= kLineageLeaseMaxRenewals) {
                return applyResult(false, "lineage_lease_exhausted", "续期次数已耗尽",
                                   Json{{"max_renewals", kLineageLeaseMaxRenewals}});
            }
            jsImportMeta["lease_until_ms"] = u64NewLeaseUntil;
            jsImportMeta["lease_term"] = u64NextTerm;
            jsImportMeta["lease_renew_count"] = u64RenewCount + 1;
            jsImportMeta["lease_renewed_at_ms"] = u64NowMs;
            if (!m_meta->putGeneric(metastate_detail::kCfMeta,
                                    importMetaKey(strProjectId, strImportId),
                                    dumpJson(jsImportMeta))) {
                return applyStorageFailureResult("租约续期落盘失败");
            }
            return applyResult(true, std::string(), std::string(),
                               Json{{"import_id", strImportId},
                                    {"epoch", u64Epoch},
                                    {"attempt", u64Attempt},
                                    {"lease_until_ms",
                                     jsImportMeta["lease_until_ms"]},
                                    {"lease_term", jsImportMeta["lease_term"]},
                                    {"lease_renew_count", u64RenewCount + 1}});
        }
        if (strAction == "complete_import_lease") {
            const std::string strImportId = stringOrEmpty(jsCmd, "import_id");
            const std::string strOutcome = stringOrEmpty(jsCmd, "outcome");
            const auto iterEpoch = jsCmd.find("expected_epoch");
            const auto iterAttempt = jsCmd.find("expected_attempt");
            const auto iterTerm = jsCmd.find("term");
            const auto iterDeadline = jsCmd.find("expected_lease_until_ms");
            const auto iterNow = jsCmd.find("now_ms");
            if (strImportId.size() != 32 ||
                (strOutcome != "finish" && strOutcome != "fail") ||
                iterEpoch == jsCmd.end() || !iterEpoch->is_number_unsigned() ||
                iterAttempt == jsCmd.end() || !iterAttempt->is_number_unsigned() ||
                iterTerm == jsCmd.end() || !iterTerm->is_number_unsigned() ||
                iterDeadline == jsCmd.end() || !iterDeadline->is_number_unsigned() ||
                iterNow == jsCmd.end() || !iterNow->is_number_unsigned()) {
                return applyResult(false, "invalid_request", "租约终结字段非法",
                                   Json::object());
            }
            const auto optTask = readMetaJson(*m_meta, importKey(strProjectId, strImportId));
            const auto optMeta = readMetaJson(*m_meta,
                                              importMetaKey(strProjectId, strImportId));
            if (!optTask.has_value() || !optMeta.has_value()) {
                return applyResult(false, "not_found", "导入任务不存在", Json::object());
            }
            const uint64_t u64Epoch = optMeta->value("epoch", uint64_t{0});
            const uint64_t u64Attempt = optTask->value("attempt", uint64_t{0});
            const uint64_t u64ExpectedAttempt = iterAttempt->get<uint64_t>();
            const uint64_t u64CurrentLease = optMeta->value("lease_until_ms", uint64_t{0});
            const uint64_t u64Term = optMeta->value("lease_term", uint64_t{0});
            if (u64Epoch != iterEpoch->get<uint64_t>() || u64Attempt != u64ExpectedAttempt ||
                optMeta->value("attempt", uint64_t{0}) != u64ExpectedAttempt) {
                return applyResult(false, "lineage_revision_conflict",
                                   "导入任务 epoch/attempt 已变化",
                                   Json{{"current_epoch", u64Epoch},
                                        {"current_attempt", u64Attempt}});
            }
            if (optTask->value("state", "") != "RUNNING") {
                return applyResult(false, "lineage_invalid_state", "任务不在运行状态",
                                   Json{{"current_state", optTask->value("state", "")}});
            }
            if (u64Term > iterTerm->get<uint64_t>()) {
                return applyResult(false, "lineage_stale_term", "终结任期落后于已记录任期",
                                   Json{{"current_term", u64Term}});
            }
            // 已签发截止时间围栏：续期/接管会改写该值；不等即说明调用方持有的是旧租约。
            if (u64CurrentLease != iterDeadline->get<uint64_t>()) {
                return applyResult(false, "lineage_lease_revision_conflict",
                                   "租约截止时间已变化",
                                   Json{{"current_lease_until_ms", u64CurrentLease}});
            }
            if (iterNow->get<uint64_t>() >= u64CurrentLease) {
                return applyResult(false, "lineage_lease_expired", "导入租约已过期",
                                   Json{{"lease_until_ms", u64CurrentLease}});
            }
            // 围栏全部通过后复用 cv11 的 finish/fail 主体，避免两套落盘逻辑漂移。
            Json jsInner = jsCmd;
            jsInner["op"] = cmd::kLineageImportState;
            jsInner["action"] = strOutcome;
            jsInner.erase("outcome");
            jsInner.erase("expected_attempt");
            jsInner.erase("term");
            jsInner.erase("expected_lease_until_ms");
            jsInner.erase("now_ms");
            return applyLineageCommandInner(jsInner);
        }        if (strAction == "reclaim_generation") {
            const auto iterTarget = jsCmd.find("target_generation");
            const auto iterActive = jsCmd.find("expected_active");
            const auto iterBuilding = jsCmd.find("expected_building");
            const auto iterTerm = jsCmd.find("term");
            const auto iterMaxKeys = jsCmd.find("max_keys");
            if (iterTarget == jsCmd.end() || !iterTarget->is_number_unsigned() ||
                iterActive == jsCmd.end() || !iterActive->is_number_unsigned() ||
                iterBuilding == jsCmd.end() || !iterBuilding->is_number_unsigned() ||
                iterTerm == jsCmd.end() || !iterTerm->is_number_unsigned() ||
                iterMaxKeys == jsCmd.end() || !iterMaxKeys->is_number_unsigned()) {
                return applyResult(false, "invalid_request", "代回收字段非法", Json::object());
            }
            const uint64_t u64Target = iterTarget->get<uint64_t>();
            const uint64_t u64ExpectedActive = iterActive->get<uint64_t>();
            const uint64_t u64ExpectedBuilding = iterBuilding->get<uint64_t>();
            const uint64_t u64MaxKeys = iterMaxKeys->get<uint64_t>();
            if (u64MaxKeys == 0 || u64MaxKeys > kLineageReclaimMaxKeysLimit) {
                return applyResult(false, "invalid_request", "代回收键数上限非法",
                                   Json{{"max_keys_limit", kLineageReclaimMaxKeysLimit}});
            }
            Json jsGeneration;
            bool bHasRecord = false;
            if (!readGenerationRecord(*m_meta, strProjectId, jsGeneration, bHasRecord)) {
                return applyResult(false, "lineage_corrupt_record", "generation 记录损坏",
                                   Json::object());
            }
            const uint64_t u64Active = jsGeneration.value("active", uint64_t{1});
            uint64_t u64BuildingNow = 0;
            if (const auto iter = jsGeneration.find("building");
                iter != jsGeneration.end() && !iter->is_null()) {
                if (iter->is_number_unsigned()) {
                    u64BuildingNow = iter->get<uint64_t>();
                } else if (iter->is_number_integer() && iter->get<int64_t>() >= 0) {
                    u64BuildingNow = static_cast<uint64_t>(iter->get<int64_t>());
                } else {
                    return applyResult(false, "lineage_corrupt_record",
                                       "generation.building 形状非法", Json::object());
                }
            }
            if (u64Active != u64ExpectedActive) {
                return applyResult(false, "lineage_revision_conflict",
                                   "active 代已变化",
                                   Json{{"current_active", u64Active}});
            }
            // 有在途 building 代时一律拒绝：回收的键可能正是该重建准备 finish 的输入。
            if (u64BuildingNow != 0 || u64ExpectedBuilding != 0) {
                return applyResult(false, "lineage_rebuild_in_flight",
                                   "有在途 building 代，拒绝回收",
                                   Json{{"current_building", u64BuildingNow}});
            }
            if (u64Target == 0 || u64Target > u64Active) {
                return applyResult(false, "lineage_invalid_state",
                                   "只能回收不晚于 active 的 building 副本",
                                   Json{{"target_generation", u64Target},
                                        {"current_active", u64Active}});
            }
            // 游标单独存：prepare/finish 会整体覆盖 generation 记录，不能把回收进度放在那里。
            Json jsCursor = {{"reclaimed_through", 0}, {"reclaim_term", 0}};
            if (const auto optCursor = readMetaJson(*m_meta,
                                                    generationReclaimKey(strProjectId));
                optCursor.has_value()) {
                if (!optCursor->is_object()) {
                    return applyResult(false, "lineage_corrupt_record",
                                       "代回收游标损坏", Json::object());
                }
                jsCursor = *optCursor;
            }
            const uint64_t u64ReclaimedThrough =
                jsCursor.value("reclaimed_through", uint64_t{0});
            // 崩溃重放：同一 Raft 条目已删过本批键，不得从 prefix 头再删下一页。
            if (u64ApplyIndex != 0 &&
                jsCursor.value("apply_index", uint64_t{0}) == u64ApplyIndex) {
                return applyResult(true, std::string(), std::string(),
                                   Json{{"reclaimed", 0},
                                        {"target_generation", u64Target},
                                        {"replayed", true},
                                        {"reclaimed_through", u64ReclaimedThrough}});
            }
            if (u64Target <= u64ReclaimedThrough) {
                // 幂等重放：已回收的代号不复活、不重复写。
                return applyResult(true, std::string(), std::string(),
                                   Json{{"reclaimed", 0},
                                        {"target_generation", u64Target},
                                        {"fully_reclaimed", true},
                                        {"reclaimed_through", u64ReclaimedThrough}});
            }
            // 连续推进：目标必须正好是下一个未回收代，避免跳过中间代后把标量游标推过头。
            if (u64Target != u64ReclaimedThrough + 1) {
                return applyResult(false, "lineage_generation_gap",
                                   "必须按代连续回收",
                                   Json{{"expected_target", u64ReclaimedThrough + 1},
                                        {"target_generation", u64Target}});
            }
            const uint64_t u64Term = iterTerm->get<uint64_t>();
            const uint64_t u64StoredTerm = jsCursor.value("reclaim_term", uint64_t{0});
            if (u64Term < u64StoredTerm) {
                return applyResult(false, "lineage_stale_term",
                                   "回收任期落后于已记录任期",
                                   Json{{"current_term", u64StoredTerm}});
            }
            // 无需扫描历史维护任务：generation.building 为空 + process/finish 的 building
            // 指针围栏已证明没有旧重建还能消费这些键。只回收 building staging 前缀，
            // canonical entity/edge 不动，剩余 canonical 保留另行评估。
            const std::string strPrefix =
                lineage::LineageStore::buildingPrefix(strProjectId, u64Target);
            const MetaState::ScanPage page = m_meta->scanGenericWithKeysFrom(
                metastate_detail::kCfMeta, strPrefix, std::string(), u64MaxKeys);
            if (page.m_bError) {
                return applyStorageFailureResult("退役代扫描失败");
            }
            std::vector<MetaState::RawWrite> vWrites;
            vWrites.reserve(page.m_vEntries.size() + 1);
            for (const MetaState::RawEntry &entry : page.m_vEntries) {
                vWrites.push_back(MetaState::rawDelete(metastate_detail::kCfMeta, entry.m_strKey));
            }
            const bool bFullyReclaimed = !page.m_bTruncated;
            if (bFullyReclaimed) {
                jsCursor["reclaimed_through"] = u64Target;
            }
            jsCursor["schema_version"] = 1;
            jsCursor["apply_index"] = u64ApplyIndex;
            jsCursor["reclaim_term"] = std::max(u64StoredTerm, u64Term);
            jsCursor["updated_at"] = stringOrEmpty(jsCmd, "now");
            vWrites.push_back(MetaState::rawPut(
                metastate_detail::kCfMeta, generationReclaimKey(strProjectId),
                dumpJson(jsCursor)));
            // cv24 清理标记：从此刻起，延迟/旧 writer 的 prepare/process/finish 受结构围栏
            // 约束。未发生过 cv24 回收的项目没有该键，cv11 历史重放保持原语义。
            vWrites.push_back(MetaState::rawPut(
                metastate_detail::kCfMeta,
                "lineage/rebuild_fence/" + encodeSegment(strProjectId),
                dumpJson({{"schema_version", 1},
                          {"project_id", strProjectId},
                          {"created_at", stringOrEmpty(jsCmd, "now")},
                          {"term", u64Term},
                          {"source", "reclaim_generation"}})));
            if (!m_meta->applyBatch(vWrites)) {
                return applyStorageFailureResult("退役代回收落盘失败");
            }
            return applyResult(true, std::string(), std::string(),
                               Json{{"reclaimed", page.m_vEntries.size()},
                                    {"target_generation", u64Target},
                                    {"fully_reclaimed", bFullyReclaimed},
                                    {"reclaimed_through",
                                     jsCursor.value("reclaimed_through",
                                                    u64ReclaimedThrough)}});
        }
        return applyResult(false, "invalid_request", "未知血缘维护动作", Json::object());
    }
    return applyResult(false, "invalid_request", "未知血缘命令", Json::object());
}

EngineResult DistributedEngine::lineageAdmin(bool bEnabled, uint64_t u64ExpectedRevision,
                                             int64_t i64NowMs, const std::string &strUserId,
                                             const std::string &strSessionDigest) {
    const auto optAuth = lineageUserAuth(std::string(), strUserId, strSessionDigest, "admin");
    if (!optAuth.has_value()) {
        return lineageAuthRequired();
    }
    const std::string strUpdatedAt = formatRfc3339(
        std::chrono::system_clock::time_point(std::chrono::milliseconds(i64NowMs)));
    return translateLineageCommit(
        commitLineage(cmd::encodeLineageAdmin(bEnabled, u64ExpectedRevision, strUpdatedAt,
                                              i64NowMs),
                      optAuth.value()),
        "血缘功能开关");
}

EngineResult DistributedEngine::lineageIngest(const std::string &strProjectId,
                                              const std::vector<Json> &vFacts) {
    return translateLineageCommit(
        commitLineage(cmd::encodeLineageIngest(strProjectId, vFacts, nowRfc3339()),
                      lineageInternalAuth(strProjectId)),
        "血缘事实登记");
}

EngineResult DistributedEngine::lineageCapability(const std::string &strProjectId) {
    if (!ensureFreshRead()) {
        return lineageError(503, "database_unavailable", "元数据未跟上 Leader，请重试");
    }
    lineage::LineageStore store(*m_meta);
    lineage::FeatureState feature;
    uint64_t u64Seq = 0;
    if (!store.readFeature(feature) || !store.readRegistrationSeq(strProjectId, u64Seq)) {
        return lineageError(503, "database_unavailable", "血缘元数据读取失败");
    }
    // 三态口径：enabled 是当前开关；automatic_registration/external_import 表示代码能力
    // （schema 只有布尔，覆盖面另见 docs/lineage-implementation-status.md）；
    // backfill_state 从持久化维护任务动态读取，不再写死 NOT_STARTED。
    std::string strBackfillState = "NOT_STARTED";
    for (const MetaState::RawEntry &entry : m_meta->scanGenericWithKeys(
             metastate_detail::kCfMeta,
             "lineage/maintenance/" + encodeSegment(strProjectId) + "/")) {
        try {
            const Json jsTask = parseJsonStrict(entry.m_strValue, "maintenance task");
            if (jsTask.value("kind", "") != "BACKFILL") {
                continue;
            }
            const std::string strState = jsTask.value("state", "");
            if (strState == "RUNNING" || strState == "COMPLETE" || strState == "PARTIAL") {
                strBackfillState = strState;
            }
        } catch (const std::exception &) {
            continue;
        }
    }
    return {200, {{"enabled", feature.m_bEnabled},
                  {"command_version", 11},
                  {"automatic_registration", true},
                  {"external_import", true},
                  {"supported_kinds", supportedKinds()},
                  {"limits", capabilityLimits()},
                  {"registration_seq", u64Seq},
                  {"index_watermark", u64Seq},
                  {"backfill_state", strBackfillState}}};
}

EngineResult DistributedEngine::lineageListParsers() {
    const std::vector<std::pair<std::string, std::string>> vParsers = {
        {"platform_package", "NATIVE"},   {"platform_conversion", "NATIVE"},
        {"platform_annotation", "NATIVE"}, {"platform_qc", "NATIVE"},
        {"platform_review", "NATIVE"},    {"platform_snapshot", "NATIVE"},
        {"episode_summary", "EXTERNAL"},  {"training_run", "EXTERNAL"},
        {"checkpoint", "EXTERNAL"},       {"data_usage", "EXTERNAL"},
        {"evaluation", "EXTERNAL"},       {"candidate", "EXTERNAL"},
        {"model_release", "EXTERNAL"},    {"model_adaptation", "EXTERNAL"},
        {"runtime_manifest", "EXTERNAL"}, {"deployment_event", "EXTERNAL"},
        {"runtime_event", "EXTERNAL"},    {"runtime_loaded", "EXTERNAL"},
    };
    Json jsItems = Json::array();
    for (const auto &pairParser : vParsers) {
        jsItems.push_back({{"record_type", pairParser.first},
                           {"payload_schema_version", 1},
                           {"origin", pairParser.second},
                           {"payload_definition",
                            pairParser.second == "NATIVE" ? "native_fact" : pairParser.first}});
    }
    return {200, {{"schema_version", 1}, {"items", jsItems}}};
}

EngineResult DistributedEngine::lineageQuery(const std::string &strProjectId,
                                             const std::string &strDirection,
                                             const Json &jsRequest, const std::string &strUserId,
                                             const std::string &strSessionDigest,
                                             const std::string &strIdempotencyKey) {
    const auto optAuth =
        lineageUserAuth(strProjectId, strUserId, strSessionDigest, kLineageReadPermission);
    if (!optAuth.has_value()) {
        return lineageAuthRequired();
    }
    if (!ensureFreshRead()) {
        return lineageError(503, "database_unavailable", "元数据未跟上 Leader，请重试");
    }
    if (strDirection != "TRACE" && strDirection != "IMPACT") {
        return lineageError(400, "invalid_request", "查询方向非法");
    }
    if (!jsRequest.is_object() || !jsRequest.contains("root")) {
        return lineageError(400, "invalid_request", "缺少 root");
    }
    std::string strError;
    if (!lineage::validateEntityRef(jsRequest["root"], strError)) {
        return lineageError(400, "invalid_request", "root 非法：" + strError);
    }
    std::vector<std::string> vPurposes;
    if (!readPurposes(jsRequest, vPurposes, strError)) {
        return lineageError(400, "invalid_request", strError);
    }
    size_t nMaxDepth = kDefaultMaxDepth;
    size_t nMaxNodes = kDefaultMaxNodes;
    size_t nMaxEdges = kDefaultMaxEdges;
    if (!readOptionalSize(jsRequest, "max_depth", kDefaultMaxDepth, kHardMaxDepth, nMaxDepth,
                          strError) ||
        !readOptionalSize(jsRequest, "max_nodes", kDefaultMaxNodes, kHardMaxNodes, nMaxNodes,
                          strError) ||
        !readOptionalSize(jsRequest, "max_edges", kDefaultMaxEdges, kHardMaxEdges, nMaxEdges,
                          strError)) {
        return lineageError(400, "invalid_request", strError);
    }
    lineage::LineageStore store(*m_meta);
    lineage::FeatureState feature;
    if (!store.readFeature(feature)) {
        return lineageError(503, "database_unavailable", "血缘功能状态读取失败");
    }
    if (!feature.m_bEnabled) {
        return lineageError(409, "lineage_disabled", "血缘功能未启用；历史报告仍可读取");
    }
    uint64_t u64CurrentSeq = 0;
    if (!store.readRegistrationSeq(strProjectId, u64CurrentSeq)) {
        return lineageError(503, "database_unavailable", "登记水位读取失败");
    }
    uint64_t u64AsOf = u64CurrentSeq;
    const auto iterAsOf = jsRequest.find("as_of_registration_seq");
    if (iterAsOf != jsRequest.end()) {
        if (iterAsOf->is_number_unsigned()) {
            u64AsOf = iterAsOf->get<uint64_t>();
        } else if (iterAsOf->is_number_integer() && iterAsOf->get<int64_t>() >= 0) {
            u64AsOf = static_cast<uint64_t>(iterAsOf->get<int64_t>());
        } else {
            return lineageError(400, "invalid_request", "as_of_registration_seq 必须是非负整数");
        }
        if (u64AsOf > u64CurrentSeq) {
            return lineageError(400, "lineage_watermark_out_of_range",
                                "请求水位高于当前已提交水位",
                                {{"requested_registration_seq", u64AsOf},
                                 {"current_registration_seq", u64CurrentSeq}});
        }
    }
    const Json jsRoot = jsRequest["root"];
    const std::string strRootNode = lineage::nodeId(strProjectId, jsRoot);
    uint64_t u64ActiveGeneration = 1;
    if (const auto optGen =
            readMetaJson(*m_meta, "lineage/generation/" + encodeSegment(strProjectId));
        optGen.has_value()) {
        u64ActiveGeneration = optGen->value("active", uint64_t{1});
    }
    std::vector<Json> vNodes;
    std::vector<Json> vEdges;
    const auto tpScanStart = std::chrono::steady_clock::now();
    if (!store.scanGraph(strProjectId, vNodes, vEdges)) {
        return lineageError(503, "database_unavailable", "血缘图读取失败");
    }
    // 查询预算：扫描边数与单调时钟；超限时明确拒绝，不裁剪成看似完整的报告。
    if (vEdges.size() > kMaxScanEdges) {
        return lineageError(422, "lineage_scan_limit", "扫描边数超过上限",
                            {{"scan_edges", vEdges.size()}, {"max_scan_edges", kMaxScanEdges}});
    }
    if (std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - tpScanStart).count() > kQueryTimeoutMs) {
        return lineageError(422, "lineage_time_limit", "查询扫描超过时间预算",
                            {{"timeout_ms", kQueryTimeoutMs}});
    }
    lineage::GraphSnapshot snapshot;
    bool bRootKnown = false;
    for (const Json &jsNode : vNodes) {
        if (jsNode.value("first_seq", uint64_t{0}) > u64AsOf) {
            continue;
        }
        if (jsNode.value("generation", uint64_t{1}) != u64ActiveGeneration) {
            continue;
        }
        lineage::StoredNode node;
        node.m_strNodeId = jsNode.value("node_id", "");
        node.m_jsRef = jsNode.value("ref", Json::object());
        node.m_strState = jsNode.value("state", "KNOWN");
        // 修订链投影：取 seq <= as_of 的最后一次状态，旧记录无 revisions 时用当前 state。
        if (jsNode.contains("revisions") && jsNode["revisions"].is_array()) {
            for (const Json &jsRevision : jsNode["revisions"]) {
                if (jsRevision.value("seq", uint64_t{0}) <= u64AsOf &&
                    jsRevision.contains("state") && jsRevision["state"].is_string()) {
                    node.m_strState = jsRevision["state"].get<std::string>();
                }
            }
        }
        if (node.m_strNodeId == strRootNode) {
            bRootKnown = true;
        }
        snapshot.m_vNodes.push_back(std::move(node));
    }
    if (!bRootKnown) {
        return lineageError(404, "not_found", "根实体未登记");
    }
    for (const Json &jsEdge : vEdges) {
        const uint64_t u64EdgeFrom = jsEdge.value("valid_from_seq", uint64_t{0});
        if (u64EdgeFrom > u64AsOf) {
            continue;
        }
        if (jsEdge.value("generation", uint64_t{1}) != u64ActiveGeneration) {
            continue;
        }
        // 有效区间：[valid_from, valid_to)；决策关闭的边在关闭水位起不可见。
        if (jsEdge.contains("valid_to_seq") && jsEdge["valid_to_seq"].is_number_unsigned() &&
            u64AsOf >= jsEdge["valid_to_seq"].get<uint64_t>()) {
            continue;
        }
        if (jsEdge.contains("valid_to_seq") && jsEdge["valid_to_seq"].is_number_integer() &&
            jsEdge["valid_to_seq"].get<int64_t>() >= 0 &&
            u64AsOf >= static_cast<uint64_t>(jsEdge["valid_to_seq"].get<int64_t>())) {
            continue;
        }
        lineage::StoredEdge edge;
        edge.m_strRelationId = jsEdge.value("relation_id", "");
        edge.m_strType = jsEdge.value("type", "");
        edge.m_strFromNodeId = jsEdge.value("from_node_id", "");
        edge.m_strToNodeId = jsEdge.value("to_node_id", "");
        edge.m_strScope = jsEdge.value("scope", "");
        edge.m_strFactSha256 = jsEdge.value("fact_sha256", "");
        if (jsEdge.contains("input_roles") && jsEdge["input_roles"].is_array()) {
            for (const Json &jsRole : jsEdge["input_roles"]) {
                if (jsRole.is_string()) {
                    edge.m_vInputRoles.push_back(jsRole.get<std::string>());
                }
            }
        }
        if (jsEdge.contains("evidence_id") && jsEdge["evidence_id"].is_string()) {
            edge.m_vEvidenceIds.push_back(jsEdge["evidence_id"].get<std::string>());
        }
        edge.m_u64ValidFromSeq = u64EdgeFrom;
        if (jsEdge.contains("valid_to_seq")) {
            edge.m_jsValidToSeq = jsEdge["valid_to_seq"];
        }
        snapshot.m_vEdges.push_back(std::move(edge));
    }
    {
        // 查询时派生端点定义：只认在 as_of 与当前代次内仍有效的 native
        // platform_conversion.materialized_in，且 from/to 与事实冻结结果包 pin 完全一致。
        // 不改 apply/Raft 记录，也不从外部或同类关系推断节点身份。
        std::set<std::string> setActiveMaterialized;
        for (const lineage::StoredEdge &edge : snapshot.m_vEdges) {
            if (edge.m_strType == "materialized_in") {
                setActiveMaterialized.insert(edge.m_strRelationId);
            }
        }
        std::map<std::string, Json> mapCanonicalDerived;
        std::set<std::string> setCanonicalConflict;
        std::vector<Json> vFacts;
        if (store.listFacts(strProjectId, vFacts)) {
            for (const Json &jsFact : vFacts) {
                if (jsFact.value("first_seq", uint64_t{0}) > u64AsOf) {
                    continue;
                }
                for (const Json &jsGap : jsFact.value("gaps", Json::array())) {
                    if (jsGap.is_object()) {
                        snapshot.m_vGaps.push_back(jsGap);
                    }
                }
                if (jsFact.value("record_type", "") != "platform_conversion") {
                    continue;
                }
                const auto iterSubject = jsFact.find("subject");
                PinnedRef subject;
                if (iterSubject == jsFact.end() ||
                    !readTypedPinnedRef(*iterSubject, "package", subject)) {
                    continue;
                }
                const std::string strFactSha = jsFact.value("record_sha256", "");
                if (!isLowerHexText(strFactSha, 64)) {
                    continue;
                }
                const auto iterLinks = jsFact.find("links");
                if (iterLinks == jsFact.end() || !iterLinks->is_array()) {
                    continue;
                }
                for (const Json &jsLink : *iterLinks) {
                    if (!jsLink.is_object() ||
                        jsLink.value("type", "") != "materialized_in" ||
                        jsLink.value("scope", "") != "RECORD") {
                        continue;
                    }
                    const auto iterFrom = jsLink.find("from");
                    const auto iterTo = jsLink.find("to");
                    if (iterFrom == jsLink.end() || iterTo == jsLink.end() ||
                        !iterFrom->is_object()) {
                        continue;
                    }
                    PinnedRef derived;
                    PinnedRef materializedPackage;
                    const auto iterEpisodeIndex = iterFrom->find("episode_index");
                    uint64_t u64EpisodeIndex = 0;
                    if (!readTypedPinnedRef(*iterFrom, "derived_episode", derived) ||
                        !readTypedPinnedRef(*iterTo, "package", materializedPackage) ||
                        iterEpisodeIndex == iterFrom->end() ||
                        !readNonNegativeUint(*iterEpisodeIndex, u64EpisodeIndex) ||
                        !samePinnedRef(derived, subject) ||
                        !samePinnedRef(materializedPackage, subject)) {
                        continue;
                    }
                    const std::string strRelationId = lineage::relationId(
                        strProjectId, *iterFrom, *iterTo, "materialized_in", "RECORD",
                        strFactSha);
                    if (!setActiveMaterialized.contains(strRelationId)) {
                        continue;
                    }
                    const std::string strDerivedNode = lineage::nodeId(strProjectId, *iterFrom);
                    const auto iterCanonical = mapCanonicalDerived.find(strDerivedNode);
                    if (iterCanonical == mapCanonicalDerived.end()) {
                        mapCanonicalDerived.emplace(strDerivedNode, *iterFrom);
                    } else if (canonicalJson(iterCanonical->second) != canonicalJson(*iterFrom)) {
                        // 同一 node_id（entityIdentity 不含 derived digest）出现冲突 pin：
                        // 不选中任何一个，避免把错误摘要提升为 KNOWN。
                        setCanonicalConflict.insert(strDerivedNode);
                    }
                }
            }
        }
        for (lineage::StoredNode &node : snapshot.m_vNodes) {
            if (node.m_strState != "PENDING_REFERENCE") {
                continue;
            }
            const auto iterCanonical = mapCanonicalDerived.find(node.m_strNodeId);
            if (iterCanonical == mapCanonicalDerived.end() ||
                setCanonicalConflict.contains(node.m_strNodeId)) {
                continue;
            }
            const Json &jsCanonical = iterCanonical->second;
            if (node.m_jsRef.is_object() && node.m_jsRef.contains("digest")) {
                // 已有摘要的占位 ref 必须与冻结派生 pin 完全一致，绝不覆盖冲突摘要。
                if (canonicalJson(node.m_jsRef) != canonicalJson(jsCanonical)) {
                    continue;
                }
            } else if (node.m_jsRef.is_object()) {
                // 端点由旧事实先占位且未携摘要：只在所有有效规范事实一致时补全精确 ref。
                node.m_jsRef = jsCanonical;
            } else {
                continue;
            }
            node.m_strState = "KNOWN";
        }
    }
    lineage::QueryRequest request;
    request.m_strProjectId = strProjectId;
    request.m_jsRoot = jsRoot;
    request.m_direction = strDirection == "TRACE" ? lineage::QueryDirection::kTrace
                                                  : lineage::QueryDirection::kImpact;
    request.m_vPurposes = vPurposes;
    request.m_u64AsOfRegistrationSeq = u64AsOf;
    request.m_nMaxDepth = nMaxDepth;
    request.m_nMaxNodes = nMaxNodes;
    request.m_nMaxEdges = nMaxEdges;
    lineage::QueryResult result;
    if (!lineage::runLineageQuery(snapshot, request, result)) {
        return lineageError(422, "invalid_request", "查询执行失败：" + result.m_strError);
    }
    // 项目报告配额：已存报告数达上限时拒绝新建（历史报告仍可读）。
    // 在拒绝之前，若首次 cv24 校正尚未完成，先提交一页 cv24 校正：旧墓碑只计为不可见，
    // 修正历史虚高；校正失败（含集群版本过旧）不改变原 429 语义。完成后不再重复扫描。
    uint64_t u64ReportsNow = readQuota(*m_meta, strProjectId).value("reports", uint64_t{0});
    if (u64ReportsNow >= kMaxReportsPerProject) {
        Json jsMarker;
        bool bMarkerPresent = false;
        bool bInProgress = false;
        std::string strMarkerError;
        const bool bMarkerOk = readQuotaReconcileMarker(
            *m_meta, strProjectId, jsMarker, bMarkerPresent, bInProgress, strMarkerError);
        if (bMarkerOk && (!bMarkerPresent || bInProgress)) {
            (void)translateLineageCommit(
                commitLineage(cmd::encodeLineageReconcileReportQuota(
                                  strProjectId, nowRfc3339(), "publish_quota_precheck"),
                              lineageInternalAuth(strProjectId)),
                "配额校正");
            u64ReportsNow = readQuota(*m_meta, strProjectId).value("reports", uint64_t{0});
        }
        if (u64ReportsNow >= kMaxReportsPerProject) {
            return lineageError(429, "lineage_quota_exceeded", "项目报告数达到上限",
                                {{"limit", kMaxReportsPerProject}});
        }
    }
    const std::string strObservedAt = nowRfc3339();
    Json jsPurposes = Json::array();
    for (const std::string &strPurpose : vPurposes) {
        jsPurposes.push_back(strPurpose);
    }
    Json jsReport = buildReport(strProjectId, strDirection, jsRoot, jsPurposes, u64AsOf,
                                strObservedAt, result);
    if (dumpJson(jsReport).size() > kMaxReportBytes) {
        return lineageError(422, "lineage_byte_limit", "报告超过字节预算",
                            {{"max_report_bytes", kMaxReportBytes}});
    }
    const std::string strQueryId = sha256Hex(canonicalJson(jsReport)).substr(0, 32);
    jsReport["query_id"] = strQueryId;
    // 报告正文走 Blob（§9.3/§13.1）：命令只带头部与引用，避免大正文进入 Raft。
    const std::string strReportSha = sha256Hex(canonicalJson(jsReport));
    const std::string strReportBlobId = randomId();
    const std::string strReportBytes = dumpJson(jsReport);
    const EngineResult storedBlob =
        writeObjectChunks(strProjectId, strReportBlobId, strReportSha, strReportBytes);
    if (storedBlob.m_nStatus != 200) {
        return storedBlob;
    }
    Json jsHeader = jsReport;
    for (const char *pszCollection : {"nodes", "edges", "gaps", "impacts"}) {
        jsHeader.erase(pszCollection);
    }
    const EngineResult published = translateLineageCommit(
        commitLineage(cmd::encodeLineageQueryPublishBlob(strProjectId, strQueryId,
                                                         strReportBlobId, strReportSha, jsHeader,
                                                         strObservedAt),
                      optAuth.value(), strIdempotencyKey,
                      sha256Hex(canonicalJson(jsRequest))),
        "血缘报告发布");
    if (published.m_nStatus != 200) {
        return published;
    }
    // applyLineageCommand 命中同键同指纹时返回 {replayed:true, response:{...}}；
    // 其中 response 是本命令首次成功时的权威报告身份。此时不得用本次新生成的
    // jsReport（observed_at 已变化）构建 page，否则同键重放会得到不同 query_id。
    const auto iterReplayed = published.m_jsBody.find("replayed");
    if (iterReplayed != published.m_jsBody.end() && iterReplayed->is_boolean() &&
        iterReplayed->get<bool>()) {
        const auto iterCached = published.m_jsBody.find("response");
        if (iterCached == published.m_jsBody.end() || !iterCached->is_object()) {
            return lineageError(503, "database_unavailable", "幂等回放响应缺少报告引用");
        }
        const std::string strReplayId = stringOrEmpty(*iterCached, "query_id");
        const std::string strReplaySha = stringOrEmpty(*iterCached, "report_sha256");
        if (!isLowerHexText(strReplayId, 32) || !isLowerHexText(strReplaySha, 64)) {
            return lineageError(503, "database_unavailable", "幂等回放响应中的报告引用非法");
        }
        // 原报告仍须可读；lineageGetQuery 会复核本机读水位并尊重 purge（410），
        // 不以本次新生成的 blob 复活已清理报告。
        EngineResult replayPage = lineageGetQuery(strProjectId, strReplayId, 0, "");
        if (replayPage.m_nStatus != 200) {
            return replayPage;
        }
        if (stringOrEmpty(replayPage.m_jsBody, "report_sha256") != strReplaySha) {
            return lineageError(503, "database_unavailable", "幂等回放报告摘要不一致");
        }
        freezeQueryPostOverlay(replayPage.m_jsBody);
        return replayPage;
    }
    Json jsPage;
    if (!buildPage(jsReport, strReportSha, kDefaultQueryLimit, std::string(), jsPage, strError)) {
        return lineageError(500, "invalid_request", "报告分页失败");
    }
    freezeQueryPostOverlay(jsPage);
    return {200, jsPage};
}

bool DistributedEngine::loadLineageReport(const std::string &strProjectId,
                                           const Json &jsRecord, Json &jsReport,
                                           std::string &strError) {
    if (jsRecord.contains("report_blob_id") && jsRecord["report_blob_id"].is_string()) {
        std::string strBytes;
        if (!readBlobFromMetadata(strProjectId, jsRecord["report_blob_id"].get<std::string>(),
                                  strBytes, 64ULL << 20)) {
            strError = "报告 Blob 不可读";
            return false;
        }
        if (sha256Hex(strBytes) != jsRecord.value("report_sha256", std::string())) {
            strError = "报告 Blob 摘要不符";
            return false;
        }
        try {
            jsReport = parseJsonStrict(strBytes, "lineage report");
            return true;
        } catch (const std::exception &) {
            strError = "报告 Blob 不是合法 JSON";
            return false;
        }
    }
    if (jsRecord.contains("report") && jsRecord["report"].is_object()) {
        jsReport = jsRecord["report"];
        return true;
    }
    strError = "报告正文缺失";
    return false;
}

EngineResult DistributedEngine::lineageGetQuery(const std::string &strProjectId,
                                                const std::string &strQueryId, int nLimit,
                                                const std::string &strCursor) {
    if (!ensureFreshRead()) {
        return lineageError(503, "database_unavailable", "元数据未跟上 Leader，请重试");
    }
    const std::optional<Json> optRecord = readQueryRecord(*m_meta, strProjectId, strQueryId);
    if (!optRecord.has_value()) {
        return lineageError(404, "not_found", "报告不存在");
    }
    if (optRecord->value("purged", false)) {
        return lineageError(410, "lineage_query_purged", "报告已清理");
    }
    const size_t nPageLimit =
        nLimit <= 0 ? kDefaultQueryLimit : std::min(static_cast<size_t>(nLimit), kMaxQueryLimit);
    Json jsPage;
    std::string strError;
    Json jsReportBody;
    std::string strReportError;
    if (!loadLineageReport(strProjectId, *optRecord, jsReportBody, strReportError)) {
        return lineageError(503, "database_unavailable", strReportError);
    }
    if (!buildPage(jsReportBody, optRecord->value("report_sha256", ""), nPageLimit,
                   strCursor, jsPage, strError)) {
        return lineageError(400, "invalid_request", strError);
    }
    return {200, jsPage};
}

EngineResult DistributedEngine::lineageExportQuery(const std::string &strProjectId,
                                                   const std::string &strQueryId,
                                                   const std::string &strFormat) {
    if (!ensureFreshRead()) {
        return lineageError(503, "database_unavailable", "元数据未跟上 Leader，请重试");
    }
    if (strFormat != "json" && strFormat != "csv") {
        return lineageError(400, "invalid_request", "format 只支持 json 或 csv");
    }
    const std::optional<Json> optRecord = readQueryRecord(*m_meta, strProjectId, strQueryId);
    if (!optRecord.has_value()) {
        return lineageError(404, "not_found", "报告不存在");
    }
    if (optRecord->value("purged", false)) {
        return lineageError(410, "lineage_query_purged", "报告已清理");
    }
    Json jsReport;
    std::string strReportError;
    if (!loadLineageReport(strProjectId, *optRecord, jsReport, strReportError)) {
        return lineageError(503, "database_unavailable", strReportError);
    }
    const std::string strReportSha = optRecord->value("report_sha256", "");
    std::string strBody;
    std::string strContentType;
    if (strFormat == "json") {
        std::vector<std::string> vEvidenceIds;
        for (const char *pCollection : {"nodes", "edges", "impacts"}) {
            for (const Json &jsRow : jsReport.value(pCollection, Json::array())) {
                for (const Json &jsEvidence : jsRow.value("evidence_ids", Json::array())) {
                    if (jsEvidence.is_string()) {
                        vEvidenceIds.push_back(jsEvidence.get<std::string>());
                    }
                }
            }
        }
        strBody = dumpJson({{"report", jsReport},
                            {"report_sha256", strReportSha},
                            {"availability_overlay",
                             availabilityOverlay(*m_meta, strProjectId, vEvidenceIds)}});
        strContentType = "application/json; charset=utf-8";
    } else {
        strBody = std::string(kCsvHeader) + "\n";
        const auto fnRow = [](const Json &jsRow) {
            const std::vector<std::string> vKeys = {
                "row_type", "query_id", "as_of_registration_seq", "observed_at",
                "entity_json", "classification", "training_basis", "runtime_basis",
                "is_inherited", "path_json", "evidence_ids_json", "gap_codes_json",
                "truncated", "truncation_reasons_json"};
            std::string strLine;
            for (const std::string &strKey : vKeys) {
                if (!strLine.empty()) {
                    strLine.push_back(',');
                }
                const Json &jsValue = jsRow[strKey];
                std::string strCell;
                if (jsValue.is_string()) {
                    strCell = jsValue.get<std::string>();
                } else if (jsValue.is_null()) {
                    strCell = "";
                } else if (jsValue.is_boolean()) {
                    strCell = jsValue.get<bool>() ? "true" : "false";
                } else {
                    strCell = dumpJson(jsValue);
                }
                strLine += csvCell(strCell);
            }
            return strLine;
        };
        const Json jsReportRow = {
            {"row_type", "REPORT"},
            {"query_id", jsReport["query_id"]},
            {"as_of_registration_seq", jsReport["as_of_registration_seq"]},
            {"observed_at", jsReport["observed_at"]},
            {"entity_json", nullptr},
            {"classification", ""},
            {"training_basis", ""},
            {"runtime_basis", ""},
            {"is_inherited", false},
            {"path_json", "[]"},
            {"evidence_ids_json", "[]"},
            {"gap_codes_json", dumpJson(Json::array())},
            {"truncated", jsReport["truncated"]},
            {"truncation_reasons_json", dumpJson(jsReport["truncation_reasons"])},
        };
        strBody += fnRow(jsReportRow) + "\n";
        for (const Json &jsImpact : jsReport["impacts"]) {
            const Json jsRow = {
                {"row_type", "IMPACT"},
                {"query_id", jsReport["query_id"]},
                {"as_of_registration_seq", jsReport["as_of_registration_seq"]},
                {"observed_at", jsReport["observed_at"]},
                {"entity_json", dumpJson(jsImpact["entity"])},
                {"classification", jsImpact["classification"]},
                {"training_basis", jsImpact["training_basis"]},
                {"runtime_basis", jsImpact["runtime_basis"]},
                {"is_inherited", jsImpact["is_inherited"]},
                {"path_json", dumpJson(jsImpact["path"])},
                {"evidence_ids_json", dumpJson(jsImpact["evidence_ids"])},
                {"gap_codes_json", dumpJson(jsImpact["gap_codes"])},
                {"truncated", jsReport["truncated"]},
                {"truncation_reasons_json", dumpJson(jsReport["truncation_reasons"])},
            };
            strBody += fnRow(jsRow) + "\n";
        }
        strContentType = "text/csv; charset=utf-8";
    }
    EngineResult result{200, Json::object()};
    result.m_optBody = std::move(strBody);
    const std::string strFileName =
        "lineage-" + strQueryId + "-" +
        std::to_string(jsReport.value("as_of_registration_seq", uint64_t{0})) + "." + strFormat;
    result.m_vHeaders = {{"Content-Type", strContentType},
                         {"Content-Disposition", "attachment; filename=\"" + strFileName + "\""},
                         {"Cache-Control", "private, no-store"},
                         {"X-Content-Type-Options", "nosniff"}};
    return result;
}

EngineResult DistributedEngine::lineagePurgeQuery(const std::string &strProjectId,
                                                  const std::string &strQueryId,
                                                  const Json &jsRequest,
                                                  const std::string &strUserId,
                                                  const std::string &strSessionDigest,
                                                  const std::string &strIdempotencyKey) {
    const auto optAuth =
        lineageUserAuth(strProjectId, strUserId, strSessionDigest, kLineageManagePermission);
    if (!optAuth.has_value()) {
        return lineageAuthRequired();
    }
    if (!jsRequest.is_object() || !jsRequest.contains("expected_revision") ||
        !(jsRequest["expected_revision"].is_number_unsigned() ||
          (jsRequest["expected_revision"].is_number_integer() &&
           jsRequest["expected_revision"].get<int64_t>() >= 0)) ||
        !jsRequest.contains("reason") ||
        !jsRequest["reason"].is_string() || jsRequest["reason"].get<std::string>().empty() ||
        jsRequest["reason"].get<std::string>().size() > 512) {
        return lineageError(400, "invalid_request", "清理请求缺少 expected_revision 或 reason");
    }
    const uint64_t u64ExpectedRevision =
        jsRequest["expected_revision"].is_number_unsigned()
            ? jsRequest["expected_revision"].get<uint64_t>()
            : static_cast<uint64_t>(jsRequest["expected_revision"].get<int64_t>());
    const std::string strReason = jsRequest["reason"].get<std::string>();
    const std::string strPurgedAt = nowRfc3339();
    // 幂等键按项目+报告派生：调用方 key 可能是每次请求复用的裸串，不能让不同报告
    // 命中同一条 cv24 回执（那会把另一份报告静默当成已清理）。
    const std::string strScopedIdemKey =
        strIdempotencyKey.empty()
            ? std::string()
            : sha256Hex(strProjectId + "\x1f" + strQueryId + "\x1f" + strIdempotencyKey);
    // 只提交 cv24。混跑窗口里旧 voter 仍在时，提交侧版本门控必须拒绝本条并保持报告可见；
    // 不得回退到 cv11（那会在新 Leader 上绕过同一门控并改变配额语义）。旧二进制仅在其
    // 仍是 Leader 时继续走自己的 cv11，历史日志重放也仍走 cv11。
    return translateLineageCommit(
        commitLineage(cmd::encodeLineageQueryPurgeV2(strProjectId, strQueryId, u64ExpectedRevision,
                                                     strReason, strPurgedAt),
                      optAuth.value(), strScopedIdemKey, sha256Hex(canonicalJson(jsRequest))),
        "血缘报告清理");
}

EngineResult DistributedEngine::lineageGetEvidence(const std::string &strProjectId,
                                                   const std::string &strEvidenceId) {
    if (!ensureFreshRead()) {
        return lineageError(503, "database_unavailable", "元数据未跟上 Leader，请重试");
    }
    lineage::LineageStore store(*m_meta);
    std::vector<Json> vFacts;
    if (!store.listFacts(strProjectId, vFacts)) {
        return lineageError(503, "database_unavailable", "事实读取失败");
    }
    for (const Json &jsFactRecord : vFacts) {
        if (!jsFactRecord.is_object() || !jsFactRecord.contains("payload")) {
            continue;
        }
        const Json &jsFact = jsFactRecord["payload"];
        const std::string strRecordType = jsFactRecord.value("record_type", "");
        const std::string strNativeId = jsFactRecord.value("record_id", "");
        const std::string strSha = jsFactRecord.value("record_sha256", "");
        std::string strProducer = "platform/" + strRecordType;
        if (jsFactRecord.contains("producer") && jsFactRecord["producer"].is_object()) {
            strProducer = jsFactRecord["producer"].value("component", strProducer);
        }
        const std::string strCandidate =
            lineage::evidenceId(strProjectId, strProducer, strNativeId, strSha);
        if (strCandidate != strEvidenceId) {
            continue;
        }
        const std::string strReceivedAt = jsFactRecord.value("received_at", "");
        return {200, {{"evidence_id", strCandidate},
                      {"source_ref", jsFact.value("source_ref", Json())},
                      {"source", jsFactRecord.contains("source")
                                     ? jsFactRecord["source"]
                                     : jsFact.value("source", Json::object())},
                      {"producer", jsFactRecord.value("producer", Json::object())},
                      {"record_id", strNativeId},
                      {"record_type", strRecordType},
                      {"record_sha256", strSha},
                      {"first_received_at", strReceivedAt},
                      {"last_received_at", strReceivedAt},
                      {"integrity", "passed"},
                      {"consistency", "consistent"},
                      {"availability",
                       {{"evidence_id", strCandidate}, {"state", "available"},
                        {"reason", nullptr}}},
                      {"history", Json::array()},
                      {"native_ref", jsFact.value("native_ref", Json())}}};
    }
    return lineageError(404, "not_found", "证据不存在");
}

bool DistributedEngine::materializeImportTask(const std::string &strProjectId,
                                              const Json &jsRequest, Json &vRecords,
                                              Json &vItems, std::string &strErrorCode,
                                              std::string &strError) {
    const Json &jsSourceRef = jsRequest["source_ref"];
    const auto iterVersion = jsSourceRef.find("version");
    if (!jsSourceRef.contains("package_id") || iterVersion == jsSourceRef.end() ||
        !iterVersion->is_number_unsigned() || !jsSourceRef.contains("manifest_digest")) {
        strErrorCode = "invalid_request";
        strError = "source_ref 字段非法";
        return false;
    }
    const std::string strPackageId = jsSourceRef.value("package_id", "");
    const uint64_t u64Version = iterVersion->get<uint64_t>();
    const std::string strExpectedDigest = jsSourceRef.value("manifest_digest", "");
    const auto optVersion = m_meta->getPackageVersion(strPackageId, u64Version);
    if (!optVersion.has_value()) {
        strErrorCode = "not_found";
        strError = "源版本不存在";
        return false;
    }
    Json jsVersion;
    try {
        jsVersion = parseJsonStrict(*optVersion, "package version");
    } catch (const std::exception &) {
        strErrorCode = "database_unavailable";
        strError = "源版本记录损坏";
        return false;
    }
    if (jsVersion.value("state", "") == "DELETED") {
        strErrorCode = "version_deleted";
        strError = "源版本已删除";
        return false;
    }
    if (jsVersion.value("manifest_digest", "") != strExpectedDigest) {
        strErrorCode = "lineage_source_conflict";
        strError = "源版本摘要与请求不一致";
        return false;
    }
    const Json jsEntries = jsVersion.value("manifest", Json::object()).value("entries", Json::array());
    const auto fnFindEntry = [&](const std::string &strPath) -> std::optional<Json> {
        for (const Json &jsEntry : jsEntries) {
            if (jsEntry.value("path", "") == strPath) {
                return jsEntry;
            }
        }
        return std::nullopt;
    };
    const std::string strIndexPath = jsRequest.value("index_path", "");
    const std::string strManifestPath = jsRequest.value("transfer_manifest_path", "");
    const auto optIndexEntry = fnFindEntry(strIndexPath);
    const auto optManifestEntry = fnFindEntry(strManifestPath);
    if (!optIndexEntry.has_value() || !optManifestEntry.has_value()) {
        strErrorCode = "lineage_invalid_index";
        strError = "源版本缺少索引或交接清单条目";
        return false;
    }
    std::string strIndexBytes;
    std::string strManifestBytes;
    if (!readBlobFromMetadata(strProjectId, optIndexEntry->value("blob_id", ""), strIndexBytes,
                              8ULL << 20) ||
        !readBlobFromMetadata(strProjectId, optManifestEntry->value("blob_id", ""),
                              strManifestBytes, 8ULL << 20)) {
        strErrorCode = "lineage_source_conflict";
        strError = "索引或交接清单不可读取";
        return false;
    }
    if (sha256Hex(strIndexBytes) != jsRequest.value("index_sha256", "") ||
        sha256Hex(strManifestBytes) != jsRequest.value("transfer_manifest_sha256", "")) {
        strErrorCode = "lineage_source_conflict";
        strError = "索引或交接清单摘要不符";
        return false;
    }
    Json jsIndex;
    Json jsManifest;
    try {
        jsIndex = parseJsonStrict(strIndexBytes, "lineage index");
        jsManifest = parseJsonStrict(strManifestBytes, "transfer manifest");
    } catch (const std::exception &) {
        strErrorCode = "lineage_invalid_index";
        strError = "索引或交接清单不是合法 JSON";
        return false;
    }
    lineage::ImportPlan plan;
    if (!lineage::planLineageImport(jsIndex, jsManifest, plan)) {
        if (plan.m_strErrorCode == "lineage_capacity_exceeded") {
            strErrorCode = "lineage_capacity_exceeded";
            strError = plan.m_strErrorMessage;
            return false;
        }
        strErrorCode = plan.m_strErrorCode.empty() ? "lineage_invalid_index"
                                                   : plan.m_strErrorCode;
        strError = plan.m_strErrorMessage;
        return false;
    }
    const Json jsManifestItems = jsManifest.value("files", Json::array());
    const Json jsRecords = jsIndex.value("records", Json::array());
    const auto fnFindFile = [&](const std::string &strPath) -> std::optional<Json> {
        for (const Json &jsFile : jsManifestItems) {
            if (jsFile.value("path", "") == strPath) {
                return jsFile;
            }
        }
        return std::nullopt;
    };
    lineage::ParseContext ctx;
    ctx.m_strProjectId = strProjectId;
    for (size_t nIndex = 0; nIndex < plan.m_vItems.size(); ++nIndex) {
        const lineage::ImportPlanItem &item = plan.m_vItems[nIndex];
        Json jsItem = {{"ordinal", item.m_nOrdinal},
                       {"record_type", item.m_strRecordType},
                       {"record_id", item.m_strRecordId},
                       {"status", item.m_strStatus},
                       {"reason_code", item.m_strReasonCode.empty() ? Json() : Json(item.m_strReasonCode)},
                       {"record_index", -1}};
        if (item.m_strStatus == "accepted" && nIndex < jsRecords.size()) {
            const Json &jsIndexRecord = jsRecords[nIndex];
            const std::string strSourcePath =
                jsIndexRecord.value("source", Json::object()).value("path", "");
            const auto optFile = fnFindFile(strSourcePath);
            const auto optEntry = fnFindEntry(strSourcePath);
            if (!optFile.has_value() || !optEntry.has_value()) {
                jsItem["status"] = "invalid";
                jsItem["reason_code"] = "FILE_MISSING";
                vItems.push_back(std::move(jsItem));
                continue;
            }
            std::string strBytes;
            if (!readBlobFromMetadata(strProjectId, optEntry->value("blob_id", ""), strBytes,
                                      64ULL << 20)) {
                jsItem["status"] = "invalid";
                jsItem["reason_code"] = "FILE_MISSING";
                vItems.push_back(std::move(jsItem));
                continue;
            }
            const std::string strExpectedSourceSha =
                jsIndexRecord.value("source", Json::object()).value("sha256", "");
            if (sha256Hex(strBytes) != strExpectedSourceSha) {
                jsItem["status"] = "invalid";
                jsItem["reason_code"] = "HASH_MISMATCH";
                vItems.push_back(std::move(jsItem));
                continue;
            }
            Json jsPayload;
            std::string strLocatorError;
            if (!selectPayload(strBytes, jsIndexRecord["source"]["locator"], jsPayload,
                               strLocatorError)) {
                jsItem["status"] = "invalid";
                jsItem["reason_code"] = "INVALID_PAYLOAD";
                vItems.push_back(std::move(jsItem));
                continue;
            }
            lineage::ParsedRecord parsed;
            std::string strParserCode;
            std::string strParserMessage;
            if (!lineage::parseExternalRecord(item.m_strRecordType, jsPayload, jsIndexRecord, ctx,
                                              parsed, strParserCode, strParserMessage)) {
                jsItem["status"] =
                    strParserCode == "UNSUPPORTED_PARSER" ? "unsupported" : "invalid";
                jsItem["reason_code"] =
                    strParserCode == "UNSUPPORTED_PARSER" ? "UNSUPPORTED_PARSER" : "INVALID_PAYLOAD";
                vItems.push_back(std::move(jsItem));
                continue;
            }
            Json jsRecord = {{"record_type", parsed.m_strRecordType},
                             {"record_id", parsed.m_strRecordId},
                             {"producer_component", parsed.m_jsProducer.value("component", "")},
                             {"producer_version", parsed.m_jsProducer.value("version", "")},
                             {"occurred_at", parsed.m_jsOccurredAt},
                             {"event_seq", parsed.m_jsEventSeq},
                             {"correction", parsed.m_jsCorrection},
                             {"source", parsed.m_jsSource},
                             {"subject", parsed.m_jsSubject},
                             {"links", parsed.m_vLinks},
                             {"gaps", parsed.m_vGaps},
                             {"payload", parsed.m_jsPayload}};
            jsItem["record_index"] = static_cast<int64_t>(vRecords.size());
            vRecords.push_back(std::move(jsRecord));
        }
        vItems.push_back(std::move(jsItem));
    }
    return true;
}

EngineResult DistributedEngine::lineageCreateImport(const std::string &strProjectId,
                                                    const std::string &strUserId,
                                                    const std::string &strSessionDigest,
                                                    const Json &jsRequest,
                                                    const std::string &strIdempotencyKey) {
    (void)strIdempotencyKey;
    const auto optAuth =
        lineageUserAuth(strProjectId, strUserId, strSessionDigest, kLineageManagePermission);
    if (!optAuth.has_value()) {
        return lineageAuthRequired();
    }
    if (!ensureFreshRead()) {
        return lineageError(503, "database_unavailable", "元数据未跟上 Leader，请重试");
    }
    {
        // feature 关闭时拒绝新导入；历史报告仍可读（读取路径不看开关）。
        lineage::LineageStore gateStore(*m_meta);
        lineage::FeatureState gateFeature;
        if (!gateStore.readFeature(gateFeature)) {
            return lineageError(503, "database_unavailable", "血缘功能状态读取失败");
        }
        if (!gateFeature.m_bEnabled) {
            return lineageError(409, "lineage_disabled", "血缘功能未启用，拒绝新导入");
        }
    }
    {
        // 活动导入队列上限：只统计 QUEUED/RUNNING（终结任务不占配额）。
        const Json jsQuota = readQuota(*m_meta, strProjectId);
        if (jsQuota.value("active_imports", uint64_t{0}) >= kMaxActiveImportsPerProject) {
            return lineageError(429, "lineage_quota_exceeded", "活动导入任务达到上限",
                                {{"limit", kMaxActiveImportsPerProject}});
        }
    }
    if (!jsRequest.is_object() || !jsRequest.contains("source_ref") ||
        !jsRequest["source_ref"].is_object() || !jsRequest.contains("index_path") ||
        !jsRequest.contains("index_sha256") || !jsRequest.contains("transfer_manifest_path") ||
        !jsRequest.contains("transfer_manifest_sha256") || !jsRequest.contains("transfer_id")) {
        return lineageError(400, "invalid_request", "导入请求缺少字段");
    }
    const Json &jsSourceRef = jsRequest["source_ref"];
    // 纯异步：创建只写 QUEUED 任务并返回 202；解析、登记与终结由后台 worker 完成。
    const std::string strCreatedAt = nowRfc3339();
    const std::string strImportId =
        sha256Hex(canonicalJson({{"project_id", strProjectId},
                                 {"transfer_id", jsRequest.value("transfer_id", "")},
                                 {"index_sha256", jsRequest.value("index_sha256", "")},
                                 {"manifest_sha256", jsRequest.value("transfer_manifest_sha256", "")}}))
            .substr(0, 32);
    const Json jsQueuedTask = {
        {"import_id", strImportId},
        {"project_id", strProjectId},
        {"revision", 1},
        {"state", "QUEUED"},
        {"source_ref", jsSourceRef},
        {"transfer_id", jsRequest.value("transfer_id", "")},
        {"index_path", jsRequest.value("index_path", "")},
        {"index_sha256", jsRequest.value("index_sha256", "")},
        {"transfer_manifest_path", jsRequest.value("transfer_manifest_path", "")},
        {"transfer_manifest_sha256", jsRequest.value("transfer_manifest_sha256", "")},
        {"processed", 0},
        {"total", 0},
        {"initial_counts", emptyCounts()},
        {"current_counts", emptyCounts()},
        {"epoch", 1},
        {"attempt", 0},
        {"max_attempts", 3},
        {"lease_until", nullptr},
        {"cancel_requested", false},
        {"last_error_code", nullptr},
        {"created_at", strCreatedAt},
        {"started_at", nullptr},
        {"completed_at", nullptr}};
    const EngineResult enqueued = translateLineageCommit(
        commitLineage(cmd::encodeLineageImportState(strProjectId, strImportId, "enqueue",
                                                    jsQueuedTask, Json(), Json(), 1),
                      lineageInternalAuth(strProjectId)),
        "血缘导入入队");
    if (enqueued.m_nStatus == 200) {
        return {202, publicImportTask(jsQueuedTask)};
    }
    // 幂等重放：任务已存在时返回既有任务，不重复创建。
    if (const auto optTask = readMetaJson(*m_meta, importKey(strProjectId, strImportId));
        optTask.has_value()) {
        return {202, *optTask};
    }
    return enqueued;
}

EngineResult DistributedEngine::lineageListImports(const std::string &strProjectId,
                                                   const std::string &strState, int nLimit,
                                                   const std::string &strCursor) {
    const size_t nLimitValue =
        nLimit <= 0 ? 50 : std::min(static_cast<size_t>(nLimit), size_t{200});
    size_t nOffset = 0;
    if (!strCursor.empty()) {
        try {
            nOffset = static_cast<size_t>(std::stoull(strCursor));
        } catch (const std::exception &) {
            return lineageError(400, "invalid_request", "cursor 非法");
        }
    }
    std::vector<Json> vTasks;
    for (const std::string &strValue : m_meta->scanGeneric(
             metastate_detail::kCfMeta,
             "lineage/import/" + encodeSegment(strProjectId) + "/")) {
        try {
            vTasks.push_back(parseJsonStrict(strValue, "导入任务"));
        } catch (const std::exception &) {
            return lineageError(503, "database_unavailable", "导入任务记录损坏");
        }
    }
    std::sort(vTasks.begin(), vTasks.end(), [](const Json &jsLeft, const Json &jsRight) {
        const std::string strLeftTime = jsLeft.value("created_at", "");
        const std::string strRightTime = jsRight.value("created_at", "");
        if (strLeftTime != strRightTime) {
            return strLeftTime < strRightTime;
        }
        return jsLeft.value("import_id", "") < jsRight.value("import_id", "");
    });
    Json jsItems = Json::array();
    size_t nMatched = 0;
    for (const Json &jsTask : vTasks) {
        if (!strState.empty() && jsTask.value("state", "") != strState) {
            continue;
        }
        if (nMatched++ < nOffset) {
            continue;
        }
        if (jsItems.size() >= nLimitValue) {
            continue;
        }
        jsItems.push_back(jsTask);
    }
    const bool bMore = nMatched > nOffset + jsItems.size();
    uint64_t u64Seq = 0;
    lineage::LineageStore store(*m_meta);
    store.readRegistrationSeq(strProjectId, u64Seq);
    return {200, {{"items", jsItems},
                  {"next_cursor", bMore ? Json(std::to_string(nOffset + jsItems.size()))
                                        : Json(nullptr)},
                  {"watermark", u64Seq},
                  {"observed_at", nowRfc3339()},
                  {"truncated", false}}};
}

EngineResult DistributedEngine::lineageGetImport(const std::string &strProjectId,
                                                 const std::string &strImportId) {
    const auto optTask =
        readMetaJson(*m_meta, importKey(strProjectId, strImportId));
    if (!optTask.has_value()) {
        return lineageError(404, "not_found", "导入任务不存在");
    }
    return {200, *optTask};
}

EngineResult DistributedEngine::lineageListImportItems(const std::string &strProjectId,
                                                       const std::string &strImportId,
                                                       const std::string &strStatus, int nLimit,
                                                       const std::string &strCursor) {
    const auto optTask = readMetaJson(*m_meta, importKey(strProjectId, strImportId));
    if (!optTask.has_value()) {
        return lineageError(404, "not_found", "导入任务不存在");
    }
    const size_t nLimitValue =
        nLimit <= 0 ? 50 : std::min(static_cast<size_t>(nLimit), size_t{200});
    size_t nOffset = 0;
    if (!strCursor.empty()) {
        try {
            nOffset = static_cast<size_t>(std::stoull(strCursor));
        } catch (const std::exception &) {
            return lineageError(400, "invalid_request", "cursor 非法");
        }
    }
    Json jsItems = Json::array();
    size_t nMatched = 0;
    for (const std::string &strValue :
         m_meta->scanGeneric(metastate_detail::kCfMeta,
                             itemPrefix(strProjectId, strImportId))) {
        Json jsItem;
        try {
            jsItem = parseJsonStrict(strValue, "导入项");
        } catch (const std::exception &) {
            return lineageError(503, "database_unavailable", "导入项记录损坏");
        }
        if (!strStatus.empty() && jsItem.value("status", "") != strStatus) {
            continue;
        }
        if (nMatched++ < nOffset) {
            continue;
        }
        if (jsItems.size() >= nLimitValue) {
            continue;
        }
        jsItems.push_back(jsItem);
    }
    const bool bMore = nMatched > nOffset + jsItems.size();
    uint64_t u64Seq = 0;
    lineage::LineageStore store(*m_meta);
    store.readRegistrationSeq(strProjectId, u64Seq);
    return {200, {{"items", jsItems},
                  {"next_cursor", bMore ? Json(std::to_string(nOffset + jsItems.size()))
                                        : Json(nullptr)},
                  {"watermark", u64Seq},
                  {"observed_at", nowRfc3339()},
                  {"truncated", false}}};
}

EngineResult DistributedEngine::lineageImportAction(const std::string &strProjectId,
                                                    const std::string &strImportId,
                                                    const std::string &strAction,
                                                    const Json &jsRequest,
                                                    const std::string &strUserId,
                                                    const std::string &strSessionDigest,
                                                    const std::string &strIdempotencyKey) {
    (void)jsRequest;
    const auto optAuth =
        lineageUserAuth(strProjectId, strUserId, strSessionDigest, kLineageManagePermission);
    if (!optAuth.has_value()) {
        return lineageAuthRequired();
    }
    if (strAction != "cancel" && strAction != "retry") {
        return lineageError(400, "invalid_request", "未知任务动作");
    }
    if (!ensureFreshRead()) {
        return lineageError(503, "database_unavailable", "元数据未跟上 Leader，请重试");
    }
    const auto optTask = readMetaJson(*m_meta, importKey(strProjectId, strImportId));
    if (!optTask.has_value()) {
        return lineageError(404, "not_found", "导入任务不存在");
    }
    const uint64_t u64Epoch = optTask->value("epoch", uint64_t{0});
    return translateLineageCommit(
        commitLineage(cmd::encodeLineageImportTransition(strProjectId, strImportId, strAction,
                                                         u64Epoch, strUserId, nowRfc3339()),
                      optAuth.value(), strIdempotencyKey,
                      sha256Hex(canonicalJson(jsRequest))),
        "血缘导入任务动作");
}

EngineResult DistributedEngine::lineageListConflicts(const std::string &strProjectId,
                                                     const std::string &strState, int nLimit,
                                                     const std::string &strCursor) {
    lineage::LineageStore store(*m_meta);
    std::vector<Json> vConflicts;
    if (!store.listConflicts(strProjectId, vConflicts)) {
        return lineageError(503, "database_unavailable", "矛盾组读取失败");
    }
    std::sort(vConflicts.begin(), vConflicts.end(), [](const Json &jsLeft, const Json &jsRight) {
        const std::string strLeftTime = jsLeft.value("created_at", "");
        const std::string strRightTime = jsRight.value("created_at", "");
        if (strLeftTime != strRightTime) {
            return strLeftTime < strRightTime;
        }
        return jsLeft.value("conflict_id", "") < jsRight.value("conflict_id", "");
    });
    const size_t nLimitValue =
        nLimit <= 0 ? 50 : std::min(static_cast<size_t>(nLimit), size_t{200});
    size_t nOffset = 0;
    if (!strCursor.empty()) {
        try {
            nOffset = static_cast<size_t>(std::stoull(strCursor));
        } catch (const std::exception &) {
            return lineageError(400, "invalid_request", "cursor 非法");
        }
    }
    Json jsItems = Json::array();
    size_t nMatched = 0;
    for (const Json &jsConflict : vConflicts) {
        if (!strState.empty() && jsConflict.value("state", "") != strState) {
            continue;
        }
        if (nMatched++ < nOffset) {
            continue;
        }
        if (jsItems.size() >= nLimitValue) {
            continue;
        }
        jsItems.push_back(jsConflict);
    }
    const bool bMore = nMatched > nOffset + jsItems.size();
    uint64_t u64Seq = 0;
    store.readRegistrationSeq(strProjectId, u64Seq);
    return {200, {{"items", jsItems},
                  {"next_cursor", bMore ? Json(std::to_string(nOffset + jsItems.size()))
                                        : Json(nullptr)},
                  {"watermark", u64Seq},
                  {"observed_at", nowRfc3339()},
                  {"truncated", false}}};
}

EngineResult DistributedEngine::lineageGetConflict(const std::string &strProjectId,
                                                   const std::string &strConflictId) {
    lineage::LineageStore store(*m_meta);
    const auto optConflict = store.readConflict(strProjectId, strConflictId);
    if (!optConflict.has_value()) {
        return lineageError(404, "not_found", "矛盾组不存在");
    }
    return {200, *optConflict};
}

EngineResult DistributedEngine::lineageResolveConflict(const std::string &strProjectId,
                                                       const std::string &strConflictId,
                                                       const Json &jsRequest,
                                                       const std::string &strUserId,
                                                       const std::string &strSessionDigest,
                                                       const std::string &strIdempotencyKey) {
    const auto optAuth =
        lineageUserAuth(strProjectId, strUserId, strSessionDigest, kLineageManagePermission);
    if (!optAuth.has_value()) {
        return lineageAuthRequired();
    }
    if (!jsRequest.is_object() || !jsRequest.contains("expected_revision") ||
        !(jsRequest["expected_revision"].is_number_unsigned() ||
          (jsRequest["expected_revision"].is_number_integer() &&
           jsRequest["expected_revision"].get<int64_t>() >= 0)) ||
        !jsRequest.contains("decision") || !jsRequest["decision"].is_string() ||
        !jsRequest.contains("reason") || !jsRequest["reason"].is_string()) {
        return lineageError(400, "invalid_request", "矛盾处理请求字段非法");
    }
    const uint64_t u64Expected = jsRequest["expected_revision"].is_number_unsigned()
                                     ? jsRequest["expected_revision"].get<uint64_t>()
                                     : static_cast<uint64_t>(
                                           jsRequest["expected_revision"].get<int64_t>());
    return translateLineageCommit(
        commitLineage(cmd::encodeLineageConflictResolve(
            strProjectId, strConflictId, u64Expected, jsRequest["decision"].get<std::string>(),
            jsRequest.value("selected_record_sha256", Json()),
            jsRequest["reason"].get<std::string>(), strUserId, nowRfc3339()),
            optAuth.value(), strIdempotencyKey, sha256Hex(canonicalJson(jsRequest))),
        "血缘矛盾处理");
}

EngineResult DistributedEngine::lineageCreateBackfill(const std::string &strProjectId,
                                                      const Json &jsRequest,
                                                      const std::string &strUserId,
                                                      const std::string &strSessionDigest,
                                                      const std::string &strIdempotencyKey) {
    const auto optAuth =
        lineageUserAuth(strProjectId, strUserId, strSessionDigest, kLineageManagePermission);
    if (!optAuth.has_value()) {
        return lineageAuthRequired();
    }
    if (jsRequest.value("scope", "") != "AVAILABLE_HISTORY") {
        return lineageError(400, "invalid_request", "scope 只支持 AVAILABLE_HISTORY");
    }
    lineage::LineageStore store(*m_meta);
    lineage::FeatureState feature;
    if (!store.readFeature(feature)) {
        return lineageError(503, "database_unavailable", "血缘功能状态读取失败");
    }
    if (!feature.m_bEnabled) {
        return lineageError(409, "lineage_disabled", "血缘功能未启用");
    }
    (void)drainLineageOutbox(strProjectId);
    const std::string strCreatedAt = nowRfc3339();
    std::vector<Json> vFacts;
    size_t nGaps = 0;
    bool bPartial = false;
    for (const std::string &strMetaRaw : m_meta->listPackageMetaOnly()) {
        Json jsMeta;
        try {
            jsMeta = parseJsonStrict(strMetaRaw, "package meta");
        } catch (const std::exception &) {
            bPartial = true;
            continue;
        }
        if (jsMeta.value("project_id", "") != strProjectId) {
            continue;
        }
        const std::string strPackageId = jsMeta.value("package_id", "");
        if (strPackageId.empty()) {
            continue;
        }
        for (const std::string &strVersionRaw : m_meta->listPackageVersions(strPackageId)) {
            Json jsVersion;
            try {
                jsVersion = parseJsonStrict(strVersionRaw, "package version");
            } catch (const std::exception &) {
                bPartial = true;
                continue;
            }
            if (jsVersion.value("state", "") != "PUBLISHED") {
                continue;
            }
            const Json jsVersionManifest = jsVersion.value("manifest", Json::object());
            const Json jsIdentity = {
                {"package_id", jsMeta.value("package_id", "")},
                {"version", jsVersion.value("version", uint64_t{0})},
                {"manifest_digest", jsVersion.value("manifest_digest", "")}};
            lineage::AdapterContext ctx;
            lineage::OnlineFeedbackSource onlineSource;
            std::string strOnlineError;
            const lineage::OnlineFeedbackStatus eOnline = resolveOnlineFeedbackManifestFromState(
                *m_meta, strProjectId, jsVersionManifest, ctx, onlineSource, strOnlineError);
            if (eOnline == lineage::OnlineFeedbackStatus::kInvalid) {
                logWarn("engine.lineage_online_feedback_invalid",
                        {{"package_id", strPackageId},
                         {"version", jsVersion.value("version", uint64_t{0})},
                         {"error", strOnlineError}});
            }
            Json jsFact;
            std::string strAdapterError;
            if (!lineage::projectPlatformPackage(jsIdentity, jsVersionManifest, ctx, jsFact,
                                                 strAdapterError)) {
                bPartial = true;
                ++nGaps;
                continue;
            }
            std::string strFactError;
            if (!lineage::validateNativeFact(jsFact, strFactError)) {
                bPartial = true;
                ++nGaps;
                continue;
            }
            nGaps += jsFact.value("gaps", Json::array()).size();
            vFacts.push_back(std::move(jsFact));
        }
    }
    for (size_t nStart = 0; nStart < vFacts.size(); nStart += 100) {
        const size_t nEnd = std::min(nStart + size_t{100}, vFacts.size());
        std::vector<Json> vBatch(vFacts.begin() + static_cast<std::ptrdiff_t>(nStart),
                                 vFacts.begin() + static_cast<std::ptrdiff_t>(nEnd));
        EngineResult ingested = lineageIngest(strProjectId, vBatch);
        if (ingested.m_nStatus != 200) {
            bPartial = true;
            break;
        }
    }
    uint64_t u64Seq = 0;
    store.readRegistrationSeq(strProjectId, u64Seq);
    const std::string strTaskId =
        sha256Hex(canonicalJson({{"project_id", strProjectId},
                                 {"kind", "backfill"}}))
            .substr(0, 32);
    const std::string strCompletedAt = nowRfc3339();
    const Json jsTask = {{"maintenance_id", strTaskId},
                         {"project_id", strProjectId},
                         {"kind", "BACKFILL"},
                         {"state", bPartial ? "PARTIAL" : "COMPLETE"},
                         {"revision", 1},
                         {"scan_watermark", 0},
                         {"covered_watermark", u64Seq},
                         {"processed", vFacts.size()},
                         {"gap_count", nGaps},
                         {"created_at", strCreatedAt},
                         {"completed_at", strCompletedAt},
                         {"error_code", bPartial ? Json("PARTIAL_HISTORY") : Json()}};
    EngineResult saved = translateLineageCommit(
        commitLineage(cmd::encodeLineageBackfillTask(strProjectId, jsTask),
                      optAuth.value(), strIdempotencyKey,
                      sha256Hex(canonicalJson(jsRequest))),
        "补登记任务");
    if (saved.m_nStatus != 200) {
        return saved;
    }
    saved.m_nStatus = 202;
    return saved;
}

EngineResult DistributedEngine::lineageGetBackfill(const std::string &strProjectId,
                                                   const std::string &strTaskId) {
    const auto optTask = readMetaJson(
        *m_meta, "lineage/maintenance/" + encodeSegment(strProjectId) + "/" + strTaskId);
    if (!optTask.has_value()) {
        return lineageError(404, "not_found", "补登记任务不存在");
    }
    return {200, *optTask};
}

EngineResult DistributedEngine::lineageSetFeature(const std::string &strUserId,
                                                  const std::string &strSessionDigest,
                                                  const Json &jsRequest,
                                                  const std::string &strIdempotencyKey) {
    const auto optAuth = lineageUserAuth(std::string(), strUserId, strSessionDigest, "admin");
    if (!optAuth.has_value()) {
        return lineageAuthRequired();
    }
    if (!jsRequest.is_object() || !jsRequest.contains("enabled") ||
        !jsRequest["enabled"].is_boolean() || !jsRequest.contains("expected_revision") ||
        !(jsRequest["expected_revision"].is_number_unsigned() ||
          (jsRequest["expected_revision"].is_number_integer() &&
           jsRequest["expected_revision"].get<int64_t>() >= 0))) {
        return lineageError(400, "invalid_request", "feature_write 字段非法");
    }
    const bool bEnabled = jsRequest["enabled"].get<bool>();
    const uint64_t u64Expected = jsRequest["expected_revision"].is_number_unsigned()
                                     ? jsRequest["expected_revision"].get<uint64_t>()
                                     : static_cast<uint64_t>(
                                           jsRequest["expected_revision"].get<int64_t>());
    const int64_t i64NowMs = epochMsNow();
    const std::string strUpdatedAt = formatRfc3339(
        std::chrono::system_clock::time_point(std::chrono::milliseconds(i64NowMs)));
    const std::string strFingerprint = sha256Hex(canonicalJson(jsRequest));
    return translateLineageCommit(
        commitLineage(
            cmd::encodeLineageAdmin(bEnabled, u64Expected, strUpdatedAt, i64NowMs, "admin",
                                    strIdempotencyKey, strFingerprint),
            optAuth.value()),
        "血缘功能开关");
}

EngineResult DistributedEngine::lineageCreateRebuild(const std::string &strProjectId,
                                                     const Json &jsRequest,
                                                     const std::string &strUserId,
                                                     const std::string &strSessionDigest,
                                                     const std::string &strIdempotencyKey) {
    (void)jsRequest;
    (void)strIdempotencyKey;
    const auto optAuth = lineageUserAuth(strProjectId, strUserId, strSessionDigest, "admin");
    if (!optAuth.has_value()) {
        return lineageAuthRequired();
    }
    if (strProjectId.empty()) {
        return lineageError(400, "invalid_request", "缺少项目");
    }
    const std::string strCreatedAt = nowRfc3339();
    const std::string strRebuildId =
        sha256Hex(canonicalJson({{"project_id", strProjectId}, {"kind", "rebuild"}}))
            .substr(0, 32);
    // 分阶段在线重建：prepare（置 building）→ 分页 process（写 building 代）→ finish（合并切换）。
    // 阶段之间允许并发写入，ingest 会双写 building 代，追平即一致。
    EngineResult prepared = translateLineageCommit(
        commitLineage(cmd::encodeLineageRebuildPhase(strProjectId, strRebuildId, "prepare", 0, 0,
                                                     strCreatedAt),
                      optAuth.value()),
        "血缘重建准备");
    if (prepared.m_nStatus != 200) {
        return prepared;
    }
    uint64_t u64Cursor = 0;
    for (int nStep = 0; nStep < 1000; ++nStep) {
        EngineResult step = translateLineageCommit(
            commitLineage(cmd::encodeLineageRebuildPhase(strProjectId, strRebuildId, "process",
                                                         u64Cursor, 500, nowRfc3339()),
                          optAuth.value()),
            "血缘重建批次");
        if (step.m_nStatus != 200) {
            return step;
        }
        u64Cursor = step.m_jsBody.value("builder_cursor", uint64_t{0});
        if (step.m_jsBody.value("builder_done", false)) {
            break;
        }
    }
    EngineResult finished = translateLineageCommit(
        commitLineage(cmd::encodeLineageRebuildPhase(strProjectId, strRebuildId, "finish", 0, 0,
                                                     nowRfc3339()),
                      optAuth.value()),
        "血缘重建切换");
    if (finished.m_nStatus == 200) {
        finished.m_nStatus = 202;
    }
    return finished;
}

EngineResult DistributedEngine::lineageGetRebuild(const std::string &strProjectId,
                                                  const std::string &strTaskId) {
    const auto optTask = readMetaJson(
        *m_meta, "lineage/maintenance/" + encodeSegment(strProjectId) + "/" + strTaskId);
    if (!optTask.has_value()) {
        return lineageError(404, "not_found", "重建任务不存在");
    }
    return {200, *optTask};
}

}  // namespace sp::engine
