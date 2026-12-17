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
#include <cstdio>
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
#include "engine/engine_lineage_projection.h"
#include "engine/lineage_report_adoption.h"
#include "engine/lineage_report_retire.h"
#include "engine/keycodec.h"
#include "engine/lineage.h"
#include "engine/lineage_adapters.h"
#include "engine/lineage_auth.h"
#include "engine/lineage_external.h"
#include "engine/lineage_import.h"
#include "engine/lineage_projection.h"
#include "engine/lineage_query.h"
#include "engine/lineage_report_blob.h"
#include "engine/lineage_report_blob_replica.h"
#include "engine/rpc.h"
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
        } else if (strCode == "lineage_purge_upgrade_required" ||
                   strCode == "lineage_projection_upgrade_required" ||
                   strCode == "lineage_projection_conflict" ||
                   strCode == "lineage_projection_legacy_job") {
            nStatus = 409;
        } else if (strCode == "lineage_projection_invalid") {
            nStatus = 422;
        } else if (strCode == "lineage_report_blob_gate_disabled" ||
                   strCode == "lineage_report_blob_retire_gate_disabled" ||
                   strCode == "lineage_report_blob_retire_gate_conflict" ||
                   strCode == "lineage_stage_conflict" ||
                   strCode == "lineage_stage_missing" ||
                   strCode == "report_retire_refused" ||
                   strCode == "report_retire_completion_refused" ||
                   strCode == "report_retire_pending" ||
                   strCode == "fresh_proof_missing" ||
                   strCode == "chunk_gc_v2_disabled") {
            nStatus = 409;
        } else if (strCode == "adoption_scan_failed" ||
                   strCode == "retire_scan_failed") {
            nStatus = 503;
        } else if (strCode == "reservation_stale" ||
                   strCode == "lineage_atomic_outbox_activation_not_forwardable" ||
                   strCode == "lineage_report_blob_gate_activation_not_forwardable" ||
                   strCode == "lineage_report_blob_retire_gate_activation_not_forwardable") {
            // 激活命令在追加前失去本地权威/被要求转发时是"当前不可提交、稍后重试"，
            // 不是 500；保留原错误码形状。
            nStatus = 503;
        } else if (strCode == "insufficient_storage") {
            nStatus = 507;
        } else if (strCode == "lineage_query_purged") {
            nStatus = 410;
        } else if (strCode == "lineage_report_blob_corrupt") {
            nStatus = 503;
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

/** @brief CV46 旧重建围栏判定：selector 缺失放行，存在即拒绝，损坏/读失败可重试。 */
enum class LineageProjectionFenceState { kAllowed, kBlocked, kRetryable };

LineageProjectionFenceState lineageProjectionFenceState(
    MetaState &meta, const std::string &strProjectId, std::string &strError) {
    MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
    if (!snapshot.valid()) {
        strError = "投影选择器快照不可用";
        return LineageProjectionFenceState::kRetryable;
    }
    const lineage_projection::LineageProjectionSelectorRead selector =
        lineage_projection::readLineageProjectionSelector(snapshot, strProjectId);
    if (selector.m_eStatus == lineage_projection::LineageProjectionStatus::kAbsent) {
        return LineageProjectionFenceState::kAllowed;
    }
    if (selector.m_eStatus != lineage_projection::LineageProjectionStatus::kOk) {
        strError = selector.m_strMessage.empty() ? "投影选择器损坏或不可读"
                                                 : selector.m_strMessage;
        return LineageProjectionFenceState::kRetryable;
    }
    strError = "项目已激活 CV46 投影选择器，旧 CV11/24 重建必须拒绝";
    return LineageProjectionFenceState::kBlocked;
}

/** @brief 内部 CV46 投影任务读取结果：缺键与读/解析失败必须区分。 */
enum class ProjectionTaskReadStatus { kOk, kAbsent, kError };

std::string lineageProjectionTaskKey(const std::string &strProjectId,
                                     const std::string &strTaskId) {
    if (strProjectId.empty() || strTaskId.size() != 32) {
        return std::string();
    }
    return "lineage/projection_task/" + encodeSegment(strProjectId) + "/" + strTaskId;
}

ProjectionTaskReadStatus readLineageProjectionTask(
    const MetaStateReadSnapshot &snapshot, const std::string &strProjectId,
    const std::string &strTaskId, Json &jsTask, std::string &strError) {
    jsTask = Json::object();
    const std::string strKey = lineageProjectionTaskKey(strProjectId, strTaskId);
    if (strKey.empty() || !snapshot.valid()) {
        strError = "投影任务读取输入非法";
        return ProjectionTaskReadStatus::kError;
    }
    std::string strValue;
    const MetaStateReadSnapshot::LookupStatus lookup =
        snapshot.get(MetaState::cfMeta(), strKey, strValue);
    if (lookup == MetaStateReadSnapshot::LookupStatus::kAbsent) {
        return ProjectionTaskReadStatus::kAbsent;
    }
    if (lookup == MetaStateReadSnapshot::LookupStatus::kError) {
        strError = "投影任务读取失败";
        return ProjectionTaskReadStatus::kError;
    }
    try {
        jsTask = parseJsonStrict(strValue, "lineage projection task");
    } catch (const std::exception &) {
        strError = "投影任务记录损坏";
        return ProjectionTaskReadStatus::kError;
    }
    if (!jsTask.is_object()) {
        strError = "投影任务记录形状非法";
        return ProjectionTaskReadStatus::kError;
    }
    return ProjectionTaskReadStatus::kOk;
}

/** @brief 公开 maintenance_task 读取结果；严格区分缺键、读失败、损坏与跨 kind。 */
enum class PublicRebuildTaskReadStatus { kOk, kAbsent, kError, kMalformed, kWrongKind };

struct PublicRebuildTaskRead {
    PublicRebuildTaskReadStatus m_eStatus = PublicRebuildTaskReadStatus::kError;
    Json m_jsTask = Json::object();
    std::string m_strError;
};

/**
 * @brief 读取并严格解码公开 REBUILD maintenance_task，只返回 schema 的 12 个字段。
 *
 * - 缺键/跨 kind（如 BACKFILL）不暴露存在性，由调用方映射 404；
 * - 读失败、非 JSON、非对象、字段类型/身份不符 → 503（损坏是副本本地状态）；
 * - 旧 REBUILD 行的 12 个公开字段逐值保留，内部/未来字段一律丢弃，避免泄露。
 */
PublicRebuildTaskRead readPublicRebuildTask(MetaState &meta,
                                            const std::string &strProjectId,
                                            const std::string &strTaskId) {
    PublicRebuildTaskRead result;
    if (strProjectId.empty() || strTaskId.size() != 32) {
        result.m_eStatus = PublicRebuildTaskReadStatus::kError;
        result.m_strError = "维护任务读取输入非法";
        return result;
    }
    MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
    if (!snapshot.valid()) {
        result.m_eStatus = PublicRebuildTaskReadStatus::kError;
        result.m_strError = "维护任务快照不可用";
        return result;
    }
    std::string strValue;
    const MetaStateReadSnapshot::LookupStatus lookup = snapshot.get(
        metastate_detail::kCfMeta,
        "lineage/maintenance/" + encodeSegment(strProjectId) + "/" + strTaskId, strValue);
    if (lookup == MetaStateReadSnapshot::LookupStatus::kAbsent) {
        result.m_eStatus = PublicRebuildTaskReadStatus::kAbsent;
        return result;
    }
    if (lookup == MetaStateReadSnapshot::LookupStatus::kError) {
        result.m_eStatus = PublicRebuildTaskReadStatus::kError;
        result.m_strError = "维护任务读取失败";
        return result;
    }
    Json jsTask;
    try {
        jsTask = parseJsonStrict(strValue, "lineage maintenance task");
    } catch (const std::exception &) {
        result.m_eStatus = PublicRebuildTaskReadStatus::kMalformed;
        result.m_strError = "维护任务记录损坏";
        return result;
    }
    if (!jsTask.is_object()) {
        result.m_eStatus = PublicRebuildTaskReadStatus::kMalformed;
        result.m_strError = "维护任务记录形状非法";
        return result;
    }
    const auto iterKind = jsTask.find("kind");
    if (iterKind == jsTask.end() || !iterKind->is_string()) {
        result.m_eStatus = PublicRebuildTaskReadStatus::kMalformed;
        result.m_strError = "维护任务 kind 非法";
        return result;
    }
    if (iterKind->get<std::string>() != "REBUILD") {
        // 跨 kind（BACKFILL 等）按不存在处理，不泄露其它任务族的存在性。
        result.m_eStatus = PublicRebuildTaskReadStatus::kWrongKind;
        return result;
    }
    const auto fnStringField = [&](const char *szKey, bool bNonEmpty) -> bool {
        const auto iter = jsTask.find(szKey);
        if (iter == jsTask.end() || !iter->is_string()) {
            return false;
        }
        return !bNonEmpty || !iter->get<std::string>().empty();
    };
    const auto fnUIntField = [&](const char *szKey) -> bool {
        const auto iter = jsTask.find(szKey);
        uint64_t u64Value = 0;
        return iter != jsTask.end() && readNonNegativeUint(*iter, u64Value);
    };
    const auto fnNullableString = [&](const char *szKey, bool bNonEmpty) -> bool {
        const auto iter = jsTask.find(szKey);
        if (iter == jsTask.end()) {
            return false;
        }
        if (iter->is_null()) {
            return true;
        }
        return iter->is_string() &&
               (!bNonEmpty || !iter->get<std::string>().empty());
    };
    if (!fnStringField("maintenance_id", true) || !fnStringField("project_id", true) ||
        !fnStringField("state", true) || !fnUIntField("revision") ||
        !fnUIntField("scan_watermark") || !fnUIntField("covered_watermark") ||
        !fnUIntField("processed") || !fnUIntField("gap_count") ||
        !fnStringField("created_at", true) || !fnNullableString("completed_at", true) ||
        !fnNullableString("error_code", true)) {
        result.m_eStatus = PublicRebuildTaskReadStatus::kMalformed;
        result.m_strError = "维护任务字段缺失或类型非法";
        return result;
    }
    if (jsTask["maintenance_id"].get<std::string>() != strTaskId ||
        jsTask["project_id"].get<std::string>() != strProjectId) {
        result.m_eStatus = PublicRebuildTaskReadStatus::kMalformed;
        result.m_strError = "维护任务身份与查询键不一致";
        return result;
    }
    result.m_jsTask = Json{{"maintenance_id", jsTask["maintenance_id"]},
                           {"project_id", jsTask["project_id"]},
                           {"kind", "REBUILD"},
                           {"state", jsTask["state"]},
                           {"revision", jsTask["revision"]},
                           {"scan_watermark", jsTask["scan_watermark"]},
                           {"covered_watermark", jsTask["covered_watermark"]},
                           {"processed", jsTask["processed"]},
                           {"gap_count", jsTask["gap_count"]},
                           {"created_at", jsTask["created_at"]},
                           {"completed_at", jsTask["completed_at"]},
                           {"error_code", jsTask["error_code"]}};
    result.m_eStatus = PublicRebuildTaskReadStatus::kOk;
    return result;
}

/**
 * @brief 在同一读快照上扫描某投影代的实体与边行（值逐字节即 canonical 副本）。
 *
 * 只读 `lineage/projection/<p>/generation/<gen>/`；canonical 与历史键不动。扫描失败、
 * 行损坏或超出预算均返回 false，由查询映射为可重试的 database_unavailable。
 */
bool scanLineageProjectionRows(const MetaStateReadSnapshot &snapshot,
                               const std::string &strProjectId,
                               std::uint64_t u64ProjectionGeneration,
                               std::vector<Json> &vEntities, std::vector<Json> &vEdges,
                               std::string &strError) {
    if (!snapshot.valid() || strProjectId.empty() || u64ProjectionGeneration == 0) {
        strError = "投影行扫描输入非法";
        return false;
    }
    const std::string strBase =
        std::string(lineage_projection::kLineageProjectionNamespace) +
        encodeSegment(strProjectId) + "/generation/" +
        encodeUint64(u64ProjectionGeneration) + "/";
    const std::pair<const char *, std::vector<Json> *> aFamilies[] = {
        {"entity/", &vEntities}, {"edge/", &vEdges}};
    size_t nTotal = 0;
    for (const auto &pairFamily : aFamilies) {
        const std::string strPrefix = strBase + pairFamily.first;
        std::string strAfter;
        for (;;) {
            const MetaStateReadSnapshot::Page page =
                snapshot.scan(MetaState::cfMeta(), strPrefix, strAfter, 512);
            if (!page.m_bOk) {
                strError = "投影行扫描失败";
                return false;
            }
            for (const MetaStateReadSnapshot::Entry &entry : page.m_vEntries) {
                Json jsRow;
                try {
                    jsRow = parseJsonStrict(entry.m_strValue, "lineage projection row");
                } catch (const std::exception &) {
                    strError = "投影行不是合法 JSON";
                    return false;
                }
                if (!jsRow.is_object()) {
                    strError = "投影行形状非法";
                    return false;
                }
                pairFamily.second->push_back(std::move(jsRow));
                if (++nTotal > kMaxScanEdges * 2) {
                    strError = "投影行数超过查询预算";
                    return false;
                }
            }
            if (!page.m_bTruncated) {
                break;
            }
            if (page.m_vEntries.empty()) {
                strError = "投影行扫描未前进";
                return false;
            }
            strAfter = page.m_vEntries.back().m_strKey;
        }
    }
    return true;
}

}  // namespace

LineageReviewScan selectLineageReviewProjects(
    const std::vector<std::pair<std::string, std::string>> &vEntries, size_t nMaxProjects,
    bool bPageTruncated) {
    LineageReviewScan scan;
    if (nMaxProjects == 0) {
        scan.m_strNextAfterKey.clear();
        return scan;
    }
    static constexpr char kReviewPrefix[] = "lineage/review/";
    std::set<std::string> setSeen;
    std::string strLastScanned;
    bool bStoppedAtLimit = false;
    for (const auto &pairEntry : vEntries) {
        strLastScanned = pairEntry.first;
        if (pairEntry.first.rfind(kReviewPrefix, 0) != 0) {
            continue;
        }
        const std::string strRest = pairEntry.first.substr(sizeof(kReviewPrefix) - 1);
        const std::size_t nSlash = strRest.find('/');
        if (nSlash == std::string::npos) {
            continue;
        }
        Json jsQueue;
        try {
            jsQueue = parseJsonStrict(pairEntry.second, "lineage review queue");
        } catch (const std::exception &) {
            continue;
        }
        if (!jsQueue.is_object()) {
            continue;
        }
        const auto iterState = jsQueue.find("state");
        if (iterState != jsQueue.end() && iterState->is_string() &&
            iterState->get<std::string>() == "CONSUMED") {
            continue;
        }
        const auto iterItems = jsQueue.find("items");
        if (iterItems == jsQueue.end() || !iterItems->is_array() ||
            iterItems->empty()) {
            continue;
        }
        const auto optProject = decodeSegment(strRest.substr(0, nSlash));
        if (!optProject.has_value()) {
            continue;
        }
        if (!setSeen.insert(*optProject).second) {
            continue;
        }
        scan.m_vProjects.push_back(*optProject);
        if (scan.m_vProjects.size() >= nMaxProjects) {
            bStoppedAtLimit = true;
            break;
        }
    }
    if (bStoppedAtLimit && !strLastScanned.empty()) {
        scan.m_strNextAfterKey = strLastScanned;
    } else if (bPageTruncated && !vEntries.empty()) {
        scan.m_strNextAfterKey = vEntries.back().first;
    } else {
        scan.m_strNextAfterKey.clear();
    }
    return scan;
}

LineageOutboxScan selectLineageOutboxProjects(
    const std::vector<std::pair<std::string, std::string>> &vEntries, size_t nMaxProjects,
    bool bPageTruncated) {
    LineageOutboxScan scan;
    if (nMaxProjects == 0) {
        scan.m_strNextAfterKey.clear();
        return scan;
    }
    static constexpr char kOutboxPrefix[] = "lineage/outbox/";
    std::set<std::string> setSeen;
    std::string strLastScanned;
    bool bStoppedAtLimit = false;
    for (const auto &pairEntry : vEntries) {
        strLastScanned = pairEntry.first;
        if (pairEntry.first.rfind(kOutboxPrefix, 0) != 0) {
            continue;
        }
        const std::string strRest = pairEntry.first.substr(sizeof(kOutboxPrefix) - 1);
        const std::size_t nSlash = strRest.find('/');
        if (nSlash == std::string::npos) {
            continue;
        }
        Json jsEntry;
        try {
            jsEntry = parseJsonStrict(pairEntry.second, "lineage outbox");
        } catch (const std::exception &) {
            continue;
        }
        if (!jsEntry.is_object()) {
            continue;
        }
        const auto iterAcked = jsEntry.find("acked");
        if (iterAcked != jsEntry.end() && iterAcked->is_boolean() &&
            iterAcked->get<bool>()) {
            continue;
        }
        const auto iterFact = jsEntry.find("fact");
        if (iterFact == jsEntry.end() || !iterFact->is_object()) {
            continue;
        }
        const auto optProject = decodeSegment(strRest.substr(0, nSlash));
        if (!optProject.has_value()) {
            continue;
        }
        if (!setSeen.insert(*optProject).second) {
            continue;
        }
        scan.m_vProjects.push_back(*optProject);
        if (scan.m_vProjects.size() >= nMaxProjects) {
            bStoppedAtLimit = true;
            break;
        }
    }
    if (bStoppedAtLimit && !strLastScanned.empty()) {
        scan.m_strNextAfterKey = strLastScanned;
    } else if (bPageTruncated && !vEntries.empty()) {
        scan.m_strNextAfterKey = vEntries.back().first;
    } else {
        scan.m_strNextAfterKey.clear();
    }
    return scan;
}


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
                              bool &bPresent, bool &bInProgress, std::string &strError,
                              bool *pbReadFailure = nullptr) {
    jsMarker = Json::object();
    bPresent = false;
    bInProgress = false;
    if (pbReadFailure != nullptr) {
        *pbReadFailure = false;
    }
    std::optional<std::string> optRaw;
    try {
        optRaw = meta.getGeneric(metastate_detail::kCfMeta, quotaReconcileKey(strProjectId));
    } catch (const std::exception &) {
        if (pbReadFailure != nullptr) {
            *pbReadFailure = true;
            strError = "配额校正标记读取失败";
            return false;
        }
        throw;
    }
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
    //
    // 与复核扫描同构但独立游标：跳过 ACK 墓碑与畸形条目，前三个长期投影失败的项目
    // 不会永久占满名额。扫描有界（每轮 64 键、最多 3 个项目）。
    const MetaState::ScanPage page = m_meta->scanGenericWithKeysFrom(
        metastate_detail::kCfMeta, "lineage/outbox/", m_strLineageOutboxSweepAfterKey, 64);
    if (page.m_bError) {
        return false;
    }
    std::vector<std::pair<std::string, std::string>> vEntries;
    vEntries.reserve(page.m_vEntries.size());
    for (const MetaState::RawEntry &entry : page.m_vEntries) {
        vEntries.emplace_back(entry.m_strKey, entry.m_strValue);
    }
    const LineageOutboxScan scan = selectLineageOutboxProjects(vEntries, 3, page.m_bTruncated);
    m_strLineageOutboxSweepAfterKey = scan.m_strNextAfterKey;
    bool bDrained = false;
    for (const std::string &strProject : scan.m_vProjects) {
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
        const std::string strState = jsTask.value("state", "");
        if (strState != "QUEUED" && strState != "RUNNING") {
            continue;
        }
        const auto optMeta = readMetaJson(
            *m_meta, importMetaKey(jsTask.value("project_id", ""),
                                   jsTask.value("import_id", "")));
        if (!optMeta.has_value()) {
            continue;
        }
        const Json &jsImportMeta = *optMeta;
        if (strState == "RUNNING" &&
            jsImportMeta.value("lease_until_ms", uint64_t{0}) >
                static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          tpNow.time_since_epoch())
                                          .count())) {
            continue;
        }
        // 最小年龄 1s：正常入队任务在下一轮 2s 扫描即可被领取；RUNNING 仍按租约过期接管。
        const auto fnStr = [](const Json &js, const char *pszKey) -> std::string {
            const auto iter = js.find(pszKey);
            return (iter != js.end() && iter->is_string()) ? iter->get<std::string>()
                                                           : std::string();
        };
        const auto optCreated = parseRfc3339(fnStr(jsTask, "created_at"));
        if (!optCreated.has_value() || tpNow - *optCreated < std::chrono::seconds(1)) {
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
            commitLineage(cmd::encodeLineageImportState(
                              strProjectId, strImportId, "claim", jsClaim, Json(), Json(),
                              u64EpochBefore, cmd::kStateConsistencyCommandVersion),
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
        // 终结路径：本 worker 的新执行入口统一使用 cv26（enqueue/claim/fail/finish 同门控）。
        //   - 实际续期过：走带 epoch/attempt/term/截止时间围栏的 complete_import_lease，
        //     外层同为 cv26，内层 finish/fail 复用同一围栏与实际逐项裁决。
        //   - 未续期：直接提交 cv26 finish/fail。
        //   - 旧 cv11/cv24 日志由 apply 的版本分支按历史语义重放，不经过这里的编码。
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
            // 新执行入口的 fail/finish 都显式 cv26：apply 以权威当前任务 revision+1 与
            // import_meta.epoch 落终态，不再信任 worker 读取时的物化快照。旧 cv11/cv24
            // 历史记录仍按各自旧语义重放（不经过本分支的新编码）。
            if (strOutcome == "fail") {
                return commitLineage(
                    cmd::encodeLineageImportState(strProjectId, strImportId, "fail", jsTaskFinal,
                                                  Json(), Json(), u64Epoch,
                                                  cmd::kStateConsistencyCommandVersion),
                    lineageInternalAuth(strProjectId));
            }
            return commitLineage(
                cmd::encodeLineageImportState(strProjectId, strImportId, "finish", jsTaskFinal,
                                              jsRecords, jsItems, u64Epoch,
                                              cmd::kStateConsistencyCommandVersion),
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
            // ordinal 已折叠为 index_ordinal，不再出厂；record_index 必须保留到 apply：
            // cv26 finish 要用它把 ingress ordinal 映射到实际投影记录，再按 ingest 的
            // 逐项裁决生成回执。apply 写 import_item 前会擦除该内部键（契约
            // additionalProperties=false），legacy cv11 分支也只挑契约字段。
            jsItem.erase("ordinal");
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

bool DistributedEngine::driveLineageProjectionRebuild(
    const std::string &strProjectId, const std::string &strTaskId,
    std::uint64_t u64CanonicalVisibleGeneration, int nMaxPages, Json &jsTask,
    bool &bProgressed) {
    bProgressed = false;
    const std::uint64_t u64Target = jsTask.value("building", std::uint64_t{0});
    const std::string strJobId =
        jsTask.value("job_id", std::string()).empty()
            ? strTaskId
            : jsTask.value("job_id", std::string());
    if (u64Target == 0 || u64CanonicalVisibleGeneration == 0 || nMaxPages <= 0) {
        return false;
    }
    const auto fnRecheck = [&]() -> bool {
        MetaStateReadSnapshot recheck = m_meta->beginReadSnapshot();
        if (!recheck.valid()) {
            return false;
        }
        Json jsRechecked;
        std::string strTaskError;
        if (readLineageProjectionTask(recheck, strProjectId, strTaskId, jsRechecked,
                                      strTaskError) != ProjectionTaskReadStatus::kOk) {
            return false;
        }
        jsTask = std::move(jsRechecked);
        return true;
    };
    for (int nPage = 0; nPage < nMaxPages; ++nPage) {
        if (jsTask.value("builder_done", false)) {
            break;
        }
        lineage_projection::ProjectionCursor cursor;
        const std::string strFamily = jsTask.value("cursor_family", std::string("entity"));
        if (strFamily == "entity") {
            cursor.m_eFamily = lineage_projection::ProjectionRowFamily::kEntity;
        } else if (strFamily == "edge") {
            cursor.m_eFamily = lineage_projection::ProjectionRowFamily::kEdge;
        } else {
            return false;
        }
        if (!base64UrlDecode(jsTask.value("after_key_b64", std::string()),
                             cursor.m_strAfterCanonicalKey)) {
            return false;
        }
        const EngineResult pageResult = translateLineageCommit(
            commitLineage(lineage_projection::encodeLineageProjectionPage(
                              strProjectId, strTaskId, strJobId, u64Target,
                              u64CanonicalVisibleGeneration,
                              jsTask.value("page_seq", std::uint64_t{0}), cursor,
                              lineage_projection::kLineageProjectionDefaultPageRows,
                              lineage_projection::kLineageProjectionDefaultPageBytes,
                              nowRfc3339()),
                          lineageInternalAuth(strProjectId)),
            "血缘投影分页");
        if (pageResult.m_nStatus != 200) {
            // 同一任务被维护/同键请求先推进：重读后按 COMPLETE 收敛或续跑，不另起代。
            if (pageResult.m_nStatus == 409 && fnRecheck()) {
                if (jsTask.value("state", std::string()) == "COMPLETE") {
                    return true;
                }
                continue;
            }
            return false;
        }
        jsTask = pageResult.m_jsBody;
        bProgressed = true;
        if (jsTask.value("state", std::string()) == "COMPLETE") {
            return true;
        }
    }
    if (jsTask.value("builder_done", false) &&
        jsTask.value("state", std::string()) != "COMPLETE") {
        const EngineResult finishResult = translateLineageCommit(
            commitLineage(lineage_projection::encodeLineageProjectionFinish(
                              strProjectId, strTaskId, strJobId, u64Target,
                              jsTask.value("page_seq", std::uint64_t{0}), nowRfc3339()),
                          lineageInternalAuth(strProjectId)),
            "血缘投影切换");
        if (finishResult.m_nStatus != 200) {
            if (finishResult.m_nStatus == 409 && fnRecheck() &&
                jsTask.value("state", std::string()) == "COMPLETE") {
                return true;
            }
            return false;
        }
        jsTask = finishResult.m_jsBody;
        bProgressed = true;
    }
    return true;
}

bool DistributedEngine::driveLineageProjectionRetire(
    const std::string &strProjectId, const std::string &strTaskId, int nMaxPages,
    Json &jsTask, bool &bProgressed) {
    bProgressed = false;
    const std::uint64_t u64Retired = jsTask.value("retired_generation", std::uint64_t{0});
    std::string strAfterKey;
    if (u64Retired == 0 || nMaxPages <= 0 ||
        !base64UrlDecode(jsTask.value("after_key_b64", std::string()), strAfterKey)) {
        return false;
    }
    const auto fnRecheck = [&]() -> bool {
        MetaStateReadSnapshot recheck = m_meta->beginReadSnapshot();
        if (!recheck.valid()) {
            return false;
        }
        Json jsRechecked;
        std::string strTaskError;
        if (readLineageProjectionTask(recheck, strProjectId, strTaskId, jsRechecked,
                                      strTaskError) != ProjectionTaskReadStatus::kOk) {
            return false;
        }
        jsTask = std::move(jsRechecked);
        return true;
    };
    for (int nPage = 0; nPage < nMaxPages; ++nPage) {
        const EngineResult retireResult = translateLineageCommit(
            commitLineage(lineage_projection::encodeLineageProjectionRetire(
                              strProjectId, strTaskId, u64Retired, strAfterKey, 256,
                              nowRfc3339()),
                          lineageInternalAuth(strProjectId)),
            "血缘投影退役");
        if (retireResult.m_nStatus != 200) {
            if (retireResult.m_nStatus == 409 && fnRecheck() &&
                jsTask.value("state", std::string()) == "COMPLETE") {
                return true;
            }
            return false;
        }
        jsTask = retireResult.m_jsBody;
        bProgressed = true;
        if (jsTask.value("state", std::string()) == "COMPLETE") {
            return true;
        }
        if (!base64UrlDecode(jsTask.value("after_key_b64", std::string()),
                             strAfterKey)) {
            return false;
        }
    }
    return true;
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
    // CV46 投影维护续跑：崩溃/换主后从持久化任务记录继续有界分页、收尾和精确退役清理。
    // 每轮最多检查 64 个任务、处理 2 个任务；每个任务最多 4 页，避免维护线程被单项目占满。
    const MetaState::ScanPage projPage = m_meta->scanGenericWithKeysFrom(
        metastate_detail::kCfMeta, "lineage/projection_task/",
        m_strLineageProjectionSweepAfterKey, 64);
    if (!projPage.m_bError) {
        size_t nProjectionHandled = 0;
        for (const MetaState::RawEntry &entry : projPage.m_vEntries) {
            if (nProjectionHandled >= 2) {
                break;
            }
            Json jsTask;
            try {
                jsTask = parseJsonStrict(entry.m_strValue, "lineage maintenance task");
            } catch (const std::exception &) {
                continue;
            }
            if (!jsTask.is_object()) {
                continue;
            }
            const std::string strKind = jsTask.value("kind", std::string());
            if (strKind != "PROJECTION_REBUILD" && strKind != "PROJECTION_RETIRE") {
                continue;
            }
            if (jsTask.value("state", std::string()) != "RUNNING") {
                continue;
            }
            const std::string strProject = jsTask.value("project_id", std::string());
            const std::string strTaskId = jsTask.value("maintenance_id", std::string());
            if (strProject.empty() || strTaskId.size() != 32) {
                continue;
            }
            // 维护续跑只依赖 selector 的严格读取；损坏 selector 由查询/写入失败关闭，
            // 这里跳过并等下一轮（不在 apply 外猜测或改写选择器）。selector 与内部任务
            // 必须同一快照读取；快照在进入 commitLineage 循环前释放，避免 close/restore
            // 等待维护线程的在途读快照。
            uint64_t u64SnapshotCanonicalTag = 0;
            uint64_t u64SnapshotBuilding = 0;
            Json jsSnapshotTask;
            {
                MetaStateReadSnapshot projSnapshot = m_meta->beginReadSnapshot();
                if (!projSnapshot.valid()) {
                    continue;
                }
                const lineage_projection::LineageProjectionSelectorRead projSelector =
                    lineage_projection::readLineageProjectionSelector(projSnapshot,
                                                                      strProject);
                if (projSelector.m_eStatus !=
                    lineage_projection::LineageProjectionStatus::kOk) {
                    continue;
                }
                u64SnapshotCanonicalTag =
                    projSelector.m_selector.m_u64CanonicalVisibleGeneration;
                u64SnapshotBuilding =
                    projSelector.m_selector.m_u64BuildingProjectionGeneration;
                std::string strTaskValue;
                if (projSnapshot.get(metastate_detail::kCfMeta, entry.m_strKey,
                                     strTaskValue) !=
                    MetaStateReadSnapshot::LookupStatus::kOk) {
                    continue;
                }
                try {
                    jsSnapshotTask =
                        parseJsonStrict(strTaskValue, "lineage projection task");
                } catch (const std::exception &) {
                    continue;
                }
                if (!jsSnapshotTask.is_object()) {
                    continue;
                }
            }
            bool bTaskProgressed = false;
            if (strKind == "PROJECTION_REBUILD") {
                const uint64_t u64Target =
                    jsSnapshotTask.value("building", uint64_t{0});
                if (u64Target == 0 || u64SnapshotBuilding != u64Target) {
                    continue;
                }
                if (!driveLineageProjectionRebuild(
                        strProject, strTaskId, u64SnapshotCanonicalTag, 4,
                        jsSnapshotTask, bTaskProgressed)) {
                    continue;
                }
            } else if (!driveLineageProjectionRetire(strProject, strTaskId, 4,
                                                     jsSnapshotTask,
                                                     bTaskProgressed)) {
                continue;
            }
            if (bTaskProgressed) {
                ++nProjectionHandled;
                bSubmitted = true;
            }
        }
        if (projPage.m_bTruncated && !projPage.m_vEntries.empty()) {
            m_strLineageProjectionSweepAfterKey = projPage.m_vEntries.back().m_strKey;
        } else {
            m_strLineageProjectionSweepAfterKey.clear();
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
    //
    // - legacy processReviewQueue 会把整键写成 {"state":"CONSUMED"} 墓碑而仍保留键；
    //   只按前缀收集会让已消费历史键长期占据名额。
    // - 前三个仍有 CAS 不匹配/未决项的项目可能在多轮内都结不清；固定从头取前三个会
    //   永久饿死后面的项目。这里用与 generation/quota 维护扫描相同的轻量游标：每轮从
    //   上次位置继续，扫描完/无命中后回到起点。
    // - state/items 先做类型检查，单个畸形字段只跳过该键，不中断其余扫描。
    const MetaState::ScanPage page = m_meta->scanGenericWithKeysFrom(
        metastate_detail::kCfMeta, "lineage/review/", m_strLineageReviewSweepAfterKey, 64);
    if (page.m_bError) {
        return false;
    }
    std::vector<std::pair<std::string, std::string>> vEntries;
    vEntries.reserve(page.m_vEntries.size());
    for (const MetaState::RawEntry &entry : page.m_vEntries) {
        vEntries.emplace_back(entry.m_strKey, entry.m_strValue);
    }
    const LineageReviewScan scan = selectLineageReviewProjects(vEntries, 3, page.m_bTruncated);
    m_strLineageReviewSweepAfterKey = scan.m_strNextAfterKey;
    if (scan.m_vProjects.empty()) {
        return false;
    }
    bool bSubmitted = false;
    for (const std::string &strProject : scan.m_vProjects) {
        const auto optResult = commitLineage(
            cmd::encodeLineageReviewDrain(strProject, 100, nowRfc3339()),
            lineageInternalAuth(strProject));
        if (optResult.has_value()) {
            bSubmitted = true;
        }
    }
    return bSubmitted;
}

bool DistributedEngine::prepareLineageConversionFact(
    const std::string &strProjectId, const Json &jsTask,
    const std::string &strResultPackageId, uint64_t u64ResultVersion, Json &jsFact,
    bool &bReportPresent, std::string &strError) {
    jsFact = Json::object();
    bReportPresent = false;
    strError.clear();
    if (m_meta == nullptr) {
        strError = "元数据未打开";
        return false;
    }
    if (u64ResultVersion == 0 || jsTask.value("project_id", "") != strProjectId ||
        jsTask.value("state", "") != "SUCCEEDED" ||
        jsTask.value("result_package_id", "") != strResultPackageId ||
        jsTask.value("result_version", uint64_t{0}) != u64ResultVersion) {
        strError = "成功转换任务与结果引用不一致";
        return false;
    }
    const auto optResultPkg = readPackageMetaStrict(*m_meta, strResultPackageId);
    if (!optResultPkg.has_value() ||
        packageFromJson(*optResultPkg).m_strProjectId != strProjectId) {
        strError = "结果包不存在或不属于本项目";
        return false;
    }
    const auto optResultVersion =
        m_meta->getPackageVersion(strResultPackageId, u64ResultVersion);
    if (!optResultVersion.has_value()) {
        strError = "结果版本不存在";
        return false;
    }
    const VersionStore resultVersion = versionFromJson(*optResultVersion);
    if (resultVersion.m_strState != "PUBLISHED" ||
        resultVersion.m_strManifestDigest.empty()) {
        strError = "结果版本未发布或缺少摘要";
        return false;
    }
    // 先由权威 Manifest 判定"是否存在适用报告"，再决定是否物化/读取来源：
    // 无报告是合法普通转换，来源不可用不影响成功；有报告但来源/字节失败必须拒绝。
    {
        const Json jsManifest = resultVersion.m_optManifest.value_or(Json::object());
        bool bHasEntry = false;
        if (jsManifest.is_object()) {
            const auto iterEntries = jsManifest.find("entries");
            if (iterEntries != jsManifest.end() && iterEntries->is_array()) {
                for (const Json &jsEntry : *iterEntries) {
                    if (jsEntry.is_object() &&
                        jsEntry.value("path", "") == "conversion/report.json") {
                        bHasEntry = true;
                        break;
                    }
                }
            }
        }
        if (!bHasEntry) {
            strError = "结果版本没有 conversion/report.json";
            return false;
        }
        bReportPresent = true;
    }
    const std::string strSourcePackageId = jsTask.value("source_package_id", "");
    const uint64_t u64SourceVersion =
        jsTask.value("source_version", uint64_t{0});
    if (strSourcePackageId.empty() || u64SourceVersion == 0) {
        strError = "转换任务缺少冻结来源";
        return false;
    }
    std::string strSourceManifestDigest;
    bool bSourceDigestAvailable = false;
    Json jsSourceManifest = Json::object();
    const auto optSourceMeta = readPackageMetaStrict(*m_meta, strSourcePackageId);
    if (optSourceMeta.has_value() &&
        packageFromJson(*optSourceMeta).m_strProjectId != strProjectId) {
        strError = "来源包不属于本项目";
        return false;
    }
    if (optSourceMeta.has_value()) {
        const auto optSourceVersion =
            m_meta->getPackageVersion(strSourcePackageId, u64SourceVersion);
        if (optSourceVersion.has_value()) {
            const VersionStore sourceVersion = versionFromJson(*optSourceVersion);
            jsSourceManifest = sourceVersion.m_optManifest.value_or(Json::object());
            const bool bTombstoned = sourceVersion.m_strState == "DELETED" ||
                                     sourceVersion.m_strState == "PURGED";
            if (!sourceVersion.m_strManifestDigest.empty() &&
                (sourceVersion.m_strState == "PUBLISHED" || bTombstoned)) {
                strSourceManifestDigest = sourceVersion.m_strManifestDigest;
                bSourceDigestAvailable = true;
            } else if (!bTombstoned) {
                strError = "来源版本状态或摘要不可用，无法证明固定来源";
                return false;
            }
        }
    }
    std::string strReportBytes;
    std::string strReportEntrySha;
    bool bReportFound = false;
    for (const Json &jsEntry :
         resultVersion.m_optManifest.value_or(Json::object()).value("entries", Json::array())) {
        if (jsEntry.value("path", "") != "conversion/report.json") {
            continue;
        }
        bReportFound = true;
        bReportPresent = true;
        strReportEntrySha = jsEntry.value("sha256", "");
        if (!readBlobFromMetadata(strProjectId, jsEntry.value("blob_id", ""), strReportBytes,
                                  8ULL << 20)) {
            strError = "转换报告不可读取";
            return false;
        }
        break;
    }
    if (!bReportFound) {
        strError = "结果版本没有 conversion/report.json";
        return false;
    }
    Json jsReport;
    try {
        jsReport = parseJsonStrict(strReportBytes, "conversion report");
    } catch (const std::exception &) {
        strError = "转换报告不是合法 JSON";
        return false;
    }
    const std::string strReportSha = sha256Hex(strReportBytes);
    if (!strReportEntrySha.empty() && strReportEntrySha != strReportSha) {
        strError = "转换报告字节摘要与 Manifest 不一致";
        return false;
    }
    const Json jsResultRef = {{"package_id", strResultPackageId},
                              {"version", u64ResultVersion},
                              {"manifest_digest", resultVersion.m_strManifestDigest}};
    const std::string strConverter = jsTask.value("converter", "");
    const bool bHdf5Converter = strConverter == "hdf5-to-lerobot-v3";
    const Json jsTaskSource = {{"package_id", strSourcePackageId},
                               {"version", u64SourceVersion}};
    Json jsPreparedReport;
    std::string strPrepareError;
    if (!lineage::prepareConversionReportSource(jsReport, jsTaskSource, bHdf5Converter,
                                                jsPreparedReport, strPrepareError)) {
        strError = "转换报告来源被拒：" + strPrepareError;
        return false;
    }
    lineage::AdapterContext ctx;
    ctx.m_jsConversionSources = {{"state", "SUCCEEDED"}, {"result_ref", jsResultRef}};
    if (bSourceDigestAvailable) {
        ctx.m_jsConversionSources["source_ref"] = Json{
            {"package_id", strSourcePackageId},
            {"version", u64SourceVersion},
            {"manifest_digest", strSourceManifestDigest}};
    }
    ctx.m_jsSourceSha256 = {{"conversion/report.json", strReportSha}};
    if (bHdf5Converter && jsSourceManifest.is_object() && !jsSourceManifest.empty()) {
        lineage::AdapterContext sourceCtx;
        lineage::OnlineFeedbackSource onlineSource;
        std::string strOnlineError;
        const lineage::OnlineFeedbackStatus eOnline = resolveOnlineFeedbackManifestFromState(
            *m_meta, strProjectId, jsSourceManifest, sourceCtx, onlineSource, strOnlineError);
        if (eOnline == lineage::OnlineFeedbackStatus::kResolved &&
            lineage::conversionReportMatchesOnlineFeedbackSource(
                jsPreparedReport, onlineSource.m_strPath, onlineSource.m_strSha256)) {
            ctx.m_jsEpisodeMap = sourceCtx.m_jsEpisodeMap;
        } else if (eOnline == lineage::OnlineFeedbackStatus::kInvalid) {
            logWarn("engine.lineage_auto_conversion_online_feedback_invalid",
                    {{"project_id", strProjectId}, {"error", strOnlineError}});
        }
    }
    std::string strAdapterError;
    if (!lineage::projectPlatformConversion(jsPreparedReport, {{"result_ref", jsResultRef}}, ctx,
                                            jsFact, strAdapterError)) {
        strError = "转换投影失败：" + strAdapterError;
        return false;
    }
    if (!bSourceDigestAvailable) {
        // 没有可核对的固定源摘要：不得采用报告里未经平台版本记录验证的 source digest。
        // 只保留显式来源不可用 gap，并去掉 adapter 可能据报告摘要建立的 converted_to。
        Json vKeptLinks = Json::array();
        for (const Json &jsLink : jsFact.value("links", Json::array())) {
            if (jsLink.value("type", "") == "converted_to") {
                const Json jsFrom = jsLink.value("from", Json::object());
                if (jsFrom.value("id", "") == strSourcePackageId &&
                    jsFrom.value("version", uint64_t{0}) == u64SourceVersion) {
                    continue;
                }
            }
            vKeptLinks.push_back(jsLink);
        }
        jsFact["links"] = std::move(vKeptLinks);
        Json vGaps = jsFact.value("gaps", Json::array());
        bool bHasSourceGap = false;
        for (const Json &jsGap : vGaps) {
            if (jsGap.value("field", "") == "converted_to.source_digest") {
                bHasSourceGap = true;
                break;
            }
        }
        if (!bHasSourceGap) {
            vGaps.push_back(Json{{"field", "converted_to.source_digest"},
                                 {"reason", "REFERENCE_MISSING"}});
        }
        jsFact["gaps"] = std::move(vGaps);
        std::string strNormalizeError;
        if (!lineage::normalizeNativeFact(jsFact, strNormalizeError)) {
            strError = "来源不可用事实规范化失败：" + strNormalizeError;
            return false;
        }
    }
    std::string strValidateError;
    if (!lineage::validateNativeFact(jsFact, strValidateError)) {
        strError = "转换事实非法：" + strValidateError;
        return false;
    }
    return true;
}

bool DistributedEngine::prepareLineageQcFact(const std::string &strProjectId,
                                             const Json &jsTask,
                                             const Json &jsQualityResult, Json &jsFact,
                                             std::string &strError) {
    jsFact = Json::object();
    strError.clear();
    if (m_meta == nullptr) {
        strError = "元数据未打开";
        return false;
    }
    if (!jsQualityResult.is_object() ||
        !jsQualityResult.value("qc_ref", Json::object()).is_object()) {
        strError = "质检结果缺少 qc_ref";
        return false;
    }
    const Json jsQcRef = jsQualityResult.value("qc_ref", Json::object());
    const std::string strQcPackageId = jsQcRef.value("package_id", "");
    const uint64_t u64QcVersion = jsQcRef.value("version", uint64_t{0});
    const uint64_t u64Episode = jsQcRef.value("episode_index", uint64_t{0});
    const std::string strSourcePackageId = jsQcRef.value("source_package_id", "");
    const uint64_t u64SourceVersion = jsQcRef.value("source_version", uint64_t{0});
    const std::string strAnnotationDigest = jsQcRef.value("annotation_digest", "");
    const std::string strReportBlobId = jsQcRef.value("report_blob_id", "");
    const std::string strReportSha = jsQcRef.value("report_sha256", "");
    if (strQcPackageId.empty() || u64QcVersion == 0 || strSourcePackageId.empty() ||
        u64SourceVersion == 0 || strAnnotationDigest.size() != 64 ||
        strReportBlobId.empty() || strReportSha.size() != 64 ||
        jsTask.value("project_id", "") != strProjectId ||
        jsTask.value("state", "") != "SUCCEEDED" ||
        jsTask.value("result_package_id", "") != strQcPackageId ||
        jsTask.value("result_version", uint64_t{0}) != u64QcVersion) {
        strError = "质检结果或任务引用不完整";
        return false;
    }
    const auto optResultPkg = readPackageMetaStrict(*m_meta, strQcPackageId);
    if (!optResultPkg.has_value() ||
        packageFromJson(*optResultPkg).m_strProjectId != strProjectId) {
        strError = "QC 结果包不存在或不属于本项目";
        return false;
    }
    const auto optResultVersion = m_meta->getPackageVersion(strQcPackageId, u64QcVersion);
    if (!optResultVersion.has_value()) {
        strError = "QC 结果版本不存在";
        return false;
    }
    const VersionStore resultVersion = versionFromJson(*optResultVersion);
    if (resultVersion.m_strState != "PUBLISHED" ||
        resultVersion.m_strManifestDigest.empty()) {
        strError = "QC 结果版本未发布或缺少摘要";
        return false;
    }
    std::string strReportBytes;
    if (!readBlobFromMetadata(strProjectId, strReportBlobId, strReportBytes, 4ULL << 20)) {
        strError = "QC 报告不可读取";
        return false;
    }
    if (sha256Hex(strReportBytes) != strReportSha) {
        strError = "QC 报告字节摘要与 qc_ref 不一致";
        return false;
    }
    Json jsReport;
    try {
        jsReport = parseJsonStrict(strReportBytes, "qc report");
    } catch (const std::exception &) {
        strError = "QC 报告不是合法 JSON";
        return false;
    }
    char szPath[64];
    std::snprintf(szPath, sizeof(szPath), "qc/episodes/%06llu.json",
                  static_cast<unsigned long long>(u64Episode));
    const Json jsIndexEntry = {
        {"episode_index", u64Episode},
        {"annotation_digest", strAnnotationDigest},
        {"decision", jsQualityResult.value("decision", "")},
        {"result_ref",
         {{"package_id", strQcPackageId},
          {"version", u64QcVersion},
          {"manifest_digest", resultVersion.m_strManifestDigest}}}};
    const Json jsAnnotationRef = {
        {"kind", "annotation"},
        {"id", strSourcePackageId},
        {"version", u64SourceVersion},
        {"episode_index", u64Episode},
        {"digest", strAnnotationDigest}};
    lineage::AdapterContext ctx;
    ctx.m_jsSourceSha256[szPath] = strReportSha;
    std::string strAdapterError;
    if (!lineage::projectPlatformQc(jsIndexEntry, jsReport, jsAnnotationRef, ctx, jsFact,
                                    strAdapterError)) {
        strError = "质检投影失败：" + strAdapterError;
        return false;
    }
    std::string strValidateError;
    if (!lineage::validateNativeFact(jsFact, strValidateError)) {
        strError = "质检事实非法：" + strValidateError;
        return false;
    }
    return true;
}

bool DistributedEngine::applyLineageConversionOutbox(
    const std::string &strProjectId, const Json &jsNext,
    const std::string &strResultPackageId, uint64_t u64ResultVersion,
    const std::vector<Json> &vFacts, std::vector<MetaState::RawWrite> &vWrites,
    bool &bRetryable, bool &bStorageFailure, std::string &strError) {
    bRetryable = false;
    bStorageFailure = false;
    strError.clear();
    std::string strSourcePackageId;
    uint64_t u64SourceVersion = 0;
    Json jsQualityResult = Json::object();
    Json jsQcRef = Json::object();
    std::string strCreatedAt;
    std::string strQcPackageId;
    uint64_t u64QcVersion = 0;
    uint64_t u64QcEpisode = 0;
    std::string strQcSourceId;
    uint64_t u64QcSourceVersion = 0;
    std::string strQcAnnotationDigest;
    std::string strQcReportSha;
    try {
        strSourcePackageId = stringOrEmpty(jsNext, "source_package_id");
        u64SourceVersion = jsNext.value("source_version", uint64_t{0});
        jsQualityResult = jsNext.value("quality_result", Json::object());
        if (jsQualityResult.is_object()) {
            const auto iterQcRef = jsQualityResult.find("qc_ref");
            if (iterQcRef != jsQualityResult.end() && iterQcRef->is_object()) {
                jsQcRef = *iterQcRef;
                strQcPackageId = jsQcRef.value("package_id", std::string());
                u64QcVersion = jsQcRef.value("version", uint64_t{0});
                u64QcEpisode = jsQcRef.value("episode_index", uint64_t{0});
                strQcSourceId = jsQcRef.value("source_package_id", std::string());
                u64QcSourceVersion = jsQcRef.value("source_version", uint64_t{0});
                strQcAnnotationDigest =
                    jsQcRef.value("annotation_digest", std::string());
                strQcReportSha = jsQcRef.value("report_sha256", std::string());
            }
        }
        strCreatedAt = stringOrEmpty(jsNext, "completed_at");
    } catch (const std::exception &) {
        strError = "任务命令字段类型非法";
        return false;
    }
    lineage::LineageStore store(*m_meta);
    lineage::FeatureState feature;
    std::string strFeatureError;
    const lineage::FeatureReadStatus eFeatureStatus =
        store.readFeatureStrict(feature, strFeatureError);
    if (eFeatureStatus == lineage::FeatureReadStatus::kCorrupt) {
        bStorageFailure = true;
        strError = strFeatureError;
        return false;
    }
    if (eFeatureStatus == lineage::FeatureReadStatus::kOk && feature.m_bAtomicOutbox &&
        m_meta->maxCommandVersion() < cmd::kAtomicOutboxCommandVersion) {
        bStorageFailure = true;
        strError = "原子 outbox 标记存在但已应用命令版本水位低于 45";
        return false;
    }
    if (vFacts.size() > 2) {
        strError = "成功转换携带超过 2 条血缘事实";
        return false;
    }
    // §11.1：全局血缘 enabled=false 时不做新的血缘处理，也不累积 outbox。
    // cv45 marker 只决定生产者命令版本门控；关闭期间到达的事实一律忽略（不写 outbox）。
    if (!feature.m_bEnabled) {
        return true;
    }
    const auto optResultVersion =
        m_meta->getPackageVersion(strResultPackageId, u64ResultVersion);
    if (!optResultVersion.has_value()) {
        strError = "结果版本不存在";
        return false;
    }
    const VersionStore resultVersion = versionFromJson(*optResultVersion);
    if (resultVersion.m_strState != "PUBLISHED" ||
        resultVersion.m_strManifestDigest.empty()) {
        strError = "结果版本未发布或缺少摘要";
        return false;
    }
    const Json jsManifest = resultVersion.m_optManifest.value_or(Json::object());
    bool bConversionReportPresent = false;
    if (jsManifest.is_object()) {
        const auto iterEntries = jsManifest.find("entries");
        if (iterEntries != jsManifest.end() && iterEntries->is_array()) {
            for (const Json &jsEntry : *iterEntries) {
                if (jsEntry.is_object() &&
                    jsEntry.value("path", "") == "conversion/report.json") {
                    bConversionReportPresent = true;
                    break;
                }
            }
        }
    }
    if (strSourcePackageId.empty() || u64SourceVersion == 0) {
        strError = "转换任务缺少冻结来源";
        return false;
    }
    std::string strSourceManifestDigest;
    bool bSourceFixed = false;
    bool bSourceUnavailable = false;
    const auto optSourceMeta = readPackageMetaStrict(*m_meta, strSourcePackageId);
    if (optSourceMeta.has_value()) {
        if (packageFromJson(*optSourceMeta).m_strProjectId != strProjectId) {
            strError = "来源包不属于本项目";
            return false;
        }
        const auto optSourceVersion =
            m_meta->getPackageVersion(strSourcePackageId, u64SourceVersion);
        if (!optSourceVersion.has_value()) {
            bSourceUnavailable = true;
        } else {
            const VersionStore sourceVersion = versionFromJson(*optSourceVersion);
            const bool bTombstoned = sourceVersion.m_strState == "DELETED" ||
                                     sourceVersion.m_strState == "PURGED";
            if (!sourceVersion.m_strManifestDigest.empty() &&
                (sourceVersion.m_strState == "PUBLISHED" || bTombstoned)) {
                strSourceManifestDigest = sourceVersion.m_strManifestDigest;
                bSourceFixed = true;
            } else if (bTombstoned) {
                bSourceUnavailable = true;
            } else {
                strError = "来源版本状态或摘要不可用，无法证明固定来源";
                return false;
            }
        }
    } else {
        bSourceUnavailable = true;
    }
    const bool bExpectQc = !jsQcRef.empty();
    if (vFacts.empty()) {
        if (!feature.m_bEnabled) {
            return true;
        }
        if (bConversionReportPresent) {
            bRetryable = true;
            strError = "成功转换缺少 platform_conversion 事实";
            return false;
        }
        if (bExpectQc) {
            bRetryable = true;
            strError = "成功质检缺少 platform_qc 事实";
            return false;
        }
        // feature 开启，但权威 Manifest 证明本次没有适用转换报告：合法完成，不伪造事实。
        return true;
    }
    bool bHasConversion = false;
    bool bHasQc = false;
    for (const Json &jsFact : vFacts) {
        if (!jsFact.is_object()) {
            strError = "血缘事实必须是对象";
            return false;
        }
        std::string strFactError;
        if (!lineage::validateNativeFact(jsFact, strFactError)) {
            strError = "血缘事实非法：" + strFactError;
            return false;
        }
        const std::string strType = jsFact.value("record_type", "");
        if (strType == "platform_conversion") {
            if (bHasConversion) {
                strError = "platform_conversion 事实重复";
                return false;
            }
            const Json jsSubject = jsFact.value("subject", Json::object());
            const Json jsSourceRef = jsFact.value("source_ref", Json::object());
            const Json jsSource = jsFact.value("source", Json::object());
            const std::string strExpectedNativeId =
                "platform_conversion/" + strResultPackageId + "/v" +
                std::to_string(u64ResultVersion) + "/completed";
            if (jsSubject.value("kind", "") != "package" ||
                jsSubject.value("id", "") != strResultPackageId ||
                jsSubject.value("version", uint64_t{0}) != u64ResultVersion ||
                jsSubject.value("digest", "") != resultVersion.m_strManifestDigest ||
                jsSourceRef.value("package_id", "") != strResultPackageId ||
                jsSourceRef.value("version", uint64_t{0}) != u64ResultVersion ||
                jsSourceRef.value("manifest_digest", "") !=
                    resultVersion.m_strManifestDigest ||
                jsSource.value("path", "") != "conversion/report.json" ||
                jsFact.value("native_id", "") != strExpectedNativeId) {
                strError = "platform_conversion 未固定到结果版本";
                return false;
            }
            if (!bConversionReportPresent) {
                strError = "结果版本没有 conversion/report.json，不接受转换事实";
                return false;
            }
            bool bReportShaChecked = false;
            if (jsManifest.is_object()) {
                const auto iterEntries = jsManifest.find("entries");
                if (iterEntries != jsManifest.end() && iterEntries->is_array()) {
                    for (const Json &jsEntry : *iterEntries) {
                        if (!jsEntry.is_object() ||
                            jsEntry.value("path", "") != "conversion/report.json") {
                            continue;
                        }
                        const std::string strBlobId =
                            jsEntry.value("blob_id", std::string());
                        if (strBlobId.empty()) {
                            strError = "conversion/report.json 缺少 blob_id";
                            return false;
                        }
                        // apply 不读 Blob：用同项目 COMMITTED Object 元数据里的权威
                        // digest 复核。Manifest 允许只带 path/role/blob_id，不强制 sha。
                        const auto optObject = m_meta->getObject(strBlobId);
                        if (!optObject.has_value() ||
                            optObject->m_strTenant != strProjectId ||
                            optObject->m_eState != ObjectState::kCommitted ||
                            !isLowerHexText(optObject->m_strSha256, 64)) {
                            strError = "conversion/report.json 的 Object 未提交或摘要不可用";
                            return false;
                        }
                        const std::string strAuthoritativeSha = optObject->m_strSha256;
                        if (const auto iterSha = jsEntry.find("sha256");
                            iterSha != jsEntry.end() && !iterSha->is_null()) {
                            if (!iterSha->is_string() ||
                                (!iterSha->get<std::string>().empty() &&
                                 iterSha->get<std::string>() != strAuthoritativeSha)) {
                                strError =
                                    "conversion/report.json 显式 sha256 与 Object 摘要不一致";
                                return false;
                            }
                        }
                        if (jsSource.value("sha256", "") != strAuthoritativeSha) {
                            strError = "platform_conversion 报告摘要与 Object 摘要不一致";
                            return false;
                        }
                        bReportShaChecked = true;
                        break;
                    }
                }
            }
            if (!bReportShaChecked) {
                strError = "conversion/report.json 缺少可核对的 Object 摘要";
                return false;
            }
            bool bSourceLink = false;
            bool bUnverifiedSourceLink = false;
            for (const Json &jsLink : jsFact.value("links", Json::array())) {
                if (jsLink.value("type", "") != "converted_to") {
                    continue;
                }
                const Json jsFrom = jsLink.value("from", Json::object());
                if (jsFrom.value("kind", "") != "package" ||
                    jsFrom.value("id", "") != strSourcePackageId ||
                    jsFrom.value("version", uint64_t{0}) != u64SourceVersion) {
                    continue;
                }
                bUnverifiedSourceLink = true;
                if (bSourceFixed &&
                    jsFrom.value("digest", "") == strSourceManifestDigest) {
                    bSourceLink = true;
                }
            }
            if (bSourceFixed) {
                if (!bSourceLink) {
                    strError = "platform_conversion 缺少固定来源 converted_to";
                    return false;
                }
            } else if (bSourceUnavailable) {
                // 来源已确认不可用：只接受显式 gap，绝不接受报告里未验证的 source digest。
                if (bUnverifiedSourceLink) {
                    strError = "来源不可用却携带未验证 converted_to";
                    return false;
                }
                bool bSourceGap = false;
                for (const Json &jsGap : jsFact.value("gaps", Json::array())) {
                    if (jsGap.value("field", "") == "converted_to.source_digest") {
                        bSourceGap = true;
                        break;
                    }
                }
                if (!bSourceGap) {
                    strError = "来源不可用缺少显式 converted_to.source_digest gap";
                    return false;
                }
            } else {
                strError = "来源不可用状态未被确认";
                return false;
            }
            bHasConversion = true;
        } else if (strType == "platform_qc") {
            if (bHasQc) {
                strError = "platform_qc 事实重复";
                return false;
            }
            if (!bExpectQc) {
                strError = "非质检成功转换携带 platform_qc 事实";
                return false;
            }
            const Json jsSubject = jsFact.value("subject", Json::object());
            const Json jsSourceRef = jsFact.value("source_ref", Json::object());
            const Json jsSource = jsFact.value("source", Json::object());
            const uint64_t u64Episode = u64QcEpisode;
            char szPath[64];
            std::snprintf(szPath, sizeof(szPath), "qc/episodes/%06llu.json",
                          static_cast<unsigned long long>(u64Episode));
            const std::string strExpectedNativeId =
                "platform_qc/" + strQcPackageId + "/v" + std::to_string(u64QcVersion) +
                "/episode/" + std::to_string(u64Episode) + "/completed";
            const std::string strQcDigest = jsSubject.value("digest", std::string());

            const auto optQcSourceMeta = readPackageMetaStrict(*m_meta, strQcSourceId);
            bool bQcSourcePublished = false;
            if (optQcSourceMeta.has_value() &&
                packageFromJson(*optQcSourceMeta).m_strProjectId == strProjectId) {
                if (const auto optQcSourceVersion =
                        m_meta->getPackageVersion(strQcSourceId, u64QcSourceVersion);
                    optQcSourceVersion.has_value()) {
                    bQcSourcePublished =
                        versionFromJson(*optQcSourceVersion).m_strState == "PUBLISHED";
                }
            }
            if (!bQcSourcePublished) {
                strError = "platform_qc 的被检来源未发布或不属于本项目";
                return false;
            }
            if (jsSubject.value("kind", "") != "qc" ||
                jsSubject.value("id", "") != strQcPackageId ||
                jsSubject.value("version", uint64_t{0}) != u64QcVersion ||
                jsSubject.value("episode_index", uint64_t{0}) != u64Episode ||
                !isLowerHexText(strQcDigest, 64) ||
                jsFact.value("native_id", "") != strExpectedNativeId ||
                jsSourceRef.value("package_id", "") != strResultPackageId ||
                jsSourceRef.value("version", uint64_t{0}) != u64ResultVersion ||
                jsSourceRef.value("manifest_digest", "") !=
                    resultVersion.m_strManifestDigest ||
                jsSource.value("path", "") != std::string(szPath) ||
                jsSource.value("sha256", "") != strQcReportSha) {
                strError = "platform_qc 未固定到 QC 结果版本/报告";
                return false;
            }
            bool bAnnotationLink = false;
            for (const Json &jsLink : jsFact.value("links", Json::array())) {
                if (jsLink.value("type", "") != "checked_by") {
                    continue;
                }
                const Json jsFrom = jsLink.value("from", Json::object());
                if (jsFrom.value("kind", "") == "annotation" &&
                    jsFrom.value("id", "") == strQcSourceId &&
                    jsFrom.value("version", uint64_t{0}) == u64QcSourceVersion &&
                    jsFrom.value("episode_index", uint64_t{0}) == u64Episode &&
                    jsFrom.value("digest", "") == strQcAnnotationDigest) {
                    bAnnotationLink = true;
                    break;
                }
            }
            bool bAnnotationGap = false;
            for (const Json &jsGap : jsFact.value("gaps", Json::array())) {
                if (jsGap.value("field", "") == "annotation_ref") {
                    bAnnotationGap = true;
                    break;
                }
            }
            if (!bAnnotationLink && !bAnnotationGap) {
                strError = "platform_qc 缺少固定标注引用或其显式 gap";
                return false;
            }
            bHasQc = true;
        } else {
            strError = "成功转换只允许 platform_conversion/platform_qc 事实";
            return false;
        }
        const std::string strOutboxId = sha256Hex(canonicalJson(jsFact)).substr(0, 32);
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(),
            "lineage/outbox/" + encodeSegment(strProjectId) + "/" + strOutboxId,
            dumpJson({{"outbox_id", strOutboxId},
                      {"fact", jsFact},
                      {"created_at", strCreatedAt}})));
    }
    if (feature.m_bEnabled) {
        if (bExpectQc && !bHasQc) {
            bRetryable = true;
            strError = "成功质检缺少 platform_qc 事实";
            return false;
        }
        // 是否期待 conversion 事实由权威 Manifest 决定，不由 hasQC/vFacts 推断。
        if (bConversionReportPresent && !bHasConversion) {
            bRetryable = true;
            strError = "成功转换缺少 platform_conversion 事实";
            return false;
        }
    }
    return true;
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

/**
 * @brief 血缘幂等键按 (项目, op, 动作, 资源, 调用方 key) 分域。
 *
 * 旧实现用固定 tenant `lineage` + 调用方原始 key：不同项目/不同冲突或导入任务只要用
 * 同一个 Idempotency-Key 就会命中彼此的回执。这里派生稳定摘要，历史未分域记录不再被
 * 盲目命中（旧记录形状无法证明归属，宁可重新裁决）。已经按项目+资源分域的 cv24 purge
 * 保持原 key，不经过本函数。
 */
std::string lineageScopedIdemKey(const std::string &strProjectId, const std::string &strOp,
                                 const std::string &strAction, const std::string &strResource,
                                 const std::string &strKey) {
    if (strKey.empty()) {
        return std::string();
    }
    return sha256Hex(strProjectId + "\x1f" + strOp + "\x1f" + strAction + "\x1f" + strResource +
                     "\x1f" + strKey);
}

/**
 * @brief 幂等指纹仍覆盖完整请求正文，并把作用域一并纳入，防止同正文跨目标重放。
 */
std::string lineageScopedIdemFingerprint(const std::string &strProjectId,
                                         const std::string &strOp, const std::string &strAction,
                                         const std::string &strResource, const Json &jsRequest) {
    return sha256Hex(canonicalJson(Json{{"project_id", strProjectId},
                                        {"op", strOp},
                                        {"action", strAction},
                                        {"resource", strResource},
                                        {"request", jsRequest}}));
}

// ---- CV47 Phase A report Blob gate（replicated marker） ----

/** @brief gate marker 键；与 lineage_report_blob 的读取端一致。 */
inline constexpr char kReportBlobGateKey[] = "feature/report_blob_gate";

struct ReportBlobGateState {
    bool m_bPresent = false;
    bool m_bEnabled = false;
    uint64_t m_u64Schema = 0;
    int64_t m_i64ActivatedAtMs = 0;
    std::string m_strActivationId;
    std::string m_strFingerprint;
    std::string m_strRaw;
};

/**
 * @brief 严格读取 gate：缺键=absent；损坏/半写入=失败关闭。
 *
 * 这个读取只用于 apply/route 的只读门控与激活 CAS；在读查询路径绝不写 marker。
 */
bool readReportBlobGateState(MetaState &meta, ReportBlobGateState &state,
                             std::string &strError) {
    state = ReportBlobGateState();
    strError.clear();
    std::optional<std::string> optRaw;
    try {
        optRaw = meta.getGeneric(MetaState::cfMeta(), kReportBlobGateKey);
    } catch (const std::exception &) {
        strError = "report_blob_gate_read_failed";
        return false;
    }
    if (!optRaw.has_value()) {
        return true;
    }
    state.m_bPresent = true;
    state.m_strRaw = *optRaw;
    try {
        const Json js = parseJsonStrict(*optRaw, "report_blob_gate");
        if (!js.is_object() || !js.contains("schema") || !js["schema"].is_number_unsigned() ||
            !js.contains("enabled") || !js["enabled"].is_boolean() ||
            !js.contains("activated_at_ms") || !js["activated_at_ms"].is_number_integer()) {
            strError = "report_blob_gate_corrupt";
            return false;
        }
        state.m_u64Schema = js["schema"].get<uint64_t>();
        state.m_bEnabled = js["enabled"].get<bool>();
        state.m_i64ActivatedAtMs = js["activated_at_ms"].get<int64_t>();
        if (state.m_u64Schema != 1 || state.m_i64ActivatedAtMs < 0) {
            strError = "report_blob_gate_corrupt";
            return false;
        }
        if (js.contains("activation_id")) {
            if (!js["activation_id"].is_string()) {
                strError = "report_blob_gate_corrupt";
                return false;
            }
            state.m_strActivationId = js["activation_id"].get<std::string>();
        }
        if (js.contains("fingerprint")) {
            if (!js["fingerprint"].is_string()) {
                strError = "report_blob_gate_corrupt";
                return false;
            }
            state.m_strFingerprint = js["fingerprint"].get<std::string>();
        }
        if (!state.m_bEnabled || !isLowerHexText(state.m_strActivationId, 32) ||
            !isLowerHexText(state.m_strFingerprint, 64)) {
            strError = "report_blob_gate_corrupt";
            return false;
        }
        return true;
    } catch (const std::exception &) {
        strError = "report_blob_gate_corrupt";
        return false;
    }
}

std::string encodeReportBlobGateMarker(int64_t i64ActivatedAtMs,
                                       const std::string &strActivationId,
                                       const std::string &strFingerprint) {
    return dumpJson({{"schema", 1},
                     {"enabled", true},
                     {"activated_at_ms", i64ActivatedAtMs},
                     {"activation_id", strActivationId},
                     {"fingerprint", strFingerprint}});
}

/** @brief 与 lineage_report_blob 保持同一写暂停集合（含自动 Placement 的 PLANNING）。 */
bool isReportBlobPausedPlacementState(const std::string &strState) {
    return strState == "PLANNING" || strState == "RUNNING" || strState == "RETIRING";
}

/** @brief CV47 plan-only 状态到 apply 错误码/HTTP 语义的唯一映射。 */
struct ReportBlobError {
    const char *m_szCode = "lineage_report_blob_internal";
    int m_nStatus = 500;
};

ReportBlobError reportBlobErrorFor(lineage_report_blob::BlobStatus eStatus) {
    using BlobStatus = lineage_report_blob::BlobStatus;
    switch (eStatus) {
        case BlobStatus::kOk:
        case BlobStatus::kReplayExisting:
        case BlobStatus::kAlreadyReceived:
            return {"", 200};
        case BlobStatus::kAlreadyPurged:
            return {"lineage_query_purged", 410};
        case BlobStatus::kGateDisabled:
            return {"lineage_report_blob_gate_disabled", 409};
        case BlobStatus::kPlacementPaused:
            return {"reservation_stale", 503};
        case BlobStatus::kPlacementFenceConflict:
        case BlobStatus::kStageConflict:
        case BlobStatus::kStageMissing:
        case BlobStatus::kStageFenceMissing:
        case BlobStatus::kStageIndexMissing:
        case BlobStatus::kChunkRecordConflict:
        case BlobStatus::kChunkNotCommitted:
        case BlobStatus::kOwnerConflict:
        case BlobStatus::kRevisionConflict:
            return {"lineage_stage_conflict", 409};
        case BlobStatus::kIdempotencyConflict:
            return {"idempotency_conflict", 409};
        case BlobStatus::kQuotaExceeded:
            return {"lineage_quota_exceeded", 429};
        case BlobStatus::kInsufficientStorage:
            return {"insufficient_storage", 507};
        case BlobStatus::kUnauthorized:
            return {"forbidden", 403};
        case BlobStatus::kStageCorrupt:
        case BlobStatus::kStageIndexCorrupt:
        case BlobStatus::kQuotaCorrupt:
            return {"lineage_report_blob_corrupt", 503};
        case BlobStatus::kInvalidRequest:
            return {"invalid_request", 422};
        case BlobStatus::kStorageFailure:
            return {"database_unavailable", 503};
        default:
            return {"lineage_report_blob_internal", 500};
    }
}

bool readReportBlobStringArray(const Json &js, const char *szField, std::size_t nMaxItems,
                               std::size_t nMaxBytes, std::vector<std::string> &vOut,
                               std::string &strError) {
    vOut.clear();
    const auto iter = js.find(szField);
    if (iter == js.end() || !iter->is_array() || iter->empty() ||
        iter->size() > nMaxItems) {
        strError = std::string(szField) + "_invalid";
        return false;
    }
    for (const Json &jsItem : *iter) {
        if (!jsItem.is_string()) {
            strError = std::string(szField) + "_invalid";
            return false;
        }
        const std::string strItem = jsItem.get<std::string>();
        if (strItem.empty() || strItem.size() > nMaxBytes) {
            strError = std::string(szField) + "_invalid";
            return false;
        }
        vOut.push_back(strItem);
    }
    return true;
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
    // cv45 激活只认权威 admin 租户/键/指纹，必须绕过通用 lineage_idempotency 包装：
    // 否则伪造/重放的第二个命名空间可在严格激活回执之前返回无关响应。
    if (strOp == cmd::kLineageAtomicOutboxActivateV1) {
        return applyLineageCommandInner(jsCmd);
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
    // 命令版本决定同一 op 的解释语义：11/24 = 历史语义，26 = 状态一致性整改语义
    // （一致批内视图、实际逐项回执、公开 revision + 私有 epoch 双 CAS、同批复核排空）。
    const uint64_t u64CommandVersion = commandVersionOf(jsCmd);
    const bool bStateConsistent =
        u64CommandVersion >= cmd::kStateConsistencyCommandVersion;
    // cv24/cv26 分页/回收/复核的崩溃重放幂等：engine_apply 注入实际 apply 索引。
    const uint64_t u64ApplyIndex = jsCmd.value("apply_index", uint64_t{0});
    lineage::LineageStore store(*m_meta);
    if (strOp == cmd::kLineageProjectionV1) {
        // CV46 投影命令族：selector/job/retirement 的 CAS 与同批写都在 handler 内完成。
        // 503（selector/任务损坏、读失败、批写失败）按既有可重试落盘失败协议返回，
        // 不推进 lastApplied；409 是确定性 CAS/身份冲突，按业务结果返回。
        const lineage_projection::LineageProjectionApplyResult applied =
            lineage_projection::applyLineageProjectionCommand(*m_meta, u64ApplyIndex, jsCmd);
        if (applied.m_nStatus == 200) {
            return applyResult(true, std::string(), std::string(), applied.m_jsBody);
        }
        if (applied.m_nStatus == 503) {
            return applyStorageFailureResult(applied.m_strMessage.empty()
                                                 ? "血缘投影命令不可用"
                                                 : applied.m_strMessage);
        }
        return applyResult(false, applied.m_strErrorCode, applied.m_strMessage,
                           Json::object());
    }
    // 报告 Blob 的 placement 复核：route 冻结 epoch/state/PG/目标集，apply 必须逐项与
    // 当前复制的 placement 状态相等。epoch 0 是 fresh cluster 的真实默认值，允许通过；
    // 任何 pause 状态都拒绝（与现有 chunk 写入门控同义）。
    const auto verifyReportBlobPlacement =
        [this](const std::string &strBlobId, uint64_t u64Epoch, const std::string &strState,
               uint64_t u64PgId, const std::vector<std::string> &vTargets,
               std::string &strReason) -> bool {
        Json jsPlacement;
        try {
            jsPlacement = placementState();
        } catch (const std::exception &) {
            strReason = "placement_state_read_failed";
            return false;
        }
        const std::string strCurrentState = jsPlacement.value("state", "IDLE");
        if (isReportBlobPausedPlacementState(strCurrentState)) {
            strReason = "placement_write_paused";
            return false;
        }
        if (jsPlacement.value("epoch", uint64_t{0}) != u64Epoch || strCurrentState != strState) {
            strReason = "placement_epoch_changed";
            return false;
        }
        if (m_placement == nullptr) {
            strReason = "placement_unavailable";
            return false;
        }
        const uint32_t u32Pg = m_placement->pgForObject(strBlobId);
        if (static_cast<uint64_t>(u32Pg) != u64PgId) {
            strReason = "placement_pg_changed";
            return false;
        }
        std::vector<std::string> vExpected =
            m_placement->groupForPg(u32Pg).m_vReplicaNodes;
        std::vector<std::string> vActual = vTargets;
        std::sort(vExpected.begin(), vExpected.end());
        std::sort(vActual.begin(), vActual.end());
        if (vExpected != vActual) {
            strReason = "placement_targets_changed";
            return false;
        }
        return true;
    };
    if (strOp == cmd::kLineageReportBlobGateActivateV1) {
        if (u64CommandVersion != cmd::kLineageReportBlobCommandVersion) {
            return applyResult(false, "invalid_request",
                               "lineage_report_blob_gate_activate_v1 只接受精确 cv47",
                               Json::object());
        }
        try {
            const std::string strExpectedMode = stringOrEmpty(jsCmd, "expected_mode");
            const std::string strExpectedValue = stringOrEmpty(jsCmd, "expected_value");
            const std::string strActivationId = stringOrEmpty(jsCmd, "activation_id");
            const std::string strFingerprint =
                stringOrEmpty(jsCmd, "activation_fingerprint");
            const std::string strIdemTenant = stringOrEmpty(jsCmd, "idempotency_tenant");
            const std::string strIdemKey = stringOrEmpty(jsCmd, "idempotency_key");
            if ((strExpectedMode != "absent" && strExpectedMode != "exact") ||
                (strExpectedMode == "exact" && strExpectedValue.empty()) ||
                !isLowerHexText(strActivationId, 32) ||
                !isLowerHexText(strFingerprint, 64) || strIdemTenant.empty() ||
                strIdemKey.empty() || strIdemTenant.size() > 128 ||
                strIdemKey.size() > 128) {
                return applyResult(false, "invalid_request",
                                   "report Blob gate 激活字段非法", Json::object());
            }
            const int64_t i64NowMs = jsCmd.value("now_ms", int64_t{0});
            if (i64NowMs <= 0) {
                return applyResult(false, "invalid_request",
                                   "report Blob gate 激活缺少 now_ms", Json::object());
            }
            // 严格回执：同键同指纹回放；异指纹冲突；损坏失败关闭。
            const auto optReceipt =
                m_meta->getIdempotencyRecord(strIdemTenant, strIdemKey);
            if (optReceipt.has_value()) {
                if (optReceipt->value("fingerprint", std::string()) != strFingerprint) {
                    return applyResult(false, "idempotency_conflict",
                                       "同一幂等键的请求内容不同", Json::object());
                }
                const auto iterResponse = optReceipt->find("response");
                if (iterResponse == optReceipt->end() || !iterResponse->is_object()) {
                    return applyStorageFailureResult("report Blob gate 回执损坏");
                }
                Json jsReplay = *iterResponse;
                jsReplay["replayed"] = true;
                return applyResult(true, std::string(), std::string(), jsReplay);
            }
            ReportBlobGateState gate;
            std::string strGateError;
            if (!readReportBlobGateState(*m_meta, gate, strGateError)) {
                return applyStorageFailureResult(strGateError);
            }
            const Json jsGate = {{"schema", 1},
                                 {"enabled", true},
                                 {"activated_at_ms", i64NowMs},
                                 {"activation_id", strActivationId},
                                 {"fingerprint", strFingerprint}};
            if (gate.m_bPresent) {
                if (gate.m_strActivationId == strActivationId &&
                    gate.m_strFingerprint == strFingerprint) {
                    const Json jsStoredGate = {{"schema", 1},
                                               {"enabled", true},
                                               {"activated_at_ms", gate.m_i64ActivatedAtMs},
                                               {"activation_id", gate.m_strActivationId},
                                               {"fingerprint", gate.m_strFingerprint}};
                    return applyResult(true, std::string(), std::string(),
                                       Json{{"gate", jsStoredGate},
                                            {"activated_at_ms", gate.m_i64ActivatedAtMs},
                                            {"replayed", true}});
                }
                return applyResult(false, "lineage_report_blob_gate_conflict",
                                   "report Blob gate 已用其它激活身份启用",
                                   Json{{"current_activation_id", gate.m_strActivationId}});
            }
            if (strExpectedMode == "exact") {
                // absent 状态下 exact CAS 必然冲突；不猜测旧值。
                return applyResult(false, "lineage_report_blob_gate_conflict",
                                   "report Blob gate 期望值不存在", Json::object());
            }
            const Json jsResponse = {{"gate", jsGate},
                                     {"activated_at_ms", i64NowMs},
                                     {"replayed", false}};
            std::vector<MetaState::RawWrite> vWrites;
            vWrites.push_back(MetaState::rawPut(
                MetaState::cfMeta(), kReportBlobGateKey,
                encodeReportBlobGateMarker(i64NowMs, strActivationId, strFingerprint)));
            vWrites.push_back(MetaState::rawPut(
                MetaState::cfIdempotency(), keyIdempotency(strIdemTenant, strIdemKey),
                dumpJson({{"status", 200},
                          {"response", jsResponse},
                          {"fingerprint", strFingerprint},
                          {"created_at_ms", i64NowMs},
                          {"tenant", strIdemTenant},
                          {"key", strIdemKey}})));
            if (!m_meta->applyBatch(vWrites)) {
                return applyStorageFailureResult("report Blob gate 激活落盘失败");
            }
            return applyResult(true, std::string(), std::string(), jsResponse);
        } catch (const std::exception &) {
            return applyResult(false, "invalid_request",
                               "report Blob gate 激活命令形状非法", Json::object());
        }
    }
    if (strOp == cmd::kLineageReportBlobRetireGateActivateV1) {
        if (u64CommandVersion != cmd::kLineageReportBlobCommandVersion) {
            return applyResult(false, "invalid_request",
                               "lineage_report_blob_retire_gate_activate_v1 只接受精确 cv47",
                               Json::object());
        }
        try {
            const std::string strExpectedMode = stringOrEmpty(jsCmd, "expected_mode");
            const std::string strExpectedValue = stringOrEmpty(jsCmd, "expected_value");
            const std::string strActivationId = stringOrEmpty(jsCmd, "activation_id");
            const std::string strFingerprint =
                stringOrEmpty(jsCmd, "activation_fingerprint");
            const std::string strIdemTenant = stringOrEmpty(jsCmd, "idempotency_tenant");
            const std::string strIdemKey = stringOrEmpty(jsCmd, "idempotency_key");
            if ((strExpectedMode != "absent" && strExpectedMode != "exact") ||
                (strExpectedMode == "exact" && strExpectedValue.empty()) ||
                !isLowerHexText(strActivationId, 32) ||
                !isLowerHexText(strFingerprint, 64) || strIdemTenant.empty() ||
                strIdemKey.empty() || strIdemTenant.size() > 128 ||
                strIdemKey.size() > 128) {
                return applyResult(false, "invalid_request",
                                   "report Blob retire gate 激活字段非法", Json::object());
            }
            const int64_t i64NowMs = jsCmd.value("now_ms", int64_t{0});
            if (i64NowMs <= 0) {
                return applyResult(false, "invalid_request",
                                   "report Blob retire gate 激活缺少 now_ms", Json::object());
            }
            const auto optReceipt =
                m_meta->getIdempotencyRecord(strIdemTenant, strIdemKey);
            if (optReceipt.has_value()) {
                if (optReceipt->value("fingerprint", std::string()) != strFingerprint) {
                    return applyResult(false, "idempotency_conflict",
                                       "同一幂等键的请求内容不同", Json::object());
                }
                const auto iterResponse = optReceipt->find("response");
                if (iterResponse == optReceipt->end() || !iterResponse->is_object()) {
                    return applyStorageFailureResult("report Blob retire gate 回执损坏");
                }
                Json jsReplay = *iterResponse;
                jsReplay["replayed"] = true;
                return applyResult(true, std::string(), std::string(), jsReplay);
            }
            ReportBlobGateState phaseAGate;
            std::string strPhaseAError;
            if (!readReportBlobGateState(*m_meta, phaseAGate, strPhaseAError)) {
                return applyStorageFailureResult(strPhaseAError);
            }
            if (!phaseAGate.m_bEnabled) {
                return applyResult(false, "lineage_report_blob_gate_disabled",
                                   "Phase A report_blob_gate 未启用", Json::object());
            }
            if (!m_meta->chunkGcV2Enabled()) {
                return applyResult(false, "invalid_state",
                                   "chunk_gc_v2 未启用，Phase B 不可启用", Json::object());
            }
            lineage_report_retire::RetireGateState gate;
            std::string strGateError;
            if (!lineage_report_retire::readReportBlobRetireGateState(
                    *m_meta, gate, strGateError)) {
                return applyStorageFailureResult(strGateError);
            }
            const Json jsGate = {{"schema", 1},
                                 {"enabled", true},
                                 {"activated_at_ms", i64NowMs},
                                 {"activation_id", strActivationId},
                                 {"fingerprint", strFingerprint}};
            if (gate.m_bPresent) {
                if (gate.m_strActivationId == strActivationId &&
                    gate.m_strFingerprint == strFingerprint) {
                    const Json jsStored = {{"schema", 1},
                                           {"enabled", true},
                                           {"activated_at_ms", gate.m_i64ActivatedAtMs},
                                           {"activation_id", gate.m_strActivationId},
                                           {"fingerprint", gate.m_strFingerprint}};
                    return applyResult(true, std::string(), std::string(),
                                       Json{{"gate", jsStored},
                                            {"activated_at_ms", gate.m_i64ActivatedAtMs},
                                            {"replayed", true}});
                }
                return applyResult(false, "lineage_report_blob_retire_gate_conflict",
                                   "report Blob retire gate 已用其它激活身份启用",
                                   Json{{"current_activation_id", gate.m_strActivationId}});
            }
            if (strExpectedMode == "exact") {
                return applyResult(false, "lineage_report_blob_retire_gate_conflict",
                                   "report Blob retire gate 期望值不存在", Json::object());
            }
            const Json jsResponse = {{"gate", jsGate},
                                     {"activated_at_ms", i64NowMs},
                                     {"replayed", false}};
            std::vector<MetaState::RawWrite> vWrites;
            vWrites.push_back(MetaState::rawPut(
                MetaState::cfMeta(),
                lineage_report_retire::kReportBlobRetireGateFeatureKey,
                lineage_report_retire::encodeReportBlobRetireGateMarker(
                    i64NowMs, strActivationId, strFingerprint)));
            vWrites.push_back(MetaState::rawPut(
                MetaState::cfIdempotency(), keyIdempotency(strIdemTenant, strIdemKey),
                dumpJson({{"status", 200},
                          {"response", jsResponse},
                          {"fingerprint", strFingerprint},
                          {"created_at_ms", i64NowMs},
                          {"tenant", strIdemTenant},
                          {"key", strIdemKey}})));
            if (!m_meta->applyBatch(vWrites)) {
                return applyStorageFailureResult("report Blob retire gate 激活落盘失败");
            }
            return applyResult(true, std::string(), std::string(), jsResponse);
        } catch (const std::exception &) {
            return applyResult(false, "invalid_request",
                               "report Blob retire gate 激活命令形状非法", Json::object());
        }
    }
    if (strOp == cmd::kLineageReportBlobStageV1 ||
        strOp == cmd::kLineageReportBlobChunkCommitV1 ||
        strOp == cmd::kLineageReportBlobPublishV1 ||
        strOp == cmd::kLineageReportBlobPurgeV1) {
        if (u64CommandVersion != cmd::kLineageReportBlobCommandVersion) {
            return applyResult(false, "invalid_request",
                               "CV47 report Blob 命令只接受精确 cv47", Json::object());
        }
        try {
            const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
            if (!isLowerHexText(strProjectId, 32)) {
                return applyResult(false, "invalid_request", "project_id 非法",
                                   Json::object());
            }
            // CV47 PUBLISH/PURGE 会改变可见集合/配额；必须与 legacy cv11/24 一样在
            // 首次配额校正进行中拒绝（503 lineage_quota_reconciling），且先于任何
            // 幂等回放/业务写。只作用于本 CV47 分支，不改变历史日志语义。
            const auto reportBlobQuotaGuard =
                [&](const std::string &strAction) -> std::string {
                Json jsMarker;
                bool bPresent = false;
                bool bInProgress = false;
                bool bMarkerReadFailed = false;
                std::string strMarkerError;
                if (!readQuotaReconcileMarker(*m_meta, strProjectId, jsMarker, bPresent,
                                              bInProgress, strMarkerError, &bMarkerReadFailed)) {
                    if (bMarkerReadFailed) {
                        return applyStorageFailureResult(strMarkerError);
                    }
                    return applyResult(false, "lineage_quota_corrupt", strMarkerError,
                                       Json::object());
                }
                if (bInProgress) {
                    return applyResult(false, "lineage_quota_reconciling",
                                       "报告配额校正进行中，拒绝" + strAction,
                                       Json::object());
                }
                return std::string();
            };
            if (strOp == cmd::kLineageReportBlobPublishV1 ||
                strOp == cmd::kLineageReportBlobPurgeV1) {
                if (const std::string strGuard =
                        reportBlobQuotaGuard(strOp == cmd::kLineageReportBlobPublishV1
                                                 ? "发布"
                                                 : "清理");
                    !strGuard.empty()) {
                    return strGuard;
                }
            }
            if (strOp == cmd::kLineageReportBlobPurgeV1) {
                lineage_report_blob::PurgeRequest request;
                request.m_strProjectId = strProjectId;
                request.m_strQueryId = stringOrEmpty(jsCmd, "query_id");
                request.m_u64ExpectedRevision =
                    jsCmd.value("expected_revision", uint64_t{0});
                request.m_strPurgedAt = stringOrEmpty(jsCmd, "purged_at");
                request.m_strReason = stringOrEmpty(jsCmd, "reason");
                request.m_u64ApplyIndex = u64ApplyIndex;
                request.m_idempotency.m_strTenant =
                    stringOrEmpty(jsCmd, "idempotency_tenant");
                request.m_idempotency.m_strKey =
                    stringOrEmpty(jsCmd, "idempotency_key");
                request.m_idempotency.m_strFingerprint =
                    stringOrEmpty(jsCmd, "idempotency_fingerprint");
                request.m_idempotency.m_u64Status = 200;
                request.m_idempotency.m_i64CreatedAtMs =
                    jsCmd.value("idempotency_created_at_ms", int64_t{0});
                request.m_auth = {strProjectId, true};
                const lineage_report_blob::PurgeOutcome outcome =
                    lineage_report_blob::planPurgeLogical(*m_meta, request);
                if (outcome.m_eStatus == lineage_report_blob::BlobStatus::kOk) {
                    if (!m_meta->applyBatch(outcome.m_vWrites)) {
                        return applyStorageFailureResult("报告逻辑清理落盘失败");
                    }
                    return applyResult(true, std::string(), std::string(),
                                       outcome.m_jsTombstone);
                }
                if (outcome.m_eStatus == lineage_report_blob::BlobStatus::kNotFound) {
                    return applyResult(false, "not_found", "报告不存在", Json::object());
                }
                if (outcome.m_eStatus ==
                    lineage_report_blob::BlobStatus::kRevisionConflict) {
                    return applyResult(false, "lineage_revision_conflict",
                                       "报告 revision 已变化",
                                       Json{{"current_revision",
                                             outcome.m_u64CurrentRevision}});
                }
                if (outcome.m_eStatus ==
                    lineage_report_blob::BlobStatus::kStorageFailure) {
                    return applyStorageFailureResult(outcome.m_strReason);
                }
                const ReportBlobError err = reportBlobErrorFor(outcome.m_eStatus);
                return applyResult(false, err.m_szCode, outcome.m_strReason,
                                   Json::object());
            }

            lineage_report_blob::PlacementFence fence;
            fence.m_u64Epoch = jsCmd.value("placement_epoch", uint64_t{0});
            fence.m_strState = stringOrEmpty(jsCmd, "placement_state");
            std::string strTargetError;
            if (!readReportBlobStringArray(
                    jsCmd, "target_replicas",
                    lineage_report_ownership::kMaxReplicasPerBlock,
                    lineage_report_ownership::kMaxReplicaIdBytes, fence.m_vFrozenTargets,
                    strTargetError)) {
                return applyResult(false, "invalid_request", strTargetError,
                                   Json::object());
            }
            const std::string strBlobId = stringOrEmpty(jsCmd, "blob_id");
            const uint64_t u64PgId = jsCmd.value("pg_id", uint64_t{0});
            std::string strPlacementReason;
            if (!verifyReportBlobPlacement(strBlobId, fence.m_u64Epoch, fence.m_strState,
                                           u64PgId, fence.m_vFrozenTargets,
                                           strPlacementReason)) {
                return applyResult(false, "reservation_stale", strPlacementReason,
                                   Json::object());
            }

            if (strOp == cmd::kLineageReportBlobStageV1) {
                lineage_report_blob::StageRequest request;
                request.m_identity.m_strProjectId = strProjectId;
                request.m_identity.m_strQueryId = stringOrEmpty(jsCmd, "query_id");
                request.m_identity.m_strReportSha256 =
                    stringOrEmpty(jsCmd, "report_sha256");
                request.m_identity.m_strBlobId = strBlobId;
                request.m_identity.m_u64SizeBytes =
                    jsCmd.value("size_bytes", uint64_t{0});
                request.m_identity.m_u64Generation =
                    jsCmd.value("stage_generation", uint64_t{0});
                request.m_block.m_u32Index = 0;
                request.m_block.m_strChunkId = stringOrEmpty(jsCmd, "chunk_id");
                request.m_block.m_u64Length = jsCmd.value("chunk_length", uint64_t{0});
                request.m_block.m_u64Reservation = 0;
                request.m_block.m_vTargetReplicas = fence.m_vFrozenTargets;
                request.m_fence = fence;
                request.m_u64PgId = u64PgId;
                request.m_u64ApplyIndex = u64ApplyIndex;
                request.m_strObservedAt = stringOrEmpty(jsCmd, "observed_at");
                request.m_u64AsOfRegistrationSeq =
                    jsCmd.value("as_of_registration_seq", uint64_t{0});
                request.m_bReadProjectReports = true;
                request.m_idempotency.m_strTenant =
                    stringOrEmpty(jsCmd, "idempotency_tenant");
                request.m_idempotency.m_strKey =
                    stringOrEmpty(jsCmd, "idempotency_key");
                request.m_idempotency.m_strFingerprint =
                    stringOrEmpty(jsCmd, "idempotency_fingerprint");
                request.m_idempotency.m_u64Status = 200;
                request.m_idempotency.m_i64CreatedAtMs =
                    jsCmd.value("idempotency_created_at_ms", int64_t{0});
                request.m_auth = {strProjectId, true};
                const lineage_report_blob::StageOutcome outcome =
                    lineage_report_blob::planStage(*m_meta, request);
                if (outcome.m_eStatus == lineage_report_blob::BlobStatus::kOk ||
                    outcome.m_eStatus ==
                        lineage_report_blob::BlobStatus::kReplayExisting ||
                    outcome.m_eStatus ==
                        lineage_report_blob::BlobStatus::kAlreadyReceived) {
                    // 新 scoped key 绑定既有 stage/report 时，planStage 会携带唯一的
                    // 幂等回执写；必须与本次成功同批落盘，不能只返回无写成功。
                    if (!outcome.m_vWrites.empty() &&
                        !m_meta->applyBatch(outcome.m_vWrites)) {
                        return applyStorageFailureResult("报告 STAGE 落盘失败");
                    }
                    return applyResult(true, std::string(), std::string(),
                                       outcome.m_jsResponse);
                }
                if (outcome.m_eStatus ==
                    lineage_report_blob::BlobStatus::kStorageFailure) {
                    return applyStorageFailureResult(outcome.m_strReason);
                }
                const ReportBlobError err = reportBlobErrorFor(outcome.m_eStatus);
                return applyResult(false, err.m_szCode, outcome.m_strReason,
                                   Json::object());
            }

            if (strOp == cmd::kLineageReportBlobChunkCommitV1) {
                lineage_report_blob::ChunkCommitRequest request;
                request.m_strProjectId = strProjectId;
                request.m_strBlobId = strBlobId;
                request.m_strChunkId = stringOrEmpty(jsCmd, "chunk_id");
                request.m_u64Length = jsCmd.value("chunk_length", uint64_t{0});
                request.m_u64Reservation = jsCmd.value("chunk_generation", uint64_t{0});
                request.m_u64PgId = u64PgId;
                request.m_i64CreatedAtMs = jsCmd.value("created_at_ms", int64_t{0});
                request.m_fence = fence;
                request.m_auth = {strProjectId, true};
                std::string strReplicaError;
                if (!readReportBlobStringArray(
                        jsCmd, "durable_replicas",
                        lineage_report_ownership::kMaxReplicasPerBlock,
                        lineage_report_ownership::kMaxReplicaIdBytes,
                        request.m_vDurableReplicas, strReplicaError)) {
                    return applyResult(false, "invalid_request", strReplicaError,
                                       Json::object());
                }
                const auto iterProofs = jsCmd.find("replica_proofs");
                if (iterProofs != jsCmd.end()) {
                    if (!iterProofs->is_array() ||
                        iterProofs->size() != request.m_vDurableReplicas.size()) {
                        return applyResult(false, "invalid_request",
                                           "replica_proofs 数量/形状非法",
                                           Json::object());
                    }
                    for (const Json &jsProof : *iterProofs) {
                        if (!jsProof.is_object()) {
                            return applyResult(false, "invalid_request",
                                               "replica_proofs 项必须是对象",
                                               Json::object());
                        }
                        lineage_report_blob::ReplicaProof proof;
                        proof.m_strNodeId = stringOrEmpty(jsProof, "node_id");
                        proof.m_strChunkId = stringOrEmpty(jsProof, "chunk_id");
                        proof.m_u64Generation =
                            jsProof.value("generation", uint64_t{0});
                        proof.m_u64Length = jsProof.value("length", uint64_t{0});
                        proof.m_bDurable = jsProof.value("durable", false);
                        proof.m_bFreshCreationProven =
                            jsProof.value("fresh_creation_proven", false);
                        proof.m_bObservedUnderPhysicalLock =
                            jsProof.value("observed_under_physical_lock", false);
                        proof.m_bNoExistingFileOrTagBeforeCreate =
                            jsProof.value("no_existing_file_or_tag_before_create", false);
                        proof.m_bFreshCreate = jsProof.value("fresh_create", false);
                        proof.m_bBytesVerified =
                            jsProof.value("bytes_verified", false);
                        request.m_vReplicaProofs.push_back(std::move(proof));
                    }
                }
                const lineage_report_blob::ChunkCommitOutcome outcome =
                    lineage_report_blob::planChunkCommit(*m_meta, request);
                if (outcome.m_eStatus == lineage_report_blob::BlobStatus::kOk) {
                    if (!m_meta->applyBatch(outcome.m_vWrites)) {
                        return applyStorageFailureResult("报告 chunk 登记落盘失败");
                    }
                    return applyResult(true, std::string(), std::string(),
                                       Json{{"chunk_id", request.m_strChunkId},
                                            {"generation", request.m_u64Reservation},
                                            {"durable_replicas",
                                             outcome.m_vCommittedReplicas},
                                            {"committed", true}});
                }
                if (outcome.m_eStatus ==
                    lineage_report_blob::BlobStatus::kReplayExisting) {
                    return applyResult(true, std::string(), std::string(),
                                       Json{{"chunk_id", request.m_strChunkId},
                                            {"generation", request.m_u64Reservation},
                                            {"durable_replicas",
                                             outcome.m_vCommittedReplicas},
                                            {"committed", true},
                                            {"replayed", true}});
                }
                if (outcome.m_eStatus ==
                    lineage_report_blob::BlobStatus::kStorageFailure) {
                    return applyStorageFailureResult(outcome.m_strReason);
                }
                const ReportBlobError err = reportBlobErrorFor(outcome.m_eStatus);
                return applyResult(false, err.m_szCode, outcome.m_strReason,
                                   Json::object());
            }

            // PUBLISH
            lineage_report_blob::PublishRequest request;
            request.m_publish.m_identity.m_strProjectId = strProjectId;
            request.m_publish.m_identity.m_strQueryId =
                stringOrEmpty(jsCmd, "query_id");
            request.m_publish.m_identity.m_strReportSha256 =
                stringOrEmpty(jsCmd, "report_sha256");
            request.m_publish.m_identity.m_strBlobId = strBlobId;
            request.m_publish.m_identity.m_u64SizeBytes =
                jsCmd.value("size_bytes", uint64_t{0});
            request.m_publish.m_identity.m_u64Generation =
                jsCmd.value("stage_generation", uint64_t{0});
            request.m_publish.m_fileEvidence.m_block.m_u32Index = 0;
            request.m_publish.m_fileEvidence.m_block.m_strChunkId =
                stringOrEmpty(jsCmd, "chunk_id");
            request.m_publish.m_fileEvidence.m_block.m_u64Length =
                jsCmd.value("chunk_length", uint64_t{0});
            request.m_publish.m_fileEvidence.m_block.m_u64Reservation =
                jsCmd.value("chunk_generation", uint64_t{0});
            request.m_publish.m_fileEvidence.m_block.m_vTargetReplicas =
                fence.m_vFrozenTargets;
            std::string strReplicaError;
            if (!readReportBlobStringArray(
                    jsCmd, "durable_replicas",
                    lineage_report_ownership::kMaxReplicasPerBlock,
                    lineage_report_ownership::kMaxReplicaIdBytes,
                    request.m_publish.m_fileEvidence.m_vDurablyVerifiedReplicas,
                    strReplicaError)) {
                return applyResult(false, "invalid_request", strReplicaError,
                                   Json::object());
            }
            const auto iterHeader = jsCmd.find("header");
            if (iterHeader == jsCmd.end() || !iterHeader->is_object()) {
                return applyResult(false, "invalid_request", "PUBLISH 缺少 header",
                                   Json::object());
            }
            request.m_publish.m_jsHeader = *iterHeader;
            request.m_publish.m_strObservedAt = stringOrEmpty(jsCmd, "observed_at");
            request.m_publish.m_u64ApplyIndex = u64ApplyIndex;
            request.m_publish.m_i64CreatedAtMs =
                jsCmd.value("created_at_ms", int64_t{0});
            request.m_publish.m_idempotency.m_strTenant =
                stringOrEmpty(jsCmd, "idempotency_tenant");
            request.m_publish.m_idempotency.m_strKey =
                stringOrEmpty(jsCmd, "idempotency_key");
            request.m_publish.m_idempotency.m_strFingerprint =
                stringOrEmpty(jsCmd, "idempotency_fingerprint");
            request.m_publish.m_idempotency.m_u64Status = 200;
            request.m_publish.m_idempotency.m_i64CreatedAtMs =
                jsCmd.value("idempotency_created_at_ms", int64_t{0});
            request.m_fence = fence;
            request.m_auth = {strProjectId, true};
            const lineage_report_blob::PublishOutcome outcome =
                lineage_report_blob::planPublish(*m_meta, request);
            if (outcome.m_eStatus == lineage_report_blob::BlobStatus::kOk) {
                if (!m_meta->applyBatch(outcome.m_vWrites)) {
                    return applyStorageFailureResult("报告 PUBLISH 落盘失败");
                }
                return applyResult(true, std::string(), std::string(),
                                   outcome.m_jsReceipt);
            }
            if (outcome.m_eStatus == lineage_report_blob::BlobStatus::kReplayExisting ||
                outcome.m_eStatus ==
                    lineage_report_blob::BlobStatus::kAlreadyReceived) {
                return applyResult(true, std::string(), std::string(),
                                   outcome.m_jsReceipt);
            }
            if (outcome.m_eStatus ==
                lineage_report_blob::BlobStatus::kStorageFailure) {
                return applyStorageFailureResult(outcome.m_strReason);
            }
            const ReportBlobError err = reportBlobErrorFor(outcome.m_eStatus);
            return applyResult(false, err.m_szCode, outcome.m_strReason, Json::object());
        } catch (const std::exception &) {
            return applyResult(false, "invalid_request",
                               "CV47 report Blob 命令形状非法", Json::object());
        }
    }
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
    if (strOp == cmd::kLineageAtomicOutboxActivateV1) {
        // cv45 固定激活命令：独立 op + 精确 45 + 必须 atomic_outbox=true。
        // apply 内不读时钟；marker、幂等回执与（由 applyBatch 追加的）命令版本水位同批落盘。
        if (u64CommandVersion != cmd::kAtomicOutboxCommandVersion) {
            return applyResult(false, "invalid_request",
                               "lineage_atomic_outbox_activate_v1 只接受精确 cv45",
                               Json::object());
        }
        const auto iterEnabled = jsCmd.find("enabled");
        const auto iterRevision = jsCmd.find("expected_revision");
        const auto iterAtomic = jsCmd.find("atomic_outbox");
        if (iterEnabled == jsCmd.end() || !iterEnabled->is_boolean() ||
            iterRevision == jsCmd.end() || !iterRevision->is_number_unsigned() ||
            iterAtomic == jsCmd.end() || !iterAtomic->is_boolean() ||
            !iterAtomic->get<bool>()) {
            return applyResult(false, "invalid_request",
                               "lineage_atomic_outbox_activate_v1 字段缺失或 atomic_outbox 非 true",
                               Json::object());
        }
        const bool bEnabled = iterEnabled->get<bool>();
        const uint64_t u64ExpectedRevision = iterRevision->get<uint64_t>();
        const std::string strIdemTenant = stringOrEmpty(jsCmd, "idempotency_tenant");
        const std::string strIdemKey = stringOrEmpty(jsCmd, "idempotency_key");
        const std::string strIdemFp = stringOrEmpty(jsCmd, "idempotency_fingerprint");
        // 激活必须在复制状态里自带完整幂等身份：gateway 的 Idempotency-Key 只约束 HTTP
        // 入口，不能证明本命令到达 apply 时仍可写回执。缺失即拒绝，绝不写 marker+水位。
        if (strIdemTenant.empty() || strIdemKey.empty() || strIdemFp.empty()) {
            return applyResult(false, "invalid_request",
                               "原子 outbox 激活必须携带幂等租户/键/指纹", Json::object());
        }
        // 回执必须用共享严格解码器检查：JSON 畸形/字段类型异常/status≠200/response
        // 形状非法都是 storage_failure，不能退化成"无回执"后重新激活；只有存在且格式
        // 合法的精确回执才回放原 revision/body。
        lineage::AtomicOutboxReceipt receipt;
        std::string strReceiptError;
        const lineage::AtomicOutboxReceiptStatus eReceipt =
            lineage::readAtomicOutboxReceipt(*m_meta, strIdemTenant, strIdemKey,
                                             strIdemFp, u64ExpectedRevision, bEnabled,
                                             receipt, strReceiptError);
        if (eReceipt == lineage::AtomicOutboxReceiptStatus::kCorrupt) {
            return applyStorageFailureResult(strReceiptError);
        }
        if (eReceipt == lineage::AtomicOutboxReceiptStatus::kIdentityMismatch) {
            return applyResult(false, "idempotency_conflict",
                               "同一幂等键的请求内容不同", Json::object());
        }
        if (eReceipt == lineage::AtomicOutboxReceiptStatus::kOk) {
            lineage::AtomicOutboxGateState gate;
            std::string strGateError;
            if (!lineage::readAtomicOutboxGate(*m_meta, gate, strGateError) ||
                !gate.m_bMarker) {
                return applyStorageFailureResult(
                    "原子 outbox 激活回执存在但标记缺失或损坏");
            }
            return applyResult(true, std::string(), std::string(), receipt.m_jsResponse);
        }
        // kAbsent：真实首次激活。
        // 激活前必须严格读取当前记录：缺键=revision 0/disabled/marker=false；损坏失败关闭；
        // marker=true 但水位 <45 自相矛盾（激活与水位本应同批）也失败关闭。
        lineage::AtomicOutboxGateState gate;
        std::string strGateError;
        if (!lineage::readAtomicOutboxGate(*m_meta, gate, strGateError)) {
            return applyStorageFailureResult(strGateError);
        }
        std::vector<MetaState::RawWrite> vWrites;
        lineage::FeatureState stateOut;
        std::string strBuildError;
        if (!store.buildFeatureWrite(bEnabled, true, u64ExpectedRevision, vWrites, stateOut,
                                     strBuildError)) {
            // buildFeatureWrite 已在追加任何写之前完成严格读取与 CAS；失败时读取权威
            // revision 仅用于确定性响应，不写状态。区分缺键（revision 0）与真实读取/
            // 损坏失败，后者绝不能伪装成 revision_conflict。
            lineage::FeatureState current;
            std::string strCurrentError;
            const lineage::FeatureReadStatus eCurrent =
                store.readFeatureStrict(current, strCurrentError);
            if (eCurrent == lineage::FeatureReadStatus::kCorrupt) {
                return applyStorageFailureResult(strCurrentError);
            }
            return applyResult(false, "lineage_revision_conflict",
                               "功能开关已被其他请求修改，请刷新后重试",
                               Json{{"current_revision", current.m_u64Revision}});
        }
        const Json jsResponse = {{"enabled", stateOut.m_bEnabled},
                                 {"revision", stateOut.m_u64Revision},
                                 {"atomic_outbox", true}};
        // 回执与 marker 必须同批；身份已在入口校验，因此这里无条件追加。
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfIdempotency(), keyIdempotency(strIdemTenant, strIdemKey),
            dumpJson({{"status", 200},
                      {"response", jsResponse},
                      {"fingerprint", strIdemFp},
                      {"created_at_ms", jsCmd.value("now_ms", int64_t{0})},
                      {"tenant", strIdemTenant},
                      {"key", strIdemKey}})));
        // 唯一一次合法激活批次：marker/receipt 已就绪后才允许把 pending 抬到 45，
        // applyBatch 随即将水位与业务键同批持久化。此前的业务拒绝不会推进水位。
        m_meta->beginApplyCommand(cmd::kAtomicOutboxCommandVersion);
        if (!m_meta->applyBatch(vWrites)) {
            return applyStorageFailureResult("原子 outbox 激活落盘失败");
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
        if (!store.ingestFacts(
                strProjectId, vFacts, stringOrEmpty(jsCmd, "created_at"), outcome, strError,
                bStateConsistent ? lineage::IngestSemantics::kConsistent
                                 : lineage::IngestSemantics::kLegacy)) {
            if (strError == "血缘批次落盘失败" || strError == "登记序号读取失败") {
                return applyStorageFailureResult(strError);
            }
            return applyResult(false, "invalid_request", strError, Json::object());
        }
        // cv11 历史语义：批次登记后用一次独立的 best-effort 复核排空（两次写、可能漏项）。
        // cv26：不在登记成功之后另做一次会改变状态的写；待复核项由维护扫描
        //       `lineage_review_drain`（cv26，携带实际 apply 索引）在同批结清。
        size_t nReviewed = 0;
        if (!bStateConsistent) {
            std::string strReviewError;
            (void)store.processReviewQueue(strProjectId, stringOrEmpty(jsCmd, "created_at"),
                                           nReviewed, strReviewError);
        }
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
        const uint64_t u64Revision = jsTask.value("revision", uint64_t{0});
        // cv26：同一裁决内分别 CAS 用户可见 revision 与内部 import_meta.epoch。入口按
        // import_meta 取真值 epoch（公开 task 已剔除 epoch），不再默认 0。
        // 幂等回执在更外层、授权之后先行命中：同一请求+key 重放不会走到这里的 revision
        // 复查（revision 已随首次成功推进）。
        if (bStateConsistent) {
            const auto iterRevision = jsCmd.find("expected_revision");
            if (iterRevision == jsCmd.end() || !iterRevision->is_number_unsigned()) {
                return applyResult(false, "invalid_request",
                                   "导入任务动作缺少 expected_revision", Json::object());
            }
            if (iterRevision->get<uint64_t>() != u64Revision) {
                return applyResult(false, "lineage_revision_conflict",
                                   "导入任务 revision 已变化",
                                   Json{{"current_revision", u64Revision}});
            }
        }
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
            if (!bStateConsistent) {
                // 历史 cv11：retry 自身消耗一次 attempt（保留原字节语义）。
                jsTask["attempt"] = u64Attempt + 1;
            }
            // cv26：attempt 只由实际 claim 消耗一次；retry 只重排队并推进 epoch，
            // 让旧执行者被围栏，不预扣重试次数。
            jsTask["processed"] = 0;
            jsTask["initial_counts"] = emptyCounts();
            jsTask["current_counts"] = emptyCounts();
            jsTask["completed_at"] = nullptr;
            jsTask["last_error_code"] = nullptr;
        }
        jsTask["revision"] = u64Revision + 1;
        Json jsQuota = readQuota(*m_meta, strProjectId);
        const uint64_t u64Active = jsQuota.value("active_imports", uint64_t{0});
        if (strAction == "cancel") {
            jsQuota["active_imports"] = u64Active > 0 ? u64Active - 1 : 0;
        } else {
            // retry 让终结时释放的活动名额重新占用；attempt 是否预扣与配额无关。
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
        return applyResult(true, std::string(), std::string(), publicImportTask(jsTask));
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
        if (strAction == "fail" && bStateConsistent) {
            // cv26 执行入口的失败终结：revision 取 apply 读到的权威任务 +1，epoch 已按
            // import_meta 校验；任务、内部 meta、配额同批提交。旧 cv11 fail 载荷仍由下面
            // 的历史分支逐字重放，两者不互相解释。
            if (jsCurrent.value("state", "") != "RUNNING") {
                return applyResult(false, "lineage_invalid_state", "任务不在运行状态",
                                   Json{{"current_state", jsCurrent.value("state", "")}});
            }
            if (!optMetaCur.has_value()) {
                return applyResult(false, "not_found", "导入任务内部状态不存在",
                                   Json::object());
            }
            Json jsFailed = jsCurrent;
            jsFailed["state"] = "FAILED";
            jsFailed["revision"] = jsCurrent.value("revision", uint64_t{0}) + 1;
            jsFailed["attempt"] = jsCurrent.value("attempt", uint64_t{0});
            jsFailed["completed_at"] = jsTask.value("completed_at", Json());
            jsFailed["last_error_code"] = jsTask.value("last_error_code", Json());
            Json jsMetaFailed = *optMetaCur;
            jsMetaFailed["lease_until_ms"] = 0;
            jsMetaFailed["state"] = "FAILED";
            Json jsQuotaFailed = readQuota(*m_meta, strProjectId);
            const uint64_t u64ActiveFailed =
                jsQuotaFailed.value("active_imports", uint64_t{0});
            jsQuotaFailed["active_imports"] =
                u64ActiveFailed > 0 ? u64ActiveFailed - 1 : 0;
            if (!m_meta->putGenericBatch(
                    metastate_detail::kCfMeta,
                    {{importKey(strProjectId, strImportId),
                      dumpJson(publicImportTask(jsFailed))},
                     {importMetaKey(strProjectId, strImportId), dumpJson(jsMetaFailed)},
                     {quotaKey(strProjectId), dumpJson(jsQuotaFailed)}})) {
                return applyStorageFailureResult("导入失败状态落盘失败");
            }
            return applyResult(true, std::string(), std::string(),
                               publicImportTask(jsFailed));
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
        if (bStateConsistent) {
            // cv26 finish：用 ingress ordinal → projected record 映射，在事实/实体/边结算
            // 之后按 **实际** 逐项裁决生成 import_item、任务计数与终态，并与任务、内部
            // meta、配额同批提交。不接受 worker 在物化阶段预判的状态。
            const auto iterRecords = jsCmd.find("records");
            const auto iterItems = jsCmd.find("items");
            if (iterRecords == jsCmd.end() || !iterRecords->is_array() ||
                iterItems == jsCmd.end() || !iterItems->is_array()) {
                return applyResult(false, "invalid_request", "导入结果字段缺失", Json::object());
            }
            if (jsCurrent.value("state", "") != "RUNNING") {
                return applyResult(false, "lineage_invalid_state", "任务不在运行状态",
                                   Json{{"current_state", jsCurrent.value("state", "")}});
            }
            if (!optMetaCur.has_value()) {
                return applyResult(false, "not_found", "导入任务内部状态不存在",
                                   Json::object());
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
            struct IngressItem {
                uint64_t m_u64Ordinal = 0;
                int64_t m_i64RecordIndex = -1;
                std::string m_strStatus;
                Json m_jsReason = nullptr;
                std::string m_strRecordType;
                std::string m_strRecordId;
            };
            // 每条 vRecords 必须有且只有一条 import_item 指向它；反向，-1 只表示
            // materializer 真正产生的“无事实终态”（invalid/unsupported）。missing、
            // 重复、越界、unsigned 溢出和“假 accepted(-1)”都在任何落盘前拒绝。
            std::vector<size_t> vRecordMapped(vRecords.size(), 0);
            std::vector<IngressItem> vIngress;
            vIngress.reserve(iterItems->size());
            std::set<uint64_t> setOrdinals;
            for (const Json &jsItem : *iterItems) {
                if (!jsItem.is_object()) {
                    return applyResult(false, "invalid_request", "导入项形状非法",
                                       Json::object());
                }
                const auto iterOrdinal = jsItem.find("index_ordinal");
                if (iterOrdinal == jsItem.end() || !iterOrdinal->is_number_unsigned()) {
                    return applyResult(false, "invalid_request", "导入项缺少 index_ordinal",
                                       Json::object());
                }
                IngressItem item;
                item.m_u64Ordinal = iterOrdinal->get<uint64_t>();
                if (!setOrdinals.insert(item.m_u64Ordinal).second) {
                    return applyResult(false, "invalid_request", "导入项 ordinal 重复",
                                       Json::object());
                }
                const auto iterStatus = jsItem.find("status");
                if (iterStatus == jsItem.end() || !iterStatus->is_string()) {
                    return applyResult(false, "invalid_request", "导入项缺少 status",
                                       Json::object());
                }
                item.m_strStatus = iterStatus->get<std::string>();
                const auto iterRecordIndex = jsItem.find("record_index");
                if (iterRecordIndex == jsItem.end()) {
                    return applyResult(false, "invalid_request", "导入项缺少 record_index",
                                       Json::object());
                }
                if (iterRecordIndex->is_number_unsigned()) {
                    const uint64_t u64Index = iterRecordIndex->get<uint64_t>();
                    if (u64Index >
                        static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
                        return applyResult(false, "invalid_request",
                                           "导入项 record_index 溢出", Json::object());
                    }
                    item.m_i64RecordIndex = static_cast<int64_t>(u64Index);
                } else if (iterRecordIndex->is_number_integer()) {
                    item.m_i64RecordIndex = iterRecordIndex->get<int64_t>();
                } else {
                    return applyResult(false, "invalid_request",
                                       "导入项 record_index 类型非法", Json::object());
                }
                if (item.m_i64RecordIndex < -1) {
                    return applyResult(false, "invalid_request",
                                       "导入项 record_index 非法", Json::object());
                }
                if (item.m_i64RecordIndex >= 0) {
                    const size_t nRecord = static_cast<size_t>(item.m_i64RecordIndex);
                    if (nRecord >= vRecords.size()) {
                        return applyResult(false, "invalid_request",
                                           "导入项 record_index 越界", Json::object());
                    }
                    ++vRecordMapped[nRecord];
                } else if (item.m_strStatus != "invalid" &&
                           item.m_strStatus != "unsupported") {
                    // materializer 只为解析/校验阶段已判终态、没有投影记录的项写 -1。
                    return applyResult(false, "invalid_request",
                                       "未映射导入项只能是无事实终态", Json::object());
                }
                if (const auto iterReason = jsItem.find("reason_code");
                    iterReason != jsItem.end() && !iterReason->is_null() &&
                    !iterReason->is_string()) {
                    return applyResult(false, "invalid_request",
                                       "导入项 reason_code 类型非法", Json::object());
                }
                item.m_jsReason = jsItem.value("reason_code", Json());
                if (const auto iterType = jsItem.find("record_type");
                    iterType != jsItem.end()) {
                    if (!iterType->is_string()) {
                        return applyResult(false, "invalid_request",
                                           "导入项 record_type 类型非法", Json::object());
                    }
                    item.m_strRecordType = iterType->get<std::string>();
                }
                if (const auto iterId = jsItem.find("record_id"); iterId != jsItem.end()) {
                    if (!iterId->is_string()) {
                        return applyResult(false, "invalid_request",
                                           "导入项 record_id 类型非法", Json::object());
                    }
                    item.m_strRecordId = iterId->get<std::string>();
                }
                vIngress.push_back(std::move(item));
            }
            for (size_t nRecord = 0; nRecord < vRecordMapped.size(); ++nRecord) {
                if (vRecordMapped[nRecord] != 1) {
                    return applyResult(false, "invalid_request",
                                       "投影记录缺少或重复映射", Json::object());
                }
            }
            const Json jsTaskPredicted = jsCmd.value("task", Json::object());
            const std::string strReceivedAt =
                jsTaskPredicted.value("completed_at", std::string());
            Json jsResponseTask = Json::object();
            const lineage::LineageWritePlan plan = [&](const lineage::IngestOutcome &result,
                                                       std::vector<MetaState::RawWrite> &vExtras,
                                                       std::string &strPlanError) {
                if (result.m_vStatuses.size() != vRecords.size()) {
                    strPlanError = "导入逐项裁决数量与记录不一致";
                    return false;
                }
                Json jsCounts = emptyCounts();
                for (const char *pszBucket :
                     {"accepted", "already_received", "pending_reference", "invalid", "conflict",
                      "unsupported", "canceled"}) {
                    jsCounts[pszBucket] = uint64_t{0};
                }
                for (const IngressItem &item : vIngress) {
                    std::string strStatus =
                        item.m_strStatus.empty() ? "invalid" : item.m_strStatus;
                    Json jsReason = item.m_jsReason;
                    std::string strRecordType = item.m_strRecordType;
                    std::string strRecordId = item.m_strRecordId;
                    std::string strSha;
                    std::string strEvidence;
                    if (item.m_i64RecordIndex >= 0) {
                        const size_t nRecord = static_cast<size_t>(item.m_i64RecordIndex);
                        const lineage::ProjectedRecord &record = vRecords[nRecord];
                        strStatus = result.m_vStatuses[nRecord];
                        strRecordType = record.m_strRecordType;
                        strRecordId = record.m_strRecordId;
                        strSha = recordShaOf(record);
                        strEvidence = lineage::evidenceId(
                            strProjectId, record.m_strProducerComponent, record.m_strRecordId,
                            strSha);
                        // 逐项终态本身即"已决/未决"的权威说明：等待父引用、异摘要冲突
                        // 都必须给出固定 reason_code，不能沿用物化阶段的可空预判。
                        if (strStatus == "pending_reference") {
                            jsReason = "REFERENCE_MISSING";
                        } else if (strStatus == "conflict") {
                            jsReason = "IMMUTABLE_CONFLICT";
                        } else if (strStatus == "invalid") {
                            // 带 record_index 的 invalid 来自更正链校验（环/跨主体/伪造）；
                            // 缺字段等整批错误在 ingest 前已拒绝。
                            jsReason = jsReason.is_null() ? Json("INVALID_CORRECTION")
                                                          : jsReason;
                        } else {
                            jsReason = nullptr;
                        }
                    }
                    bumpCount(jsCounts, strStatus);
                    Json jsItemOut = {
                        {"import_id", strImportId},
                        {"index_ordinal", item.m_u64Ordinal},
                        {"record_type", strRecordType},
                        {"record_id", strRecordId},
                        {"initial_status", strStatus},
                        {"status", strStatus},
                        {"reason_code", jsReason},
                        {"record_sha256", strSha.empty() ? Json() : Json(strSha)},
                        {"evidence_id", strEvidence.empty() ? Json() : Json(strEvidence)},
                        {"registration_seq", nullptr},
                        {"revision", 1}};
                    vExtras.push_back(MetaState::rawPut(
                        MetaState::cfMeta(),
                        itemKey(strProjectId, strImportId, item.m_u64Ordinal),
                        dumpJson(jsItemOut)));
                }
                const bool bClean = jsCounts["invalid"].get<uint64_t>() == 0 &&
                                    jsCounts["unsupported"].get<uint64_t>() == 0 &&
                                    jsCounts["conflict"].get<uint64_t>() == 0 &&
                                    jsCounts["pending_reference"].get<uint64_t>() == 0;
                Json jsTaskDone = jsCurrent;
                jsTaskDone["state"] = bClean ? "SUCCEEDED" : "PARTIAL";
                jsTaskDone["processed"] = vIngress.size();
                jsTaskDone["total"] = vIngress.size();
                jsTaskDone["initial_counts"] = jsCounts;
                jsTaskDone["current_counts"] = jsCounts;
                // revision 以 apply 时读到的权威任务为基，不复用调用方的物化快照。
                jsTaskDone["revision"] = jsCurrent.value("revision", uint64_t{0}) + 1;
                jsTaskDone["completed_at"] =
                    jsTaskPredicted.value("completed_at", Json());
                jsTaskDone["last_error_code"] = nullptr;
                vExtras.push_back(MetaState::rawPut(
                    MetaState::cfMeta(), importKey(strProjectId, strImportId),
                    dumpJson(publicImportTask(jsTaskDone))));
                Json jsMetaDone = *optMetaCur;
                jsMetaDone["lease_until_ms"] = 0;
                jsMetaDone["state"] = jsTaskDone.value("state", "");
                vExtras.push_back(MetaState::rawPut(
                    MetaState::cfMeta(), importMetaKey(strProjectId, strImportId),
                    dumpJson(jsMetaDone)));
                Json jsQuotaDone = readQuota(*m_meta, strProjectId);
                const uint64_t u64ActiveDone =
                    jsQuotaDone.value("active_imports", uint64_t{0});
                jsQuotaDone["active_imports"] = u64ActiveDone > 0 ? u64ActiveDone - 1 : 0;
                vExtras.push_back(MetaState::rawPut(
                    MetaState::cfMeta(), quotaKey(strProjectId), dumpJson(jsQuotaDone)));
                jsResponseTask = publicImportTask(jsTaskDone);
                return true;
            };
            lineage::IngestOutcome outcome;
            std::string strIngestError;
            if (!store.ingestRecordsWithPlan(strProjectId, vRecords, strReceivedAt, {}, plan,
                                             outcome, strIngestError,
                                             lineage::IngestSemantics::kConsistent)) {
                if (strIngestError == "血缘批次落盘失败" ||
                    strIngestError == "登记序号读取失败" ||
                    strIngestError == "血缘写入计划拒绝") {
                    return applyStorageFailureResult(strIngestError);
                }
                return applyResult(false, "invalid_request", strIngestError, Json::object());
            }
            return applyResult(true, std::string(), std::string(), jsResponseTask);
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
        // 同一读快照覆盖登记水位、canonical 图与 selector；本命令的 canonical 边更新与
        // 投影镜像写入同一个 RocksDB 批次（与分页 EOF 无关）。
        MetaStateReadSnapshot stateSnapshot = m_meta->beginReadSnapshot();
        if (!stateSnapshot.valid()) {
            return applyStorageFailureResult("矛盾处理快照不可用");
        }
        uint64_t u64Seq = 0;
        if (!store.readRegistrationSeq(stateSnapshot, strProjectId, u64Seq)) {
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
        // CV46 selector 存在时，冲突决定的 canonical 边闭合必须与 selector/镜像来自同一
        // 快照，并且严格读取：扫描/解析失败可能在副本间产生不同可见区间，必须在写
        // RESOLVED/seq/边之前按可重试落盘失败中止。selector 缺失的历史日志保持原有的
        // best-effort 语义（扫描失败只跳过边闭合，仍写决定记录）。
        const lineage_projection::LineageProjectionSelectorRead decisionSelector =
            lineage_projection::readLineageProjectionSelector(stateSnapshot, strProjectId);
        if (decisionSelector.m_eStatus ==
                lineage_projection::LineageProjectionStatus::kMalformedRecord ||
            decisionSelector.m_eStatus ==
                lineage_projection::LineageProjectionStatus::kReadError) {
            return applyStorageFailureResult(
                decisionSelector.m_strMessage.empty()
                    ? "矛盾处理投影选择器损坏，拒绝写入"
                    : decisionSelector.m_strMessage);
        }
        const bool bProjectionStrict =
            decisionSelector.m_eStatus ==
            lineage_projection::LineageProjectionStatus::kOk;
        const bool bDecisionGraphScanned = store.scanGraph(
            stateSnapshot, strProjectId, vNodesForDecision, vEdgesForDecision);
        if (!bDecisionGraphScanned && bProjectionStrict) {
            return applyStorageFailureResult("矛盾处理 canonical 图扫描失败");
        }
        if (bDecisionGraphScanned) {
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
        std::vector<MetaState::RawWrite> vDecisionWrites;
        vDecisionWrites.push_back(MetaState::rawPut(
            metastate_detail::kCfMeta,
            store.conflictKey(strProjectId, strConflictId), dumpJson(jsConflict)));
        vDecisionWrites.push_back(MetaState::rawPut(
            metastate_detail::kCfMeta, lineage::LineageStore::seqKey(strProjectId),
            std::to_string(u64NextSeq)));
        for (const auto &pairEdge : mapEdgePuts) {
            vDecisionWrites.push_back(
                MetaState::rawPut(metastate_detail::kCfMeta, pairEdge.first, pairEdge.second));
        }
        std::string strMirrorError;
        if (!lineage_projection::appendLineageProjectionMirrorWrites(
                stateSnapshot, strProjectId, vDecisionWrites, strMirrorError)) {
            return applyStorageFailureResult(
                strMirrorError.empty() ? "矛盾处理投影镜像失败" : strMirrorError);
        }
        if (!m_meta->applyBatch(vDecisionWrites)) {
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
        const size_t nLimit = static_cast<size_t>(iterLimit->get<uint64_t>());
        size_t nProcessed = 0;
        std::string strReviewError;
        // cv26：只结清本批实际得到终态的项，事实/队列/进度同一 WriteBatch；携带本次
        // 实际 apply 索引时同一索引重放不翻页。cv11 历史日志仍走旧 best-effort 队列。
        const bool bDrained =
            bStateConsistent
                ? store.processReviewQueueConsistent(strProjectId, stringOrEmpty(jsCmd, "now"),
                                                     nLimit, u64ApplyIndex, nProcessed,
                                                     strReviewError)
                : store.processReviewQueue(strProjectId, stringOrEmpty(jsCmd, "now"), nProcessed,
                                           strReviewError);
        if (!bDrained) {
            if (strReviewError == "血缘批次落盘失败" || strReviewError == "登记序号读取失败" ||
                strReviewError == "待复核队列失效失败" ||
                strReviewError == "待复核队列读取失败" ||
                strReviewError == "血缘写入计划拒绝") {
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
        // CV46：严格 selector 是永久的复制围栏。selector 存在时旧 cv11 分阶段重建
        // 在写任何 canonical/staging 之前拒绝；selector 损坏/读失败按可重试落盘失败处理。
        {
            std::string strFenceError;
            const LineageProjectionFenceState eFence =
                lineageProjectionFenceState(*m_meta, strProjectId, strFenceError);
            if (eFence == LineageProjectionFenceState::kBlocked) {
                return applyResult(false, "lineage_projection_upgrade_required",
                                   strFenceError, Json::object());
            }
            if (eFence == LineageProjectionFenceState::kRetryable) {
                return applyStorageFailureResult(strFenceError);
            }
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
        {
            std::string strFenceError;
            const LineageProjectionFenceState eFence =
                lineageProjectionFenceState(*m_meta, strProjectId, strFenceError);
            if (eFence == LineageProjectionFenceState::kBlocked) {
                return applyResult(false, "lineage_projection_upgrade_required",
                                   strFenceError, Json::object());
            }
            if (eFence == LineageProjectionFenceState::kRetryable) {
                return applyStorageFailureResult(strFenceError);
            }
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
            bool bMarkerReadFailed = false;
            std::string strMarkerError;
            if (!readQuotaReconcileMarker(*m_meta, strProjectId, jsMarker, bPresent,
                                          bInProgress, strMarkerError, &bMarkerReadFailed)) {
                if (bMarkerReadFailed) {
                    return applyStorageFailureResult(strMarkerError);
                }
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
            bool bMarkerReadFailed = false;
            std::string strMarkerError;
            if (!readQuotaReconcileMarker(*m_meta, strProjectId, jsMarker, bPresent,
                                          bInProgress, strMarkerError, &bMarkerReadFailed)) {
                if (bMarkerReadFailed) {
                    return applyStorageFailureResult(strMarkerError);
                }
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
            bool bMarkerReadFailed = false;
            std::string strMarkerError;
            if (!readQuotaReconcileMarker(*m_meta, strProjectId, jsMarker, bMarkerPresent,
                                          bInProgress, strMarkerError, &bMarkerReadFailed)) {
                if (bMarkerReadFailed) {
                    return applyStorageFailureResult(strMarkerError);
                }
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
            // CV46：旧 cv24 staging 代回收同属旧 rebuild 族；selector 存在时必须拒绝，
            // 避免旧回收删除与投影切换无关的键或在已激活项目上制造半代。
            {
                std::string strFenceError;
                const LineageProjectionFenceState eFence =
                    lineageProjectionFenceState(*m_meta, strProjectId, strFenceError);
                if (eFence == LineageProjectionFenceState::kBlocked) {
                    return applyResult(false, "lineage_projection_upgrade_required",
                                       strFenceError, Json::object());
                }
                if (eFence == LineageProjectionFenceState::kRetryable) {
                    return applyStorageFailureResult(strFenceError);
                }
            }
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
    const auto fnApplyCv47Outcome = [](const auto &out) -> std::string {
        if (out.m_bStorageFailure) {
            return applyStorageFailureResult(
                out.m_strMessage.empty() ? "报告 Blob 存储状态更新失败" : out.m_strMessage);
        }
        return applyResult(out.m_bOk, out.m_strCode, out.m_strMessage, out.m_jsResponse);
    };
    if (strOp == cmd::kLineageReportBlobRetire) {
        return fnApplyCv47Outcome(
            lineage_report_retire::applyRetireCommand(*m_meta, jsCmd, u64ApplyIndex));
    }
    if (strOp == cmd::kLineageReportBlobRetireComplete) {
        return fnApplyCv47Outcome(
            lineage_report_retire::applyRetireCompletionCommand(*m_meta, jsCmd,
                                                                u64ApplyIndex));
    }
    if (strOp == cmd::kLineageReportBlobAdoptScan) {
        return fnApplyCv47Outcome(
            lineage_report_adoption::applyAdoptScanCommand(*m_meta, jsCmd,
                                                           u64ApplyIndex));
    }
    if (strOp == cmd::kLineageReportBlobRetireScan) {
        return fnApplyCv47Outcome(
            lineage_report_adoption::applyRetireScanCommand(*m_meta, jsCmd,
                                                            u64ApplyIndex));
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
    // 血缘登记受 cv26 一致视图整改影响：新写方显式 cv26，由 commit() 的全成员版本门控
    // 决定能否提交；不得静默回退到 cv11（那会重新引入批内看不到暂存的问题）。
    return translateLineageCommit(
        commitLineage(cmd::encodeLineageIngest(strProjectId, vFacts, nowRfc3339(),
                                               cmd::kStateConsistencyCommandVersion),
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
                  {"atomic_outbox", feature.m_bAtomicOutbox},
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
    // CV47 Phase A gate：只读严格读取；缺键/disabled 时下面完全走既有 cv11/24 行为。
    bool bReportBlobGateOk = true;
    const bool bReportBlobGate = lineage_report_blob::readReportBlobGate(*m_meta,
                                                                         &bReportBlobGateOk);
    if (!bReportBlobGateOk) {
        return lineageError(503, "database_unavailable", "report Blob gate 损坏");
    }
    bool bHasFrozenStageBinding = false;
    lineage_report_blob::StageRetryBinding frozenStageBinding;
    lineage_report_publish::PublishIdempotency stageIdempotency;
    if (bReportBlobGate) {
        if (strIdempotencyKey.empty()) {
            return lineageError(400, "invalid_request",
                                "report Blob gate 启用后 trace/impact 必须携带 Idempotency-Key");
        }
        // 冻结身份只用原始 scoped Idempotency-Key + 请求指纹；必须在任何 now/watermark
        // 重算之前完成命中判定，超时重试不得换 blob/query。
        stageIdempotency.m_strTenant = "lineage_report_blob";
        stageIdempotency.m_strKey = lineageScopedIdemKey(
            strProjectId, cmd::kLineageReportBlobStageV1, "stage", strDirection,
            strIdempotencyKey);
        stageIdempotency.m_strFingerprint = lineageScopedIdemFingerprint(
            strProjectId, cmd::kLineageReportBlobStageV1, "stage", strDirection, jsRequest);
        stageIdempotency.m_u64Status = 200;
        stageIdempotency.m_i64CreatedAtMs = 0;
        const lineage_report_blob::StageRetryLookupOutcome retry =
            lineage_report_blob::lookupStageRetry(*m_meta, strProjectId, stageIdempotency);
        if (retry.m_eStatus == lineage_report_blob::StageRetryLookupStatus::kAlreadyReceived) {
            EngineResult replay =
                lineageGetQuery(strProjectId, retry.m_binding.m_strQueryId, 0, "");
            if (replay.m_nStatus != 200) {
                return replay;
            }
            freezeQueryPostOverlay(replay.m_jsBody);
            return replay;
        }
        if (retry.m_eStatus == lineage_report_blob::StageRetryLookupStatus::kAlreadyPurged) {
            return lineageError(410, "lineage_query_purged", "报告已清理");
        }
        if (retry.m_eStatus == lineage_report_blob::StageRetryLookupStatus::kConflict) {
            return lineageError(409, "lineage_stage_conflict", retry.m_strReason);
        }
        if (retry.m_eStatus == lineage_report_blob::StageRetryLookupStatus::kStageMissing) {
            // 安全保留原绑定：绝不生成新 blob/query 覆盖缺失 stage。
            return lineageError(409, "lineage_stage_missing", retry.m_strReason);
        }
        if (retry.m_eStatus == lineage_report_blob::StageRetryLookupStatus::kStorageFailure) {
            return lineageError(503, "database_unavailable", retry.m_strReason);
        }
        if (retry.m_eStatus == lineage_report_blob::StageRetryLookupStatus::kReady) {
            bHasFrozenStageBinding = true;
            frozenStageBinding = retry.m_binding;
        }
    }
    // 单请求一致读：功能开关、登记水位、代次、图与规范事实都必须来自同一个 RocksDB
    // Snapshot，避免 ensureFreshRead 之后的并发 apply 把各次读取撕裂成不同时点。
    MetaStateReadSnapshot stateSnapshot = m_meta->beginReadSnapshot();
    if (!stateSnapshot.valid()) {
        return lineageError(503, "database_unavailable", "血缘元数据快照不可用");
    }
    lineage::LineageStore store(*m_meta);
    lineage::FeatureState feature;
    if (!store.readFeature(stateSnapshot, feature)) {
        return lineageError(503, "database_unavailable", "血缘功能状态读取失败");
    }
    if (!feature.m_bEnabled) {
        return lineageError(409, "lineage_disabled", "血缘功能未启用；历史报告仍可读取");
    }
    uint64_t u64CurrentSeq = 0;
    if (!store.readRegistrationSeq(stateSnapshot, strProjectId, u64CurrentSeq)) {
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
    if (bHasFrozenStageBinding) {
        // 重试必须使用 STAGE 冻结的 observed_at/as_of 重算；水位推进不得改变报告身份。
        u64AsOf = frozenStageBinding.m_u64AsOfRegistrationSeq;
    }
    const Json jsRoot = jsRequest["root"];
    const std::string strRootNode = lineage::nodeId(strProjectId, jsRoot);
    uint64_t u64ActiveGeneration = 1;
    std::string strGenerationValue;
    const MetaStateReadSnapshot::LookupStatus eGeneration =
        stateSnapshot.get(metastate_detail::kCfMeta,
                          "lineage/generation/" + encodeSegment(strProjectId),
                          strGenerationValue);
    if (eGeneration == MetaStateReadSnapshot::LookupStatus::kError) {
        return lineageError(503, "database_unavailable", "血缘代次读取失败");
    }
    if (eGeneration == MetaStateReadSnapshot::LookupStatus::kOk) {
        Json jsGeneration;
        try {
            jsGeneration = parseJsonStrict(strGenerationValue, "lineage generation");
        } catch (const std::exception &) {
            return lineageError(503, "database_unavailable", "血缘代次读取失败");
        }
        if (!jsGeneration.is_object()) {
            return lineageError(503, "database_unavailable", "血缘代次读取失败");
        }
        // 存在的代次记录必须携带正的 active；只有缺键才使用初始化默认代 1。
        // 用本地 checked 读取，避免 Json::value 在类型不符时抛异常或把 0/负值当成有效代。
        const auto iterActive = jsGeneration.find("active");
        uint64_t u64GenerationActive = 0;
        if (iterActive == jsGeneration.end() ||
            !readNonNegativeUint(*iterActive, u64GenerationActive) ||
            u64GenerationActive == 0) {
            return lineageError(503, "database_unavailable", "血缘代次读取失败");
        }
        u64ActiveGeneration = u64GenerationActive;
    }
    // CV46：selector、登记水位与投影行必须来自同一个快照。selector 缺失走 canonical
    // 历史路径；selector 存在但 active projection=0 仍读 canonical（首迁移未切换）；
    // 已切换则只读 active 投影代。损坏 selector 失败关闭且可重试。
    std::uint64_t u64CanonicalVisibleGeneration = u64ActiveGeneration;
    std::uint64_t u64ProjectionGeneration = 0;
    {
        const lineage_projection::LineageProjectionSelectorRead projectionSelector =
            lineage_projection::readLineageProjectionSelector(stateSnapshot, strProjectId);
        if (projectionSelector.m_eStatus ==
                lineage_projection::LineageProjectionStatus::kMalformedRecord ||
            projectionSelector.m_eStatus ==
                lineage_projection::LineageProjectionStatus::kReadError) {
            return lineageError(503, "database_unavailable",
                                projectionSelector.m_strMessage.empty()
                                    ? "投影选择器损坏，查询失败关闭"
                                    : projectionSelector.m_strMessage);
        }
        if (projectionSelector.m_eStatus ==
            lineage_projection::LineageProjectionStatus::kOk) {
            u64CanonicalVisibleGeneration =
                projectionSelector.m_selector.m_u64CanonicalVisibleGeneration;
            u64ProjectionGeneration =
                projectionSelector.m_selector.m_u64ActiveProjectionGeneration;
        }
    }
    std::vector<Json> vNodes;
    std::vector<Json> vEdges;
    const auto tpScanStart = std::chrono::steady_clock::now();
    if (u64ProjectionGeneration != 0) {
        if (!scanLineageProjectionRows(stateSnapshot, strProjectId, u64ProjectionGeneration,
                                       vNodes, vEdges, strError)) {
            return lineageError(503, "database_unavailable",
                                strError.empty() ? "血缘投影读取失败" : strError);
        }
    } else if (!store.scanGraph(stateSnapshot, strProjectId, vNodes, vEdges)) {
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
        if (jsNode.value("generation", uint64_t{1}) != u64CanonicalVisibleGeneration) {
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
        if (jsEdge.value("generation", uint64_t{1}) != u64CanonicalVisibleGeneration) {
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
        if (!store.listFacts(stateSnapshot, strProjectId, vFacts)) {
            return lineageError(503, "database_unavailable", "血缘事实读取失败");
        }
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
    // 数据读取结束：在任何配额校正提交、报告 Blob 写入或发布提案之前显式释放一致读句柄。
    // 配额预检与可用性 overlay 仍按各自契约读实时状态，不进入本快照。
    stateSnapshot = MetaStateReadSnapshot();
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
    const std::string strObservedAt =
        bHasFrozenStageBinding ? frozenStageBinding.m_strObservedAt : nowRfc3339();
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
    std::string strQueryId = sha256Hex(canonicalJson(jsReport)).substr(0, 32);
    if (bHasFrozenStageBinding && strQueryId != frozenStageBinding.m_strQueryId) {
        return lineageError(409, "lineage_stage_conflict",
                            "冻结 observed_at/as_of 重算得到不同 query_id");
    }
    jsReport["query_id"] = strQueryId;
    // 最终字节（含 query_id）才是 Blob/STAGE/hash/RPC 的实际输入。gate 启用时必须在这里
    // 再校验一次 16MiB；legacy 保持原有的 query_id 之前检查与命令行为不变。
    const std::string strReportBytes = dumpJson(jsReport);
    if (bReportBlobGate && strReportBytes.size() > kMaxReportBytes) {
        return lineageError(422, "lineage_byte_limit", "报告超过字节预算",
                            {{"max_report_bytes", kMaxReportBytes}});
    }
    // 报告正文走 Blob（§9.3/§13.1）：命令只带头部与引用，避免大正文进入 Raft。
    const std::string strReportSha = sha256Hex(canonicalJson(jsReport));
    std::string strReportBlobId;
    if (bHasFrozenStageBinding) {
        std::string strFrozenReason;
        if (!lineage_report_blob::verifyFrozenReportMatch(frozenStageBinding, strReportBytes,
                                                           &strFrozenReason)) {
            // 新旧字节不一致：安全保留旧 stage/hold，绝不换 blob 覆盖。
            return lineageError(409, "lineage_stage_conflict", strFrozenReason);
        }
        strReportBlobId = frozenStageBinding.m_strBlobId;
    } else {
        // gate 缺席时保持历史随机 blob id 与 cv11/24 行为逐字节不变；只有 Phase A 启用后
        // 才使用确定性 blob id 支持冻结重试。
        strReportBlobId = bReportBlobGate
                              ? lineage_report_blob::deriveBlobId(strProjectId, strQueryId,
                                                                  strReportSha)
                              : randomId();
    }
    Json jsHeader = jsReport;
    for (const char *pszCollection : {"nodes", "edges", "gaps", "impacts"}) {
        jsHeader.erase(pszCollection);
    }
    if (bReportBlobGate) {
        if (m_placement == nullptr) {
            return lineageError(503, "database_unavailable", "Placement 未就绪");
        }
        Json jsPlacement = placementState();
        const std::string strPlacementState = jsPlacement.value("state", "IDLE");
        if (isReportBlobPausedPlacementState(strPlacementState)) {
            return lineageError(503, "reservation_stale", "Placement 写暂停");
        }
        const uint64_t u64PlacementEpoch = jsPlacement.value("epoch", uint64_t{0});
        const uint32_t u32Pg = m_placement->pgForObject(strReportBlobId);
        const std::vector<std::string> vFrozenTargets =
            m_placement->groupForPg(u32Pg).m_vReplicaNodes;
        if (vFrozenTargets.empty()) {
            return lineageError(503, "database_unavailable", "Placement 目标集为空");
        }
        const std::string strChunkId = sha256Hex(strReportBytes);
        Json jsStage = {{"project_id", strProjectId},
                        {"query_id", strQueryId},
                        {"report_sha256", strReportSha},
                        {"blob_id", strReportBlobId},
                        {"size_bytes", static_cast<uint64_t>(strReportBytes.size())},
                        {"stage_generation",
                         bHasFrozenStageBinding ? frozenStageBinding.m_u64StageGeneration
                                                : uint64_t{0}},
                        {"observed_at", strObservedAt},
                        {"as_of_registration_seq", u64AsOf},
                        {"chunk_id", strChunkId},
                        {"chunk_length", static_cast<uint64_t>(strReportBytes.size())},
                        {"target_replicas", vFrozenTargets},
                        {"placement_epoch", u64PlacementEpoch},
                        {"placement_state", strPlacementState},
                        {"pg_id", static_cast<uint64_t>(u32Pg)},
                        {"idempotency_tenant", stageIdempotency.m_strTenant},
                        {"idempotency_key", stageIdempotency.m_strKey},
                        {"idempotency_fingerprint", stageIdempotency.m_strFingerprint}};
        const EngineResult staged = translateLineageCommit(
            commitLineage(cmd::encodeLineageReportBlobStage(jsStage), optAuth.value()),
            "报告 STAGE");
        if (staged.m_nStatus != 200) {
            return staged;
        }
        if (stringOrEmpty(staged.m_jsBody, "query_id") != strQueryId ||
            stringOrEmpty(staged.m_jsBody, "report_sha256") != strReportSha ||
            stringOrEmpty(staged.m_jsBody, "blob_id") != strReportBlobId) {
            return lineageError(409, "lineage_stage_conflict", "STAGE 回执身份不符");
        }
        if (!staged.m_jsBody.contains("chunk_id")) {
            // 竞争窗口内已有可见同摘要报告：不复活、不换 blob，直接返回既有报告。
            EngineResult replayPage = lineageGetQuery(strProjectId, strQueryId, 0, "");
            if (replayPage.m_nStatus != 200) {
                return replayPage;
            }
            freezeQueryPostOverlay(replayPage.m_jsBody);
            return replayPage;
        }
        const std::string strStagedChunkId = stringOrEmpty(staged.m_jsBody, "chunk_id");
        const uint64_t u64ChunkLength = staged.m_jsBody.value("chunk_length", uint64_t{0});
        const uint64_t u64ChunkGeneration =
            staged.m_jsBody.value("chunk_generation", uint64_t{0});
        if (strStagedChunkId != strChunkId ||
            u64ChunkLength != static_cast<uint64_t>(strReportBytes.size()) ||
            u64ChunkGeneration == 0) {
            return lineageError(409, "lineage_stage_conflict", "STAGE 块身份不符");
        }
        ReportBlobStageWriteRequest replicaRequest;
        replicaRequest.m_strProjectId = strProjectId;
        replicaRequest.m_strQueryId = strQueryId;
        replicaRequest.m_strBlobId = strReportBlobId;
        replicaRequest.m_u64StageGeneration =
            staged.m_jsBody.value("stage_generation", uint64_t{0});
        replicaRequest.m_strChunkId = strChunkId;
        replicaRequest.m_u64Generation = u64ChunkGeneration;
        replicaRequest.m_strRequestId =
            sha256Hex("lineage-report-blob-stage\x1f" + replicaRequest.m_strProjectId +
                      "\x1f" + replicaRequest.m_strBlobId + "\x1f" +
                      replicaRequest.m_strChunkId + "\x1f" +
                      std::to_string(replicaRequest.m_u64Generation))
                .substr(0, 32);
        replicaRequest.m_u64Length = u64ChunkLength;
        replicaRequest.m_strData = strReportBytes;
        replicaRequest.m_u64PlacementEpoch = u64PlacementEpoch;
        replicaRequest.m_strPlacementState = strPlacementState;
        replicaRequest.m_vFrozenTargets = vFrozenTargets;
        std::vector<std::string> vDurableReplicas;
        std::vector<lineage_report_blob::ReplicaProof> vReplicaProofs;
        bool bReusedCommittedChunk = false;
        // 已登记的 stage 可能在上次 attempt 已提交精确 chunk record（仅缺 PUBLISH）。
        // 重试直接复用该权威 receipt，不再对副本做未跟踪的写入；proof 位只能是 reused
        // （全部 fresh=false），Phase B 不得据此提升 gc eligibility。
        try {
            const std::optional<ChunkRecord> optCommitted = m_meta->getChunk(strChunkId);
            if (optCommitted.has_value()) {
                const ChunkRecord &committed = *optCommitted;
                bool bSubset = true;
                for (const std::string &strReplica : committed.m_vReplicaNodes) {
                    if (std::find(vFrozenTargets.begin(), vFrozenTargets.end(),
                                  strReplica) == vFrozenTargets.end()) {
                        bSubset = false;
                        break;
                    }
                }
                const std::size_t nQuorum = std::min<std::size_t>(
                    static_cast<std::size_t>(kMinDurableReplicas), vFrozenTargets.size());
                if (committed.m_strChunkId == strChunkId &&
                    committed.m_u64Length == u64ChunkLength &&
                    committed.m_strSha256 == strChunkId &&
                    committed.m_u64Generation == u64ChunkGeneration &&
                    committed.m_eState == ChunkState::kCommitted && bSubset &&
                    committed.m_vReplicaNodes.size() >= nQuorum) {
                    vDurableReplicas = committed.m_vReplicaNodes;
                    std::sort(vDurableReplicas.begin(), vDurableReplicas.end());
                    for (const std::string &strReplica : vDurableReplicas) {
                        lineage_report_blob::ReplicaProof proof;
                        proof.m_strNodeId = strReplica;
                        proof.m_strChunkId = strChunkId;
                        proof.m_u64Generation = u64ChunkGeneration;
                        proof.m_u64Length = u64ChunkLength;
                        proof.m_bDurable = true;
                        proof.m_bBytesVerified = true;
                        vReplicaProofs.push_back(std::move(proof));
                    }
                    bReusedCommittedChunk = true;
                }
            }
        } catch (const std::exception &) {
            // 读取失败不伪造 receipt：继续走正常副本写入/冲突路径。
        }
        if (!bReusedCommittedChunk) {
            std::string strReplicaReason;
            ReportBlobStageWriteStatus eReplicaStatus =
                ReportBlobStageWriteStatus::kUnavailable;
            if (!lineageWriteReportBlobStageReplicas(replicaRequest, vDurableReplicas,
                                                     vReplicaProofs, strReplicaReason,
                                                     eReplicaStatus)) {
                if (eReplicaStatus == ReportBlobStageWriteStatus::kInsufficientStorage) {
                    return lineageError(507, "insufficient_storage", strReplicaReason);
                }
                if (eReplicaStatus == ReportBlobStageWriteStatus::kConflict) {
                    return lineageError(409, "lineage_stage_conflict", strReplicaReason);
                }
                if (strReplicaReason == "placement_write_paused" ||
                    strReplicaReason == "placement_epoch_changed") {
                    return lineageError(503, "reservation_stale", strReplicaReason);
                }
                return lineageError(503, "database_unavailable", strReplicaReason);
            }
        }
        const std::string strPublishKey = lineageScopedIdemKey(
            strProjectId, cmd::kLineageReportBlobPublishV1, "publish", strDirection,
            strIdempotencyKey);
        const std::string strPublishFingerprint = lineageScopedIdemFingerprint(
            strProjectId, cmd::kLineageReportBlobPublishV1, "publish", strDirection, jsRequest);
        Json jsReplicaProofs = Json::array();
        for (const lineage_report_blob::ReplicaProof &proof : vReplicaProofs) {
            jsReplicaProofs.push_back(
                {{"node_id", proof.m_strNodeId},
                 {"chunk_id", proof.m_strChunkId},
                 {"generation", proof.m_u64Generation},
                 {"length", proof.m_u64Length},
                 {"durable", proof.m_bDurable},
                 {"fresh_creation_proven", proof.m_bFreshCreationProven},
                 {"observed_under_physical_lock", proof.m_bObservedUnderPhysicalLock},
                 {"no_existing_file_or_tag_before_create",
                  proof.m_bNoExistingFileOrTagBeforeCreate},
                 {"fresh_create", proof.m_bFreshCreate},
                 {"bytes_verified", proof.m_bBytesVerified}});
        }
        Json jsChunkCommit = {
            {"project_id", strProjectId},
            {"blob_id", strReportBlobId},
            {"chunk_id", strChunkId},
            {"chunk_length", u64ChunkLength},
            {"chunk_generation", u64ChunkGeneration},
            {"target_replicas", vFrozenTargets},
            {"placement_epoch", u64PlacementEpoch},
            {"placement_state", strPlacementState},
            {"pg_id", static_cast<uint64_t>(u32Pg)},
            {"created_at_ms", epochMsNow()},
            {"durable_replicas", vDurableReplicas},
            {"replica_proofs", jsReplicaProofs}};
        const EngineResult chunkCommitted = translateLineageCommit(
            commitLineage(cmd::encodeLineageReportBlobChunkCommit(jsChunkCommit),
                          optAuth.value()),
            "报告 chunk 登记");
        if (chunkCommitted.m_nStatus != 200) {
            return chunkCommitted;
        }
        // chunk-commit 的重放返回既有权威副本集；PUBLISH 的 file evidence 必须与该记录
        // 完全一致，不能拿本次新探测到的更大集合覆盖。
        std::vector<std::string> vPublishReplicas = vDurableReplicas;
        if (chunkCommitted.m_jsBody.contains("durable_replicas")) {
            std::string strCommittedError;
            if (!readReportBlobStringArray(
                    chunkCommitted.m_jsBody, "durable_replicas",
                    lineage_report_ownership::kMaxReplicasPerBlock,
                    lineage_report_ownership::kMaxReplicaIdBytes, vPublishReplicas,
                    strCommittedError)) {
                return lineageError(409, "lineage_stage_conflict", strCommittedError);
            }
        }
        Json jsPublish = {
            {"project_id", strProjectId},
            {"query_id", strQueryId},
            {"report_sha256", strReportSha},
            {"blob_id", strReportBlobId},
            {"size_bytes", static_cast<uint64_t>(strReportBytes.size())},
            {"stage_generation", replicaRequest.m_u64StageGeneration},
            {"chunk_id", strChunkId},
            {"chunk_length", u64ChunkLength},
            {"chunk_generation", u64ChunkGeneration},
            {"target_replicas", vFrozenTargets},
            {"placement_epoch", u64PlacementEpoch},
            {"placement_state", strPlacementState},
            {"pg_id", static_cast<uint64_t>(u32Pg)},
            {"observed_at", strObservedAt},
            {"header", jsHeader},
            {"created_at_ms", epochMsNow()},
            {"durable_replicas", vPublishReplicas},
            {"idempotency_tenant", "lineage_report_blob"},
            {"idempotency_key", strPublishKey},
            {"idempotency_fingerprint", strPublishFingerprint}};
        const EngineResult published = translateLineageCommit(
            commitLineage(cmd::encodeLineageReportBlobPublish(jsPublish), optAuth.value()),
            "报告发布");
        if (published.m_nStatus != 200) {
            return published;
        }
        Json jsPage;
        if (!buildPage(jsReport, strReportSha, kDefaultQueryLimit, std::string(), jsPage,
                       strError)) {
            return lineageError(500, "invalid_request", "报告分页失败");
        }
        freezeQueryPostOverlay(jsPage);
        return {200, jsPage};
    }
    const EngineResult storedBlob =
        writeObjectChunks(strProjectId, strReportBlobId, strReportSha, strReportBytes);
    if (storedBlob.m_nStatus != 200) {
        return storedBlob;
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
    bool bReportBlobGateOk = true;
    const bool bReportBlobGate = lineage_report_blob::readReportBlobGate(*m_meta,
                                                                         &bReportBlobGateOk);
    if (!bReportBlobGateOk) {
        return lineageError(503, "database_unavailable", "report Blob gate 损坏");
    }
    if (bReportBlobGate) {
        // CV47 逻辑 PURGE：墓碑、reports-1、typed owner PURGED 同批；不物理删除。
        const std::string strScopedIdemKey = lineageScopedIdemKey(
            strProjectId, cmd::kLineageReportBlobPurgeV1, "purge", strQueryId,
            strIdempotencyKey);
        const std::string strFingerprint = lineageScopedIdemFingerprint(
            strProjectId, cmd::kLineageReportBlobPurgeV1, "purge", strQueryId, jsRequest);
        Json jsPurge = {
            {"project_id", strProjectId},
            {"query_id", strQueryId},
            {"expected_revision", u64ExpectedRevision},
            {"purged_at", strPurgedAt},
            {"reason", strReason},
            {"idempotency_tenant", "lineage_report_blob"},
            {"idempotency_key", strScopedIdemKey},
            {"idempotency_fingerprint", strFingerprint},
            {"idempotency_created_at_ms", epochMsNow()}};
        return translateLineageCommit(
            commitLineage(cmd::encodeLineageReportBlobPurge(jsPurge), optAuth.value()),
            "血缘报告逻辑清理");
    }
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
    // 新执行入口统一 cv26：enqueue 与后续 claim/finish/fail 使用同一全成员版本门控。
    // 若集群仍有只支持 11/24/25 的成员，enqueue 在进入 Raft 前即被 cluster_version_too_old
    // 拒绝，不会出现"能入队/领取但无法 finish"的半升级窗口。
    const EngineResult enqueued = translateLineageCommit(
        commitLineage(cmd::encodeLineageImportState(
                          strProjectId, strImportId, "enqueue", jsQueuedTask, Json(), Json(), 1,
                          cmd::kStateConsistencyCommandVersion),
                      lineageInternalAuth(strProjectId)),
        "血缘导入入队");
    if (enqueued.m_nStatus == 200) {
        return {202, publicImportTask(jsQueuedTask)};
    }
    // 幂等重放：任务已存在时返回既有任务，不重复创建。import_id 由摘要派生，同 id
    // 即同 transfer 内容，不需要额外的异摘要分支。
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
    const auto optAuth =
        lineageUserAuth(strProjectId, strUserId, strSessionDigest, kLineageManagePermission);
    if (!optAuth.has_value()) {
        return lineageAuthRequired();
    }
    if (strAction != "cancel" && strAction != "retry") {
        return lineageError(400, "invalid_request", "未知任务动作");
    }
    const auto iterRevision = jsRequest.find("expected_revision");
    if (iterRevision == jsRequest.end() || !iterRevision->is_number_unsigned()) {
        return lineageError(400, "invalid_request", "导入任务动作缺少 expected_revision");
    }
    const uint64_t u64ExpectedRevision = iterRevision->get<uint64_t>();
    if (!ensureFreshRead()) {
        return lineageError(503, "database_unavailable", "元数据未跟上 Leader，请重试");
    }
    const auto optMeta = readMetaJson(*m_meta, importMetaKey(strProjectId, strImportId));
    if (!optMeta.has_value()) {
        return lineageError(404, "not_found", "导入任务不存在");
    }
    // 公开 task 已剔除 epoch；内部真值只在 import_meta。入口据此填 expected_epoch，
    // 不再默认 0（否则刚创建的可取消任务也会被 apply 判成 epoch 冲突）。
    const uint64_t u64Epoch = optMeta->value("epoch", uint64_t{0});
    const std::string strScopedKey = lineageScopedIdemKey(
        strProjectId, cmd::kLineageImportTransition, strAction, strImportId, strIdempotencyKey);
    const std::string strFingerprint = lineageScopedIdemFingerprint(
        strProjectId, cmd::kLineageImportTransition, strAction, strImportId, jsRequest);
    return translateLineageCommit(
        commitLineage(cmd::encodeLineageImportTransition(
                          strProjectId, strImportId, strAction, u64ExpectedRevision, u64Epoch,
                          strUserId, nowRfc3339()),
                      optAuth.value(), strScopedKey, strFingerprint),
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
    // 幂等按项目 + 冲突组 + 动作分域：不同冲突用同一个 Idempotency-Key 时不得互相回放。
    const std::string strScopedKey = lineageScopedIdemKey(
        strProjectId, cmd::kLineageConflictResolve, "resolve", strConflictId, strIdempotencyKey);
    const std::string strFingerprint = lineageScopedIdemFingerprint(
        strProjectId, cmd::kLineageConflictResolve, "resolve", strConflictId, jsRequest);
    return translateLineageCommit(
        commitLineage(cmd::encodeLineageConflictResolve(
            strProjectId, strConflictId, u64Expected, jsRequest["decision"].get<std::string>(),
            jsRequest.value("selected_record_sha256", Json()),
            jsRequest["reason"].get<std::string>(), strUserId, nowRfc3339()),
            optAuth.value(), strScopedKey, strFingerprint),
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
    const std::string strScopedKey = lineageScopedIdemKey(
        strProjectId, cmd::kLineageBackfillTask, "create", "available_history",
        strIdempotencyKey);
    const std::string strFingerprint = lineageScopedIdemFingerprint(
        strProjectId, cmd::kLineageBackfillTask, "create", "available_history", jsRequest);
    EngineResult saved = translateLineageCommit(
        commitLineage(cmd::encodeLineageBackfillTask(strProjectId, jsTask), optAuth.value(),
                      strScopedKey, strFingerprint),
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
    // cv45：atomic_outbox 可选；缺省/false 走旧 lineage_admin CAS，显式 true 才进入
    // 固定激活命令。false 只表达"本次不激活"，绝不用于清除既有单调标记。
    bool bAtomicOutboxRequest = false;
    if (jsRequest.contains("atomic_outbox")) {
        if (!jsRequest["atomic_outbox"].is_boolean()) {
            return lineageError(400, "invalid_request", "feature_write.atomic_outbox 必须是布尔");
        }
        bAtomicOutboxRequest = jsRequest["atomic_outbox"].get<bool>();
    }
    const bool bEnabled = jsRequest["enabled"].get<bool>();
    const uint64_t u64Expected = jsRequest["expected_revision"].is_number_unsigned()
                                     ? jsRequest["expected_revision"].get<uint64_t>()
                                     : static_cast<uint64_t>(
                                           jsRequest["expected_revision"].get<int64_t>());
    const int64_t i64NowMs = epochMsNow();
    const std::string strUpdatedAt = formatRfc3339(
        std::chrono::system_clock::time_point(std::chrono::milliseconds(i64NowMs)));
    // feature 是全局资源：仍按操作/资源分域，避免与其它管理命令共用 key 时串回执。
    const std::string strScopedKey = lineageScopedIdemKey(
        std::string(), cmd::kLineageAdmin, "set_feature", "feature", strIdempotencyKey);
    const std::string strFingerprint = lineageScopedIdemFingerprint(
        std::string(), cmd::kLineageAdmin, "set_feature", "feature", jsRequest);
    if (bAtomicOutboxRequest) {
        if (strIdempotencyKey.empty()) {
            return lineageError(400, "invalid_request",
                                "原子 outbox 激活必须携带 Idempotency-Key");
        }
        // 已激活后的精确重放优先使用严格持久化 marker + 已授权回执，不重复依赖 fresh
        // probes。marker=false 时仍必须走首次激活的同步探测；marker=true 但没有精确回执
        // （新的 CAS 请求）仍要求 fresh probes，成员不可用即返回 503，不写任何状态。
        lineage::AtomicOutboxGateState persistedGate;
        std::string strPersistedGateError;
        if (!lineage::readAtomicOutboxGate(*m_meta, persistedGate, strPersistedGateError)) {
            return lineageError(503, "database_unavailable", strPersistedGateError);
        }
        if (persistedGate.m_bMarker) {
            lineage::AtomicOutboxReceipt receipt;
            std::string strReceiptError;
            const lineage::AtomicOutboxReceiptStatus eReceipt =
                lineage::readAtomicOutboxReceipt(*m_meta, "admin", strScopedKey,
                                                 strFingerprint, u64Expected,
                                                 bEnabled, receipt, strReceiptError);
            if (eReceipt == lineage::AtomicOutboxReceiptStatus::kOk) {
                return {200, receipt.m_jsResponse};
            }
            if (eReceipt == lineage::AtomicOutboxReceiptStatus::kCorrupt) {
                return lineageError(503, "database_unavailable", strReceiptError);
            }
            if (eReceipt == lineage::AtomicOutboxReceiptStatus::kIdentityMismatch) {
                return lineageError(409, "idempotency_conflict",
                                    "同一幂等键的请求内容不同");
            }
            // kAbsent：已激活后的新 CAS 请求，继续 fresh probes。
        }
        // 首次激活（或已激活后的新 CAS 请求）不能依赖周期性 peer 版本缓存：在提交前对
        // 当前已提交 voter+learner 逐一做一次同步 Membership 能力探测，拒绝
        // unknown/low/no current context。该成员集合与 AppendIdentity 的 conf_index
        // 一并固化进命令，供最终追加围栏复核。
        if (m_raft == nullptr) {
            return lineageError(503, "cluster_version_too_old",
                                "原子 outbox 激活需要当前 Raft 身份");
        }
        const RaftNode::LineageAppendContext ctxAppend = m_raft->lineageAppendContext();
        if (!ctxAppend.m_bIsLeader || ctxAppend.m_bSnapshotInstallPending ||
            ctxAppend.m_u64ConfPendingIndex != 0 ||
            !ctxAppend.m_confCommitted.m_bSeeded ||
            ctxAppend.m_confCommitted.m_u64ConfIndex !=
                ctxAppend.m_confCommitted.m_u64CommittedIndex ||
            (ctxAppend.m_bHaveActiveConf &&
             ctxAppend.m_u64ActiveConfIndex !=
                 ctxAppend.m_confCommitted.m_u64CommittedIndex) ||
            ctxAppend.m_u64Term == 0) {
            return lineageError(503, "cluster_version_too_old",
                                "原子 outbox 激活需要当前已提交成员配置且无在途变更");
        }
        std::vector<std::string> vMembers = ctxAppend.m_confCommitted.m_vVoters;
        vMembers.insert(vMembers.end(), ctxAppend.m_confCommitted.m_vLearners.begin(),
                        ctxAppend.m_confCommitted.m_vLearners.end());
        if (std::find(vMembers.begin(), vMembers.end(), m_config.m_strNodeId) ==
            vMembers.end()) {
            return lineageError(503, "cluster_version_too_old",
                                "本节点不在当前已提交成员配置内");
        }
        if (vMembers.size() > 1 && m_upRpcTransport == nullptr) {
            return lineageError(503, "cluster_version_too_old",
                                "原子 outbox 激活无法探测其他成员当前能力");
        }
        for (const std::string &strMember : vMembers) {
            if (strMember == m_config.m_strNodeId) {
                if (onCommandVersion() < cmd::kAtomicOutboxCommandVersion) {
                    return lineageError(503, "cluster_version_too_old",
                                        "本节点当前二进制不支持 cv45");
                }
                continue;
            }
            const std::optional<uint64_t> optVersion =
                m_upRpcTransport->membershipCommandVersion(strMember);
            if (!optVersion.has_value() ||
                *optVersion < cmd::kAtomicOutboxCommandVersion) {
                return lineageError(
                    503, "cluster_version_too_old",
                    "原子 outbox 激活要求全部已提交 voter+learner 当前明确支持 cv45");
            }
        }
        // 独立 op + 固定 cv45：旧二进制在重放时先因版本上限 fail-stop；apply 只接受
        // 此 op 的精确 45，且必须带 atomic_outbox=true。命令正文保持确定性，时间由入口固化。
        return translateLineageCommit(
            commitLineage(
                cmd::encodeLineageAtomicOutboxActivate(
                    bEnabled, u64Expected, strUpdatedAt, i64NowMs, ctxAppend.m_u64Term,
                    ctxAppend.m_u64LeaderEpoch, ctxAppend.m_confCommitted.m_u64ConfIndex,
                    "admin", strScopedKey, strFingerprint),
                optAuth.value()),
            "血缘原子 outbox 激活");
    }
    return translateLineageCommit(
        commitLineage(
            cmd::encodeLineageAdmin(bEnabled, u64Expected, strUpdatedAt, i64NowMs, "admin",
                                    strScopedKey, strFingerprint),
            optAuth.value()),
        "血缘功能开关");
}

bool DistributedEngine::lineageWriteReportBlobStageReplicas(
    const ReportBlobStageWriteRequest &request, std::vector<std::string> &vDurable,
    std::vector<lineage_report_blob::ReplicaProof> &vProofs, std::string &strReason,
    ReportBlobStageWriteStatus &eStatus) {
    vDurable.clear();
    vProofs.clear();
    strReason.clear();
    eStatus = ReportBlobStageWriteStatus::kUnavailable;
    if (request.m_vFrozenTargets.empty() || request.m_strData.size() != request.m_u64Length ||
        request.m_u64Length == 0 ||
        request.m_u64Length > lineage_report_ownership::kReportMaxBytes ||
        m_store == nullptr) {
        eStatus = ReportBlobStageWriteStatus::kConflict;
        strReason = "stage_replica_request_invalid";
        return false;
    }
    std::vector<std::string> vTargets = request.m_vFrozenTargets;
    std::sort(vTargets.begin(), vTargets.end());
    std::vector<lineage_report_blob_replica::Observation> observations;
    for (const std::string &strNode : vTargets) {
        ReportBlobStageWriteResult result;
        if (strNode == m_config.m_strNodeId) {
            // 与 RPC 路径复用同一个后端校验：live placement/stage/hold/fence、16MiB 上限
            // 在 hash 之前检查。本地不能绕过这些判断直接写 ChunkStore。
            result = onStoreReportBlobStageChunk(request);
        } else if (m_upRpcTransport == nullptr) {
            lineage_report_blob_replica::Observation observation;
            observation.m_strNodeId = strNode;
            observation.m_strChunkId = request.m_strChunkId;
            observation.m_u64Generation = request.m_u64Generation;
            observation.m_u64Length = request.m_u64Length;
            observation.m_eStatus =
                lineage_report_blob_replica::ObservationStatus::kUnavailable;
            observation.m_strDetail = "replica_transport_unavailable";
            observations.push_back(std::move(observation));
            continue;
        } else {
            result = m_upRpcTransport->writeReportBlobStageChunk(strNode, request);
        }
        lineage_report_blob_replica::Observation observation;
        observation.m_strNodeId = strNode;
        observation.m_strChunkId = result.m_strChunkId;
        observation.m_u64Generation = result.m_u64Generation;
        observation.m_u64Length = result.m_u64Length;
        observation.m_bDurable = result.m_bDurable;
        observation.m_bFreshCreationProven = result.m_bFreshCreationProven;
        observation.m_bObservedUnderPhysicalLock =
            result.m_bObservedUnderPhysicalLock;
        observation.m_bNoExistingFileOrTagBeforeCreate =
            result.m_bNoExistingFileOrTagBeforeCreate;
        observation.m_bFreshCreate = result.m_bFreshCreate;
        observation.m_bBytesVerified = result.m_bBytesVerified;
        observation.m_strDetail = result.m_strDetail;
        switch (result.m_eStatus) {
            case ReportBlobStageWriteStatus::kDurableExisting:
                observation.m_eStatus =
                    lineage_report_blob_replica::ObservationStatus::kDurableExisting;
                break;
            case ReportBlobStageWriteStatus::kDurableFresh:
                observation.m_eStatus =
                    lineage_report_blob_replica::ObservationStatus::kDurableFresh;
                break;
            case ReportBlobStageWriteStatus::kConflict:
                observation.m_eStatus =
                    lineage_report_blob_replica::ObservationStatus::kConflict;
                break;
            case ReportBlobStageWriteStatus::kInsufficientStorage:
                observation.m_eStatus =
                    lineage_report_blob_replica::ObservationStatus::kInsufficientStorage;
                break;
            case ReportBlobStageWriteStatus::kUnavailable:
                observation.m_eStatus =
                    lineage_report_blob_replica::ObservationStatus::kUnavailable;
                break;
        }
        observations.push_back(std::move(observation));
    }
    lineage_report_blob_replica::AggregateRequest aggregateRequest;
    aggregateRequest.m_vFrozenTargets = vTargets;
    aggregateRequest.m_strChunkId = request.m_strChunkId;
    aggregateRequest.m_u64Generation = request.m_u64Generation;
    aggregateRequest.m_u64Length = request.m_u64Length;
    aggregateRequest.m_vObservations = std::move(observations);
    lineage_report_blob_replica::AggregateResult aggregate =
        lineage_report_blob_replica::aggregateObservations(aggregateRequest);
    vDurable = aggregate.m_vDurable;
    vProofs = aggregate.m_vProofs;
    switch (aggregate.m_eStatus) {
        case lineage_report_blob_replica::AggregateStatus::kReady:
            eStatus = ReportBlobStageWriteStatus::kDurableFresh;
            return true;
        case lineage_report_blob_replica::AggregateStatus::kInsufficientStorage:
            eStatus = ReportBlobStageWriteStatus::kInsufficientStorage;
            strReason = aggregate.m_strReason;
            return false;
        case lineage_report_blob_replica::AggregateStatus::kConflict:
            eStatus = ReportBlobStageWriteStatus::kConflict;
            strReason = aggregate.m_strReason;
            return false;
        case lineage_report_blob_replica::AggregateStatus::kUnavailable:
            eStatus = ReportBlobStageWriteStatus::kUnavailable;
            strReason = aggregate.m_strReason;
            return false;
    }
    eStatus = ReportBlobStageWriteStatus::kUnavailable;
    strReason = "replica_aggregate_failed";
    return false;
}

EngineResult DistributedEngine::lineageEnableReportBlobGate(
    const std::string &strUserId, const std::string &strSessionDigest, const Json &jsRequest,
    const std::string &strIdempotencyKey) {
    const auto optAuth = lineageUserAuth(std::string(), strUserId, strSessionDigest, "admin");
    if (!optAuth.has_value()) {
        return lineageAuthRequired();
    }
    if (!jsRequest.is_object() || strIdempotencyKey.empty()) {
        return lineageError(400, "invalid_request",
                            "report Blob gate 激活需要对象请求体与 Idempotency-Key");
    }
    std::string strExpectedMode = "absent";
    std::string strExpectedValue;
    const auto iterExpected = jsRequest.find("expected");
    if (iterExpected != jsRequest.end()) {
        if (!iterExpected->is_object()) {
            return lineageError(400, "invalid_request", "expected 必须是对象");
        }
        strExpectedMode = stringOrEmpty(*iterExpected, "mode");
        strExpectedValue = stringOrEmpty(*iterExpected, "value");
        if (strExpectedMode.empty()) {
            strExpectedMode = "absent";
        }
    }
    if (strExpectedMode != "absent" && strExpectedMode != "exact") {
        return lineageError(400, "invalid_request", "expected.mode 只接受 absent 或 exact");
    }
    if (strExpectedMode == "exact" && strExpectedValue.empty()) {
        return lineageError(400, "invalid_request", "expected.mode=exact 需要 expected.value");
    }
    if (strIdempotencyKey.size() > 128) {
        return lineageError(400, "invalid_request", "Idempotency-Key 过长");
    }
    const std::string strScopedKey = lineageScopedIdemKey(
        std::string(), cmd::kLineageReportBlobGateActivateV1, "enable", "report_blob_gate",
        strIdempotencyKey);
    if (!isLowerHexText(strScopedKey, 64)) {
        return lineageError(400, "invalid_request", "Idempotency-Key 无法派生作用域键");
    }
    const std::string strActivationId =
        sha256Hex("lineage-report-blob-gate\x1f" + strScopedKey).substr(0, 32);
    const std::string strFingerprint = sha256Hex(canonicalJson(
        Json{{"op", cmd::kLineageReportBlobGateActivateV1},
             {"action", "enable"},
             {"resource", "report_blob_gate"},
             {"expected_mode", strExpectedMode},
             {"expected_value", strExpectedValue}}));
    // 已启用：同激活身份直接回放；不同身份冲突。损坏则失败关闭，不重写。
    ReportBlobGateState persistedGate;
    std::string strPersistedGateError;
    if (!readReportBlobGateState(*m_meta, persistedGate, strPersistedGateError)) {
        return lineageError(503, "database_unavailable", strPersistedGateError);
    }
    if (persistedGate.m_bPresent) {
        if (persistedGate.m_strActivationId == strActivationId &&
            persistedGate.m_strFingerprint == strFingerprint) {
            return {200,
                    {{"gate",
                      {{"schema", 1},
                       {"enabled", true},
                       {"activated_at_ms", persistedGate.m_i64ActivatedAtMs},
                       {"activation_id", persistedGate.m_strActivationId},
                       {"fingerprint", persistedGate.m_strFingerprint}}},
                     {"activated_at_ms", persistedGate.m_i64ActivatedAtMs},
                     {"replayed", true}}};
        }
        return lineageError(409, "lineage_report_blob_gate_conflict",
                            "report Blob gate 已用其它激活身份启用",
                            {{"current_activation_id", persistedGate.m_strActivationId}});
    }
    if (strExpectedMode == "exact") {
        return lineageError(409, "lineage_report_blob_gate_conflict",
                            "report Blob gate 期望值不存在");
    }
    // 首次激活：current Leader 对全部已提交 voter+learner 做同步 CV47 能力探测，并把
    // Leader 身份/已提交配置索引固化进命令供 append 围栏复核。绝不接受通用转发。
    if (m_raft == nullptr) {
        return lineageError(503, "cluster_version_too_old",
                            "report Blob gate 激活需要当前 Raft 身份");
    }
    const RaftNode::LineageAppendContext ctxAppend = m_raft->lineageAppendContext();
    if (!ctxAppend.m_bIsLeader || ctxAppend.m_bSnapshotInstallPending ||
        ctxAppend.m_u64ConfPendingIndex != 0 ||
        !ctxAppend.m_confCommitted.m_bSeeded ||
        ctxAppend.m_confCommitted.m_u64ConfIndex !=
            ctxAppend.m_confCommitted.m_u64CommittedIndex ||
        (ctxAppend.m_bHaveActiveConf &&
         ctxAppend.m_u64ActiveConfIndex !=
             ctxAppend.m_confCommitted.m_u64CommittedIndex) ||
        ctxAppend.m_u64Term == 0) {
        return lineageError(503, "cluster_version_too_old",
                            "report Blob gate 激活需要当前已提交成员配置且无在途变更");
    }
    std::vector<std::string> vMembers = ctxAppend.m_confCommitted.m_vVoters;
    vMembers.insert(vMembers.end(), ctxAppend.m_confCommitted.m_vLearners.begin(),
                    ctxAppend.m_confCommitted.m_vLearners.end());
    if (std::find(vMembers.begin(), vMembers.end(), m_config.m_strNodeId) == vMembers.end()) {
        return lineageError(503, "cluster_version_too_old", "本节点不在当前已提交成员配置内");
    }
    if (vMembers.size() > 1 && m_upRpcTransport == nullptr) {
        return lineageError(503, "cluster_version_too_old",
                            "report Blob gate 激活无法探测其他成员当前能力");
    }
    for (const std::string &strMember : vMembers) {
        if (strMember == m_config.m_strNodeId) {
            if (onCommandVersion() < cmd::kLineageReportBlobCommandVersion) {
                return lineageError(503, "cluster_version_too_old",
                                    "本节点当前二进制不支持 cv47");
            }
            continue;
        }
        const std::optional<uint64_t> optVersion =
            m_upRpcTransport->membershipCommandVersion(strMember);
        if (!optVersion.has_value() ||
            *optVersion < cmd::kLineageReportBlobCommandVersion) {
            return lineageError(
                503, "cluster_version_too_old",
                "report Blob gate 激活要求全部已提交 voter+learner 当前明确支持 cv47");
        }
    }
    const int64_t i64NowMs = epochMsNow();
    return translateLineageCommit(
        commitLineage(
            cmd::encodeLineageReportBlobGateActivate(
                strExpectedMode, strExpectedValue, strActivationId, strFingerprint, i64NowMs,
                ctxAppend.m_u64Term, ctxAppend.m_u64LeaderEpoch,
                ctxAppend.m_confCommitted.m_u64ConfIndex, "lineage", strScopedKey),
            optAuth.value()),
        "report Blob gate 激活");
}

EngineResult DistributedEngine::lineageEnableReportBlobRetireGate(
    const std::string &strUserId, const std::string &strSessionDigest, const Json &jsRequest,
    const std::string &strIdempotencyKey) {
    const auto optAuth = lineageUserAuth(std::string(), strUserId, strSessionDigest, "admin");
    if (!optAuth.has_value()) {
        return lineageAuthRequired();
    }
    if (!jsRequest.is_object() || strIdempotencyKey.empty()) {
        return lineageError(400, "invalid_request",
                            "report Blob retire gate 激活需要对象请求体与 Idempotency-Key");
    }
    {
        ReportBlobGateState phaseAGate;
        std::string strPhaseAError;
        if (!readReportBlobGateState(*m_meta, phaseAGate, strPhaseAError)) {
            return lineageError(503, "database_unavailable", strPhaseAError);
        }
        if (!phaseAGate.m_bEnabled) {
            return lineageError(409, "lineage_report_blob_gate_disabled",
                                "Phase A report_blob_gate 未启用");
        }
        if (!m_meta->chunkGcV2Enabled()) {
            return lineageError(409, "invalid_state",
                                "chunk_gc_v2 未启用，Phase B 不可启用");
        }
    }
    std::string strExpectedMode = "absent";
    std::string strExpectedValue;
    const auto iterExpected = jsRequest.find("expected");
    if (iterExpected != jsRequest.end()) {
        if (!iterExpected->is_object()) {
            return lineageError(400, "invalid_request", "expected 必须是对象");
        }
        strExpectedMode = stringOrEmpty(*iterExpected, "mode");
        strExpectedValue = stringOrEmpty(*iterExpected, "value");
        if (strExpectedMode.empty()) {
            strExpectedMode = "absent";
        }
    }
    if (strExpectedMode != "absent" && strExpectedMode != "exact") {
        return lineageError(400, "invalid_request", "expected.mode 只接受 absent 或 exact");
    }
    if (strExpectedMode == "exact" && strExpectedValue.empty()) {
        return lineageError(400, "invalid_request", "expected.mode=exact 需要 expected.value");
    }
    if (strIdempotencyKey.size() > 128) {
        return lineageError(400, "invalid_request", "Idempotency-Key 过长");
    }
    const std::string strScopedKey = lineageScopedIdemKey(
        std::string(), cmd::kLineageReportBlobRetireGateActivateV1, "enable", "report_blob_retire_gate",
        strIdempotencyKey);
    if (!isLowerHexText(strScopedKey, 64)) {
        return lineageError(400, "invalid_request", "Idempotency-Key 无法派生作用域键");
    }
    const std::string strActivationId =
        sha256Hex("lineage-report-blob-retire-gate\x1f" + strScopedKey).substr(0, 32);
    const std::string strFingerprint = sha256Hex(canonicalJson(
        Json{{"op", cmd::kLineageReportBlobRetireGateActivateV1},
             {"action", "enable"},
             {"resource", "report_blob_retire_gate"},
             {"expected_mode", strExpectedMode},
             {"expected_value", strExpectedValue}}));
    // 已启用：同激活身份直接回放；不同身份冲突。损坏则失败关闭，不重写。
    lineage_report_retire::RetireGateState persistedGate;
    std::string strPersistedGateError;
    if (!lineage_report_retire::readReportBlobRetireGateState(*m_meta, persistedGate, strPersistedGateError)) {
        return lineageError(503, "database_unavailable", strPersistedGateError);
    }
    if (persistedGate.m_bPresent) {
        if (persistedGate.m_strActivationId == strActivationId &&
            persistedGate.m_strFingerprint == strFingerprint) {
            return {200,
                    {{"gate",
                      {{"schema", 1},
                       {"enabled", true},
                       {"activated_at_ms", persistedGate.m_i64ActivatedAtMs},
                       {"activation_id", persistedGate.m_strActivationId},
                       {"fingerprint", persistedGate.m_strFingerprint}}},
                     {"activated_at_ms", persistedGate.m_i64ActivatedAtMs},
                     {"replayed", true}}};
        }
        return lineageError(409, "lineage_report_blob_retire_gate_conflict",
                            "report Blob retire gate 已用其它激活身份启用",
                            {{"current_activation_id", persistedGate.m_strActivationId}});
    }
    if (strExpectedMode == "exact") {
        return lineageError(409, "lineage_report_blob_retire_gate_conflict",
                            "report Blob retire gate 期望值不存在");
    }
    // 首次激活：current Leader 对全部已提交 voter+learner 做同步 CV47 能力探测，并把
    // Leader 身份/已提交配置索引固化进命令供 append 围栏复核。绝不接受通用转发。
    if (m_raft == nullptr) {
        return lineageError(503, "cluster_version_too_old",
                            "report Blob retire gate 激活需要当前 Raft 身份");
    }
    const RaftNode::LineageAppendContext ctxAppend = m_raft->lineageAppendContext();
    if (!ctxAppend.m_bIsLeader || ctxAppend.m_bSnapshotInstallPending ||
        ctxAppend.m_u64ConfPendingIndex != 0 ||
        !ctxAppend.m_confCommitted.m_bSeeded ||
        ctxAppend.m_confCommitted.m_u64ConfIndex !=
            ctxAppend.m_confCommitted.m_u64CommittedIndex ||
        (ctxAppend.m_bHaveActiveConf &&
         ctxAppend.m_u64ActiveConfIndex !=
             ctxAppend.m_confCommitted.m_u64CommittedIndex) ||
        ctxAppend.m_u64Term == 0) {
        return lineageError(503, "cluster_version_too_old",
                            "report Blob retire gate 激活需要当前已提交成员配置且无在途变更");
    }
    std::vector<std::string> vMembers = ctxAppend.m_confCommitted.m_vVoters;
    vMembers.insert(vMembers.end(), ctxAppend.m_confCommitted.m_vLearners.begin(),
                    ctxAppend.m_confCommitted.m_vLearners.end());
    if (std::find(vMembers.begin(), vMembers.end(), m_config.m_strNodeId) == vMembers.end()) {
        return lineageError(503, "cluster_version_too_old", "本节点不在当前已提交成员配置内");
    }
    if (vMembers.size() > 1 && m_upRpcTransport == nullptr) {
        return lineageError(503, "cluster_version_too_old",
                            "report Blob retire gate 激活无法探测其他成员当前能力");
    }
    for (const std::string &strMember : vMembers) {
        if (strMember == m_config.m_strNodeId) {
            if (onCommandVersion() < cmd::kLineageReportBlobCommandVersion) {
                return lineageError(503, "cluster_version_too_old",
                                    "本节点当前二进制不支持 cv47");
            }
            continue;
        }
        const std::optional<uint64_t> optVersion =
            m_upRpcTransport->membershipCommandVersion(strMember);
        if (!optVersion.has_value() ||
            *optVersion < cmd::kLineageReportBlobCommandVersion) {
            return lineageError(
                503, "cluster_version_too_old",
                "report Blob retire gate 激活要求全部已提交 voter+learner 当前明确支持 cv47");
        }
    }
    const int64_t i64NowMs = epochMsNow();
    return translateLineageCommit(
        commitLineage(
            cmd::encodeLineageReportBlobRetireGateActivate(
                strExpectedMode, strExpectedValue, strActivationId, strFingerprint, i64NowMs,
                ctxAppend.m_u64Term, ctxAppend.m_u64LeaderEpoch,
                ctxAppend.m_confCommitted.m_u64ConfIndex, "lineage", strScopedKey),
            optAuth.value()),
        "report Blob retire gate 激活");
}

EngineResult DistributedEngine::lineageCreateRebuild(const std::string &strProjectId,
                                                     const Json &jsRequest,
                                                     const std::string &strUserId,
                                                     const std::string &strSessionDigest,
                                                     const std::string &strIdempotencyKey) {
    (void)jsRequest;
    const auto optAuth = lineageUserAuth(strProjectId, strUserId, strSessionDigest, "admin");
    if (!optAuth.has_value()) {
        return lineageAuthRequired();
    }
    if (strProjectId.empty()) {
        return lineageError(400, "invalid_request", "缺少项目");
    }
    const std::string strCreatedAt = nowRfc3339();
    // 公开 idempotency/restart：任务 ID 由项目 + 固定 kind + 幂等键派生。同键重试在重启
    // 后仍定位同一任务；不同键允许显式 repeat rebuild（目标代由 apply index 单调推进）。
    const std::string strTaskId =
        sha256Hex(canonicalJson({{"project_id", strProjectId},
                                 {"kind", "rebuild"},
                                 {"idempotency_key", strIdempotencyKey}}))
            .substr(0, 32);
    const std::string strTaskKey =
        "lineage/projection_task/" + encodeSegment(strProjectId) + "/" + strTaskId;
    const std::string strPublicTaskKey =
        "lineage/maintenance/" + encodeSegment(strProjectId) + "/" + strTaskId;

    // 公开 API 只读 selector + legacy active + 内部任务一次快照，冻结本次 begin 的
    // canonical tag / expected active / 已持久化游标。快照在进入任何同步 commitLineage
    // 循环前必须释放：MetaState close/restore 会等待在途读快照。
    uint64_t u64CanonicalTag = 1;
    uint64_t u64ExpectedActive = 0;
    uint64_t u64BuildingAtSnapshot = 0;
    Json jsTask;
    {
        MetaStateReadSnapshot snapshot = m_meta->beginReadSnapshot();
        if (!snapshot.valid()) {
            return lineageError(503, "database_unavailable", "血缘投影快照不可用");
        }
        const lineage_projection::LineageProjectionSelectorRead selector =
            lineage_projection::readLineageProjectionSelector(snapshot, strProjectId);
        if (selector.m_eStatus ==
                lineage_projection::LineageProjectionStatus::kMalformedRecord ||
            selector.m_eStatus ==
                lineage_projection::LineageProjectionStatus::kReadError) {
            return lineageError(503, "database_unavailable",
                                selector.m_strMessage.empty()
                                    ? "投影选择器损坏，失败关闭"
                                    : selector.m_strMessage);
        }
        if (selector.m_eStatus ==
            lineage_projection::LineageProjectionStatus::kOk) {
            u64CanonicalTag = selector.m_selector.m_u64CanonicalVisibleGeneration;
            u64ExpectedActive =
                selector.m_selector.m_u64ActiveProjectionGeneration;
            u64BuildingAtSnapshot =
                selector.m_selector.m_u64BuildingProjectionGeneration;
        } else {
            std::string strGenerationValue;
            const auto eGeneration = snapshot.get(
                metastate_detail::kCfMeta,
                "lineage/generation/" + encodeSegment(strProjectId), strGenerationValue);
            if (eGeneration == MetaStateReadSnapshot::LookupStatus::kError) {
                return lineageError(503, "database_unavailable", "血缘代次读取失败");
            }
            if (eGeneration == MetaStateReadSnapshot::LookupStatus::kOk) {
                try {
                    const Json jsGeneration =
                        parseJsonStrict(strGenerationValue, "lineage generation");
                    if (jsGeneration.is_object() && jsGeneration.contains("active")) {
                        uint64_t u64Active = 0;
                        if (!readNonNegativeUint(jsGeneration["active"], u64Active) ||
                            u64Active == 0) {
                            return lineageError(503, "database_unavailable",
                                                "血缘代次读取失败");
                        }
                        u64CanonicalTag = u64Active;
                    }
                } catch (const std::exception &) {
                    return lineageError(503, "database_unavailable", "血缘代次读取失败");
                }
            }
        }
        // 同键任务与 selector 同快照读取：区分不存在/读失败/损坏，后两者必须 503。
        std::string strTaskError;
        const ProjectionTaskReadStatus eTask =
            readLineageProjectionTask(snapshot, strProjectId, strTaskId, jsTask,
                                      strTaskError);
        if (eTask == ProjectionTaskReadStatus::kError) {
            return lineageError(503, "database_unavailable", strTaskError);
        }
    }
    // 已持久化任务优先：同键完成/运行中的任务不得因重启或缺失幂等缓存再起一代。
    if (!jsTask.empty()) {
        const std::string strState = jsTask.value("state", std::string());
        if (strState == "RUNNING" && u64BuildingAtSnapshot != 0 &&
            jsTask.value("building", uint64_t{0}) == u64BuildingAtSnapshot) {
            // 崩溃后继续：跳过 begin，直接续跑分页/收尾。
        } else if (strState == "RUNNING") {
            return lineageError(409, "lineage_projection_conflict",
                                "已登记投影任务与当前 building 代不一致");
        } else if (strState != "COMPLETE") {
            return lineageError(409, "lineage_projection_conflict",
                                "已登记投影任务状态不可续跑");
        }
    }
    if (jsTask.empty()) {
        const Json jsBeginRequest = {{"expected_active", u64ExpectedActive},
                                     {"canonical_visible_generation", u64CanonicalTag}};
        const std::string strScopedKey = lineageScopedIdemKey(
            strProjectId, cmd::kLineageProjectionV1, "begin", strTaskId, strIdempotencyKey);
        const std::string strFingerprint = lineageScopedIdemFingerprint(
            strProjectId, cmd::kLineageProjectionV1, "begin", strTaskId, jsBeginRequest);
        EngineResult prepared = translateLineageCommit(
            commitLineage(lineage_projection::encodeLineageProjectionBegin(
                              strProjectId, strTaskId, u64ExpectedActive, u64CanonicalTag,
                              strCreatedAt),
                          optAuth.value(), strScopedKey, strFingerprint),
            "血缘投影重建准备");
        if (prepared.m_nStatus != 200) {
            // 并发同键请求：维护循环可能在本请求提交 begin 前已把同一任务推进到
            // COMPLETE（selector building 已被 finish 清空），begin 的 expected_active
            // CAS 因此冲突。此时必须返回原任务/沿用原 building，不得为同键另起一代。
            if (prepared.m_nStatus == 409) {
                MetaStateReadSnapshot recheck = m_meta->beginReadSnapshot();
                if (recheck.valid()) {
                    std::string strRecheckValue;
                    if (recheck.get(metastate_detail::kCfMeta, strTaskKey,
                                    strRecheckValue) ==
                        MetaStateReadSnapshot::LookupStatus::kOk) {
                        try {
                            const Json jsRechecked =
                                parseJsonStrict(strRecheckValue,
                                                "lineage projection task");
                            if (jsRechecked.is_object() &&
                                (jsRechecked.value("state", std::string()) ==
                                     "COMPLETE" ||
                                 (jsRechecked.value("state", std::string()) ==
                                      "RUNNING" &&
                                  jsRechecked.value("building", uint64_t{0}) != 0))) {
                                jsTask = jsRechecked;
                            }
                        } catch (const std::exception &) {
                            // 保持原冲突返回；损坏由后续重试的 checked read 处理。
                        }
                    }
                }
            }
            if (jsTask.empty()) {
                return prepared;
            }
        } else {
            jsTask = prepared.m_jsBody;
            // 幂等重放返回 envelope：{http_status, replayed, response: <task>}。
            if (jsTask.contains("response") && jsTask["response"].is_object()) {
                jsTask = jsTask["response"];
            }
        }
    }
    if (jsTask.value("state", std::string()) != "COMPLETE") {
        // 快照已在上面的作用域释放；分页/收尾由与维护续跑共用的 driver 执行。
        bool bProgressed = false;
        if (!driveLineageProjectionRebuild(strProjectId, strTaskId, u64CanonicalTag, 4096,
                                           jsTask, bProgressed)) {
            return lineageError(503, "database_unavailable",
                                "投影重建分页/切换失败，请重试");
        }
        if (jsTask.value("state", std::string()) != "COMPLETE") {
            return lineageError(409, "lineage_projection_conflict",
                                "投影重建未在预算内完成");
        }
    }
    // 公开契约：POST/GET 只暴露严格 maintenance_task 形状（kind=BACKFILL/REBUILD，
    // 12 个固定字段）。内部 PROJECTION_REBUILD/job/cursor 字段不进入 HTTP 响应。
    const PublicRebuildTaskRead publicTask =
        readPublicRebuildTask(*m_meta, strProjectId, strTaskId);
    if (publicTask.m_eStatus == PublicRebuildTaskReadStatus::kOk) {
        return {202, publicTask.m_jsTask};
    }
    return lineageError(503, "database_unavailable",
                        publicTask.m_strError.empty()
                            ? "投影公开任务镜像缺失或损坏"
                            : publicTask.m_strError);
}

EngineResult DistributedEngine::lineageGetRebuild(const std::string &strProjectId,
                                                  const std::string &strTaskId) {
    // 只返回严格 REBUILD 行：BACKFILL 等跨 kind 任务按不存在处理；读失败/损坏显式 503。
    if (strProjectId.empty() || strTaskId.size() != 32) {
        return lineageError(404, "not_found", "重建任务不存在");
    }
    const PublicRebuildTaskRead task =
        readPublicRebuildTask(*m_meta, strProjectId, strTaskId);
    switch (task.m_eStatus) {
        case PublicRebuildTaskReadStatus::kOk:
            return {200, task.m_jsTask};
        case PublicRebuildTaskReadStatus::kAbsent:
        case PublicRebuildTaskReadStatus::kWrongKind:
            return lineageError(404, "not_found", "重建任务不存在");
        case PublicRebuildTaskReadStatus::kError:
        case PublicRebuildTaskReadStatus::kMalformed:
            return lineageError(503, "database_unavailable",
                                task.m_strError.empty()
                                    ? "重建任务读取失败"
                                    : task.m_strError);
    }
    return lineageError(503, "database_unavailable", "重建任务读取失败");
}

}  // namespace sp::engine
