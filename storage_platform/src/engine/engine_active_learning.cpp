/**
 * @file engine_active_learning.cpp
 * @brief 主动学习人工工作流的引擎实现（docs/active-learning-workflow-contract.md）。
 *
 * 边界：
 *   - 写状态转换经 cv=14 `active_learning_v1`（类型化结果另走 cv=15
 *     `active_learning_typed_result_v1`）：Leader 负责权限初判、固定 artifact 解析与
 *     可读性检查；apply 只按命令携带的确定性输入复核权限、预期版本、证据守卫与工作
 *     占用，不读时钟、不做 Blob I/O、不重新解析外部文件。
 *   - 读接口（列表/详情/导出）走 ReadIndex 新鲜读，不提交命令。
 *   - 计划修订不可变；确认与取消是独立追加事件；草稿只有管理写权限可改。
 *   - 已确认工作项占用的预留不会因取消/新版本而释放；本版没有人工复核的外部撤销入口。
 *   - 所有写操作要求 `Idempotency-Key`，去重绑定项目、操作者与请求指纹；业务写入、占用、
 *     审计与幂等结果在同一 WriteBatch 原子落盘。
 */

#include "engine/distributed_engine.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "common/crypto.h"
#include "common/error.h"
#include "common/jsonutil.h"
#include "common/pathcheck.h"
#include "common/permissions.h"
#include "common/timeutil.h"
#include "engine/active_learning_selection.h"
#include "engine/collection_plan_feedback.h"
#include "engine/collection_plan_source.h"
#include "engine/command.h"
#include "engine/engine_internal.h"
#include "engine/keycodec.h"
#include "engine/metastate.h"
#include "engine/recollection_commitment.h"
#include "engine/recollection_evidence.h"
#include "engine/recollection_rules.h"

namespace sp::engine {
namespace {

// ---- 固定枚举与文案 ----

constexpr char kAlFeedbackKind[] = "feedback";
constexpr char kAlInventoryKind[] = "inventory";
constexpr char kAlRecordKind[] = "record";
// 复采当前有效性复核的独立追加记录类型。它只出现在计划记录序列中，不改变原交付。
constexpr char kAlRecollectionRecheckKind[] = "recollection_recheck";
// 复核专用证据解析通道：严格固定 pin，并要求 evidence lane 输出逐集显式撤销标记。
constexpr char kAlRecheckPrepareKind[] = "record:recollection_recheck";
// 内部 CT 反馈的保留来源标记。只能由 `stageCollectionPlanFeedback` 与内部 origin 参数
// 配对写入；公开 plan-record 输入即使携带同名字段也不会激活内部路径。
constexpr char kAlCollectionFeedbackOriginField[] = "collection_feedback_origin";

constexpr std::size_t kAlMaxIdBytes = 128;
constexpr std::size_t kAlMaxReasonBytes = 4096;
constexpr std::size_t kAlMaxListLimit = 200;
constexpr int kAlDefaultListLimit = 50;
constexpr std::size_t kAlMaxGroups = 64;
constexpr std::size_t kAlMaxFeedbackRefs = 64;
constexpr std::size_t kAlMaxConflictDetails = 32;
constexpr std::size_t kAlMaxCreditEpisodes = 4096;

const std::set<std::string> &knownOperations() {
    static const std::set<std::string> s_setOperations = {
        "feedback-register", "feedback-list", "inventory-freeze", "inventory-list",
        "plan-create",       "plan-list",       "plan-get",         "plan-revise",
        "plan-confirm",      "plan-cancel",     "plan-record",      "plan-export",
        "recollection-recheck", "recollection-preview"};
    return s_setOperations;
}

const std::set<std::string> &writeOperations() {
    static const std::set<std::string> s_setWrites = {
        "feedback-register", "inventory-freeze", "plan-create",  "plan-revise",
        "plan-confirm",       "plan-cancel",       "plan-record",
        "recollection-recheck"};
    return s_setWrites;
}

const std::set<std::string> &assessmentKinds() {
    static const std::set<std::string> s_setKinds = {
        "weak", "regressed", "insufficient_evidence", "not_evaluated"};
    return s_setKinds;
}

const std::set<std::string> &recordKinds() {
    static const std::set<std::string> s_setKinds = {
        "handover", "receipt", "annotation", "recollection",
        "quality",  "training", "validation", "issue"};
    return s_setKinds;
}

// 需要走类型化解析通道（`record:<kind>`）的结果类型：它们只绑定已确认精确版本的
// 任务×场景分组，不携带复采结果的采集任务/尝试列表，也不触发训练/质检/复采计数。
const std::set<std::string> &typedResultKinds() {
    static const std::set<std::string> s_setKinds = {
        "annotation", "quality", "training", "validation"};
    return s_setKinds;
}

// 测试缝注册表：用进程内表而不是类成员，避免为测试改变 DistributedEngine 的内存布局
// （跨翻译单元的对象布局必须稳定）。生产未注册时一律走证据实现单元。
struct AlEvidenceHooks {
    std::function<EngineResult(const std::string &, const std::string &, const Json &)>
        m_fnPrepare;
    std::function<bool(const std::string &, const Json &)> m_fnGuard;
};
std::mutex g_mtxAlEvidenceHooks;
std::map<const DistributedEngine *, AlEvidenceHooks> g_mapAlEvidenceHooks;

AlEvidenceHooks alEvidenceHooksFor(const DistributedEngine *pEngine) {
    std::lock_guard<std::mutex> lkGuard(g_mtxAlEvidenceHooks);
    const auto iterHooks = g_mapAlEvidenceHooks.find(pEngine);
    if (iterHooks == g_mapAlEvidenceHooks.end()) return AlEvidenceHooks{};
    return iterHooks->second;
}

// ---- 键布局（cfMeta，均为单段长度前缀编码，互不为前缀） ----

std::string seg(const std::string &strValue) { return encodeSegment(strValue); }

std::string pad20(uint64_t u64Value) {
    std::string strText = std::to_string(u64Value);
    if (strText.size() < 20) {
        strText.insert(0, 20 - strText.size(), '0');
    }
    return strText;
}

std::string feedbackPrefix(const std::string &strProject) {
    return "active-learning/feedback/" + seg(strProject) + "/";
}

std::string feedbackKey(const std::string &strProject, const std::string &strFeedbackId,
                        uint64_t u64Revision) {
    return feedbackPrefix(strProject) + seg(strFeedbackId) + "/" + pad20(u64Revision);
}

std::string inventoryPrefix(const std::string &strProject) {
    return "active-learning/inventory/" + seg(strProject) + "/";
}

std::string inventoryKey(const std::string &strProject, const std::string &strInventoryId) {
    return inventoryPrefix(strProject) + seg(strInventoryId);
}

std::string planStatePrefix(const std::string &strProject) {
    return "active-learning/plan-state/" + seg(strProject) + "/";
}

std::string planStateKey(const std::string &strProject, const std::string &strPlanId) {
    return planStatePrefix(strProject) + seg(strPlanId);
}

std::string planRevisionPrefix(const std::string &strProject, const std::string &strPlanId) {
    return "active-learning/plan/" + seg(strProject) + "/" + seg(strPlanId) + "/";
}

std::string planRevisionKey(const std::string &strProject, const std::string &strPlanId,
                            uint64_t u64Revision) {
    return planRevisionPrefix(strProject, strPlanId) + pad20(u64Revision);
}

std::string planEventPrefix(const std::string &strProject, const std::string &strPlanId) {
    return "active-learning/plan-event/" + seg(strProject) + "/" + seg(strPlanId) + "/";
}

std::string planEventKey(const std::string &strProject, const std::string &strPlanId,
                         uint64_t u64Seq) {
    return planEventPrefix(strProject, strPlanId) + pad20(u64Seq);
}

std::string planRecordPrefix(const std::string &strProject, const std::string &strPlanId,
                             uint64_t u64Revision) {
    return "active-learning/record/" + seg(strProject) + "/" + seg(strPlanId) + "/" +
           pad20(u64Revision) + "/";
}

std::string planRecordKey(const std::string &strProject, const std::string &strPlanId,
                          uint64_t u64Revision, uint64_t u64Seq) {
    return planRecordPrefix(strProject, strPlanId, u64Revision) + pad20(u64Seq);
}

std::string reservationPrefix(const std::string &strProject) {
    return "active-learning/reservation/" + seg(strProject) + "/";
}

std::string reservationEpisodeKey(const std::string &strProject,
                                  const std::string &strEpisodeId) {
    return reservationPrefix(strProject) + "episode/" + seg(strEpisodeId);
}

std::string reservationSourceKey(const std::string &strProject,
                                 const std::string &strSourceGroupId) {
    return reservationPrefix(strProject) + "source/" + seg(strSourceGroupId);
}

// 已核验实际结果计数（kind=recollection）：episode/source 各一条去重账本，
// 每个计划版本+分组一条计数，result_id/revision 一条不可变重放记录。
std::string creditPrefix(const std::string &strProject) {
    return "active-learning/credit/" + seg(strProject) + "/";
}

std::string creditEpisodeKey(const std::string &strProject, const std::string &strEpisodeId) {
    return creditPrefix(strProject) + "episode/" + seg(strEpisodeId);
}

std::string creditSourceKey(const std::string &strProject,
                            const std::string &strSourceGroupId) {
    return creditPrefix(strProject) + "source/" + seg(strSourceGroupId);
}

std::string creditCounterPrefix(const std::string &strProject, const std::string &strPlanId,
                                uint64_t u64Revision) {
    return "active-learning/credit-count/" + seg(strProject) + "/" + seg(strPlanId) + "/" +
           pad20(u64Revision) + "/";
}

std::string creditCounterKey(const std::string &strProject, const std::string &strPlanId,
                             uint64_t u64Revision, const std::string &strTaskId,
                             const std::string &strSceneId) {
    return creditCounterPrefix(strProject, strPlanId, u64Revision) + seg(strTaskId) + "/" +
           seg(strSceneId);
}

std::string resultCreditKey(const std::string &strProject, const std::string &strPlanId,
                            uint64_t u64PlanRevision, const std::string &strResultId,
                            uint64_t u64ResultRevision) {
    return "active-learning/result/" + seg(strProject) + "/" + seg(strPlanId) + "/" +
           pad20(u64PlanRevision) + "/" + seg(strResultId) + "/" + pad20(u64ResultRevision);
}

// 内部 CT 反馈的结果重放键。与公开 `active-learning/result/` 分离，并把 CT
// task revision/closure/batch 的规范来源指纹纳入命名空间：同名 result_id 的公开
// 结果不会被当作 CT 回执，CT 内部重放也不会命中公开键。
std::string collectionFeedbackOriginFingerprint(const Json &jsOrigin) {
    return sha256Hex(canonicalJson(jsOrigin));
}

std::string collectionFeedbackResultKey(const std::string &strProject,
                                        const std::string &strPlanId,
                                        uint64_t u64PlanRevision,
                                        const std::string &strResultId,
                                        uint64_t u64ResultRevision, const Json &jsOrigin) {
    if (jsOrigin.empty()) {
        return resultCreditKey(strProject, strPlanId, u64PlanRevision, strResultId,
                               u64ResultRevision);
    }
    return "active-learning/result-ct/" + seg(strProject) + "/" + seg(strPlanId) + "/" +
           pad20(u64PlanRevision) + "/" + seg(collectionFeedbackOriginFingerprint(jsOrigin)) +
           "/" + seg(strResultId) + "/" + pad20(u64ResultRevision);
}

// 类型化结果（annotation/quality/training/validation）的不可变重放记录。刻意与复采
// 计数使用的 `active-learning/result/` 分离：类型化结果绝不计入复采目标，也不能复用
// 复采结果的幂等命名空间。
std::string typedResultKey(const std::string &strProject, const std::string &strPlanId,
                           uint64_t u64PlanRevision, const std::string &strResultType,
                           const std::string &strResultId, uint64_t u64ResultRevision) {
    return "active-learning/typed-result/" + seg(strProject) + "/" + seg(strPlanId) + "/" +
           pad20(u64PlanRevision) + "/" + seg(strResultType) + "/" + seg(strResultId) + "/" +
           pad20(u64ResultRevision);
}

std::string auditPrefix(const std::string &strProject) {
    return "active-learning/audit/" + seg(strProject) + "/";
}

std::string auditKey(const std::string &strProject, const std::string &strOperation,
                     const std::string &strIdempotencyKey) {
    return auditPrefix(strProject) + sha256Hex(strOperation + "|" + strIdempotencyKey);
}

// ---- 结果与错误 ----

struct AlOutcome {
    bool m_bOk = false;
    std::string m_strCode;
    std::string m_strMessage;
    Json m_jsResponse = Json::object();
    Json m_jsDetails = Json::object();

    static AlOutcome success(Json jsResponse) {
        AlOutcome outcome;
        outcome.m_bOk = true;
        outcome.m_jsResponse = std::move(jsResponse);
        return outcome;
    }
    static AlOutcome failure(const std::string &strCode, const std::string &strMessage,
                             Json jsDetails = Json::object()) {
        AlOutcome outcome;
        outcome.m_strCode = strCode;
        outcome.m_strMessage = strMessage;
        outcome.m_jsDetails = std::move(jsDetails);
        return outcome;
    }
};

EngineResult activeLearningError(int nStatus, const std::string &strCode,
                                 const std::string &strMessage,
                                 Json jsDetails = Json::object()) {
    Json jsError = {{"code", strCode}, {"message", strMessage}};
    if (!jsDetails.empty()) {
        jsError["details"] = std::move(jsDetails);
    }
    EngineResult result{nStatus, {{"error", std::move(jsError)}}};
    result.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
    return result;
}

int httpStatusForAlCode(const std::string &strCode) {
    static const std::map<std::string, int> s_mapStatus = {
        {"invalid_request", 400},
        {"invalid_artifact", 422},
        {"invalid_evidence", 422},
        {"assessment_not_supported", 422},
        {"forbidden", 403},
        {"not_found", 404},
        {"feedback_conflict", 409},
        {"version_conflict", 409},
        {"invalid_state", 409},
        {"plan_conflict", 409},
        {"work_conflict", 409},
        {"evidence_changed", 409},
        {"evidence_unavailable", 409},
        {"recollection_conflict", 409},
        {"reference_mismatch", 409},
        {"idempotency_conflict", 409},
        {"cluster_version_too_old", 503},
        {"predecessor_conf_in_flight", 503},
        {"database_unavailable", 503},
    };
    const auto iterStatus = s_mapStatus.find(strCode);
    return iterStatus == s_mapStatus.end() ? 409 : iterStatus->second;
}

// ---- 标量校验 ----

bool jsonUnsigned(const Json &jsValue, uint64_t &u64Out) {
    if (jsValue.is_number_unsigned()) {
        u64Out = jsValue.get<uint64_t>();
        return true;
    }
    if (jsValue.is_number_integer()) {
        const int64_t i64Value = jsValue.get<int64_t>();
        if (i64Value < 0) return false;
        u64Out = static_cast<uint64_t>(i64Value);
        return true;
    }
    return false;
}

// 缺失/类型不符一律取缺省值：apply 不得因为损坏或畸形记录而抛异常（那会 halt 状态机）。
bool jsonBoolField(const Json &jsObject, const char *szKey, bool bDefault = false) {
    const auto iterField = jsObject.find(szKey);
    if (iterField == jsObject.end() || !iterField->is_boolean()) return bDefault;
    return iterField->get<bool>();
}

uint64_t jsonUnsignedField(const Json &jsObject, const char *szKey,
                           uint64_t u64Default = 0) {
    const auto iterField = jsObject.find(szKey);
    uint64_t u64Value = 0;
    if (iterField == jsObject.end() || !jsonUnsigned(*iterField, u64Value)) return u64Default;
    return u64Value;
}

int64_t jsonIntField(const Json &jsObject, const char *szKey, int64_t i64Default = 0) {
    const auto iterField = jsObject.find(szKey);
    if (iterField == jsObject.end()) return i64Default;
    if (iterField->is_number_integer()) return iterField->get<int64_t>();
    if (iterField->is_number_unsigned()) {
        const uint64_t u64Value = iterField->get<uint64_t>();
        if (u64Value > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
            return i64Default;
        }
        return static_cast<int64_t>(u64Value);
    }
    return i64Default;
}

std::string stringField(const Json &jsObject, const char *szKey) {
    const auto iterField = jsObject.find(szKey);
    if (iterField == jsObject.end() || !iterField->is_string()) return std::string();
    return iterField->get<std::string>();
}

Json objectField(const Json &jsObject, const char *szKey) {
    const auto iterField = jsObject.find(szKey);
    if (iterField == jsObject.end() || !iterField->is_object()) return Json::object();
    return *iterField;
}

bool isHex64(const std::string &strValue) {
    if (strValue.size() != 64) return false;
    for (char chValue : strValue) {
        const bool bDigit = chValue >= '0' && chValue <= '9';
        const bool bLower = chValue >= 'a' && chValue <= 'f';
        if (!bDigit && !bLower) return false;
    }
    return true;
}

bool validOpaqueId(const std::string &strValue) {
    if (strValue.empty() || strValue.size() > kAlMaxIdBytes) return false;
    for (unsigned char byValue : strValue) {
        if (byValue < 0x20 || byValue == 0x7F || byValue == '/') return false;
    }
    return true;
}

bool validArtifactShape(const Json &jsArtifact) {
    if (!jsArtifact.is_object()) return false;
    if (!validOpaqueId(stringField(jsArtifact, "package_id"))) return false;
    uint64_t u64Version = 0;
    if (!jsonUnsigned(jsArtifact.value("version", Json()), u64Version) || u64Version == 0 ||
        u64Version > static_cast<uint64_t>(nMaxPackageVersion)) {
        return false;
    }
    if (!isHex64(stringField(jsArtifact, "manifest_digest"))) return false;
    const std::string strPath = stringField(jsArtifact, "path");
    if (strPath.empty() || strPath.size() > 1024) return false;
    return isHex64(stringField(jsArtifact, "sha256"));
}

// 观察时间不进入“证据是否变化”的判定：重放证据准备时会重新取观察时刻，但它不是业务
// 事实。只剔除明确的观察/准备时刻字段，不改写报告自身的 produced_at 等业务时间。
Json stripObservationTimes(const Json &jsValue) {
    static const std::set<std::string> s_setDropped = {
        "observed_at", "prepared_at", "read_at", "inspected_at",
        "checked_at",  "received_at", "accepted_at", "exported_at"};
    if (jsValue.is_array()) {
        Json jsOut = Json::array();
        for (const Json &jsItem : jsValue) jsOut.push_back(stripObservationTimes(jsItem));
        return jsOut;
    }
    if (!jsValue.is_object()) return jsValue;
    Json jsOut = Json::object();
    for (auto iterField = jsValue.begin(); iterField != jsValue.end(); ++iterField) {
        if (s_setDropped.contains(iterField.key())) continue;
        jsOut[iterField.key()] = stripObservationTimes(iterField.value());
    }
    return jsOut;
}

std::string evidenceDigest(const Json &jsRecord) {
    return sha256Hex(canonicalJson(stripObservationTimes(jsRecord)));
}

bool jsonHasBusinessValue(const Json &jsValue) {
    if (jsValue.is_null()) return false;
    if (jsValue.is_string()) return !jsValue.get<std::string>().empty();
    if (jsValue.is_object() || jsValue.is_array()) return !jsValue.empty();
    return true;
}

std::optional<Json> readRecord(MetaState &meta, const std::string &strKey, const char *szWhat) {
    const auto optRaw = meta.getGeneric(MetaState::cfMeta(), strKey);
    if (!optRaw.has_value()) return std::nullopt;
    try {
        Json jsRecord = parseJsonStrict(*optRaw, szWhat);
        if (!jsRecord.is_object()) return std::nullopt;
        return jsRecord;
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

struct JsonRecord {
    std::string m_strKey;
    Json m_jsRecord;
};

std::vector<JsonRecord> scanRecords(MetaState &meta, const std::string &strPrefix,
                                    const char *szWhat) {
    std::vector<JsonRecord> vRecords;
    for (const MetaState::RawEntry &entry :
         meta.scanGenericWithKeys(MetaState::cfMeta(), strPrefix)) {
        try {
            Json jsRecord = parseJsonStrict(entry.m_strValue, szWhat);
            if (jsRecord.is_object()) {
                vRecords.push_back({entry.m_strKey, std::move(jsRecord)});
            }
        } catch (const std::exception &) {
            // 不可解析的记录不进入列表：读取表示不得把坏记录当成有效业务事实。
            continue;
        }
    }
    return vRecords;
}

// ---- 证据装载（只读 apply/Leader 共用） ----

struct LoadedFeedback {
    Json m_jsRecord;
    std::string m_strFeedbackId;
    uint64_t m_u64Revision = 0;
    std::string m_strEvidenceDigest;
    std::string m_strModelRef;       // 规范化 JSON
    std::string m_strContextMapping;  // 规范化 JSON
    bool m_bPlannable = false;
    std::string m_strDatasetRole;
    std::vector<Json> m_vecAssessments;
};

std::optional<LoadedFeedback> loadFeedback(MetaState &meta, const std::string &strProject,
                                           const std::string &strFeedbackId,
                                           uint64_t u64Revision) {
    if (!validOpaqueId(strFeedbackId) || u64Revision == 0) return std::nullopt;
    const auto optRecord = readRecord(meta, feedbackKey(strProject, strFeedbackId, u64Revision),
                                      "active learning feedback");
    if (!optRecord.has_value()) return std::nullopt;
    LoadedFeedback loaded;
    loaded.m_jsRecord = *optRecord;
    loaded.m_strFeedbackId = strFeedbackId;
    loaded.m_u64Revision = u64Revision;
    loaded.m_strEvidenceDigest = stringField(loaded.m_jsRecord, "evidence_digest");
    const Json jsFeedback = objectField(loaded.m_jsRecord, "feedback");
    loaded.m_strDatasetRole = stringField(jsFeedback, "dataset_role");
    const Json jsModelRef = jsFeedback.value("model_ref", Json());
    loaded.m_strModelRef = jsonHasBusinessValue(jsModelRef) ? canonicalJson(jsModelRef)
                                                            : std::string();
    const Json jsMapping = loaded.m_jsRecord.value("context_mapping_ref", Json());
    loaded.m_strContextMapping = jsonHasBusinessValue(jsMapping) ? canonicalJson(jsMapping)
                                                                 : std::string();
    loaded.m_bPlannable = jsonBoolField(loaded.m_jsRecord, "plannable");
    if (loaded.m_jsRecord.contains("assessments") &&
        loaded.m_jsRecord["assessments"].is_array()) {
        for (const Json &jsAssessment : loaded.m_jsRecord["assessments"]) {
            if (jsAssessment.is_object()) loaded.m_vecAssessments.push_back(jsAssessment);
        }
    }
    return loaded;
}

struct LoadedInventory {
    Json m_jsRecord;
    std::string m_strInventoryId;
    std::string m_strEvidenceDigest;
    std::string m_strReferenceModel;  // 规范化 JSON
    std::string m_strContextMapping;  // 规范化 JSON
};

std::optional<LoadedInventory> loadInventory(MetaState &meta, const std::string &strProject,
                                             const std::string &strInventoryId) {
    if (!validOpaqueId(strInventoryId)) return std::nullopt;
    const auto optRecord = readRecord(meta, inventoryKey(strProject, strInventoryId),
                                      "active learning inventory");
    if (!optRecord.has_value()) return std::nullopt;
    LoadedInventory loaded;
    loaded.m_jsRecord = *optRecord;
    loaded.m_strInventoryId = strInventoryId;
    loaded.m_strEvidenceDigest = stringField(loaded.m_jsRecord, "evidence_digest");
    const Json jsModel = loaded.m_jsRecord.value("reference_model_ref", Json());
    loaded.m_strReferenceModel = jsonHasBusinessValue(jsModel) ? canonicalJson(jsModel)
                                                               : std::string();
    const Json jsMapping = loaded.m_jsRecord.value("context_mapping_ref", Json());
    loaded.m_strContextMapping = jsonHasBusinessValue(jsMapping) ? canonicalJson(jsMapping)
                                                                 : std::string();
    return loaded;
}

std::optional<Json> readPlanState(MetaState &meta, const std::string &strProject,
                                  const std::string &strPlanId) {
    if (!validOpaqueId(strPlanId)) return std::nullopt;
    return readRecord(meta, planStateKey(strProject, strPlanId), "active learning plan state");
}

std::optional<Json> readPlanRevision(MetaState &meta, const std::string &strProject,
                                     const std::string &strPlanId, uint64_t u64Revision) {
    if (!validOpaqueId(strPlanId) || u64Revision == 0) return std::nullopt;
    return readRecord(meta, planRevisionKey(strProject, strPlanId, u64Revision),
                      "active learning plan revision");
}

// 已确认计划正文的固定身份：对不可变修订正文取规范摘要，而不是对选择名单
// selection_digest 取摘要。采集任务来源必须固定"这份计划正文"，不是名单导出物。
std::string planRevisionSha256(const Json &jsPlan) {
    return sha256Hex(canonicalJson(jsPlan));
}

// 某个计划版本是否曾经被确认。不能只看最新 confirmed_revision：历史已确认版本即使后来
// 被更新版本取代，也必须能追加它自己的交接/结果并导出固定身份。
bool planRevisionConfirmed(MetaState &meta, const std::string &strProject,
                           const std::string &strPlanId, uint64_t u64Revision) {
    if (u64Revision == 0) return false;
    for (const JsonRecord &record :
         scanRecords(meta, planEventPrefix(strProject, strPlanId),
                     "active learning plan event")) {
        const Json jsEvent = record.m_jsRecord.value("event", Json::object());
        if (stringField(jsEvent, "type") == "confirmed" &&
            jsonUnsignedField(jsEvent, "revision") == u64Revision) {
            return true;
        }
    }
    return false;
}

std::string planConfirmedAt(MetaState &meta, const std::string &strProject,
                            const std::string &strPlanId, uint64_t u64Revision) {
    for (const JsonRecord &record :
         scanRecords(meta, planEventPrefix(strProject, strPlanId),
                     "active learning plan event")) {
        const Json jsEvent = record.m_jsRecord.value("event", Json::object());
        if (stringField(jsEvent, "type") == "confirmed" &&
            jsonUnsignedField(jsEvent, "revision") == u64Revision) {
            return stringField(jsEvent, "at");
        }
    }
    return std::string();
}

uint64_t latestConfirmedRevision(MetaState &meta, const std::string &strProject,
                                 const std::string &strPlanId, const Json &jsState) {
    uint64_t u64Latest = jsonUnsignedField(jsState, "confirmed_revision");
    for (const JsonRecord &record :
         scanRecords(meta, planEventPrefix(strProject, strPlanId),
                     "active learning plan event")) {
        const Json jsEvent = record.m_jsRecord.value("event", Json::object());
        if (stringField(jsEvent, "type") != "confirmed") continue;
        const uint64_t u64Revision = jsonUnsignedField(jsEvent, "revision");
        if (u64Revision > u64Latest) u64Latest = u64Revision;
    }
    return u64Latest;
}

// 状态按“请求的版本”表达，而不是当前聚合状态：草稿、已确认、被取代、取消。
// 注意：已确认计划修订出新草稿时，聚合状态是 draft，但旧 confirmed_revision 在新的
// 修订被确认前仍是生效版本，不能标成 superseded。
std::string planRevisionStatus(const Json &jsState, uint64_t u64Revision,
                               bool bConfirmed, uint64_t u64LatestConfirmed) {
    if (!bConfirmed) return "draft";
    const std::string strAggregate = stringField(jsState, "status");
    if (u64Revision != u64LatestConfirmed) return "superseded";
    if (strAggregate == "cancelled") return "cancelled";
    if (strAggregate == "confirmed" || strAggregate == "draft") return "confirmed";
    return "superseded";
}

Json boundedArray(const Json &jsValue, std::size_t nMax, bool &bTruncated) {
    bTruncated = false;
    Json jsOut = Json::array();
    if (!jsValue.is_array()) return jsOut;
    const std::size_t nCount = std::min(jsValue.size(), nMax);
    for (std::size_t nIndex = 0; nIndex < nCount; ++nIndex) {
        jsOut.push_back(jsValue[nIndex]);
    }
    bTruncated = jsValue.size() > nMax;
    return jsOut;
}

// 列表中的反馈分组摘要：保留真实指标/缺口，但限制每个条目的大小。
Json feedbackGroupSummary(const Json &jsGroups, bool &bTruncated) {
    bTruncated = false;
    Json jsOut = Json::array();
    if (!jsGroups.is_array()) return jsOut;
    const std::size_t nGroupLimit = 8;
    const std::size_t nMetricLimit = 16;
    const std::size_t nCount = std::min(jsGroups.size(), nGroupLimit);
    for (std::size_t nIndex = 0; nIndex < nCount; ++nIndex) {
        const Json &jsGroup = jsGroups[nIndex];
        if (!jsGroup.is_object()) continue;
        bool bMetricsTruncated = false;
        Json jsSummary = {{"task_id", jsGroup.value("task_id", Json())},
                          {"scene_id", jsGroup.value("scene_id", Json())},
                          {"sample_counts", jsGroup.value("sample_counts", Json())},
                          {"source_conclusion", jsGroup.value("source_conclusion", Json())},
                          {"raw_metrics", boundedArray(jsGroup.value("raw_metrics",
                                                                     Json::array()),
                                                       nMetricLimit,
                                                       bMetricsTruncated)},
                          {"metrics_truncated", bMetricsTruncated},
                          {"case_ref_count", jsonUnsignedField(jsGroup, "case_ref_count")},
                          {"source_report_ref_count",
                           jsonUnsignedField(jsGroup, "source_report_ref_count")}};
        jsOut.push_back(std::move(jsSummary));
    }
    bTruncated = jsGroups.size() > nGroupLimit;
    return jsOut;
}

// ---- apply 上下文 ----

using AlGuardFn = std::function<bool(const std::string &, const Json &)>;

struct AlContext {
    MetaState &m_meta;
    const std::string &m_strProject;
    const std::string &m_strActor;
    const std::string &m_strOperation;
    const std::string &m_strIdempotencyKey;
    const std::string &m_strCreatedAt;
    int64_t m_i64Now = 0;
    AlGuardFn m_fnGuard;
    bool m_bStrictOrderScope = false;
};

bool guardsCurrent(AlContext &ctx, const Json &jsRecord) {
    if (!ctx.m_fnGuard) return false;
    const Json jsGuards = jsRecord.value("guards", Json::object());
    if (!jsGuards.is_object()) return false;
    return ctx.m_fnGuard(ctx.m_strProject, jsGuards);
}

void appendAudit(std::vector<MetaState::RawWrite> &vWrites, const AlContext &ctx,
                 const std::string &strAction, const std::string &strTarget,
                 const Json &jsDetails) {
    Json jsAudit = {{"project_id", ctx.m_strProject},
                    {"actor_id", ctx.m_strActor},
                    {"operation", ctx.m_strOperation},
                    {"action", strAction},
                    {"target", strTarget},
                    {"created_at", ctx.m_strCreatedAt},
                    {"now_ms", ctx.m_i64Now}};
    if (jsDetails.is_object() && !jsDetails.empty()) {
        for (auto iterDetail = jsDetails.begin(); iterDetail != jsDetails.end();
             ++iterDetail) {
            jsAudit[iterDetail.key()] = iterDetail.value();
        }
    }
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(),
        auditKey(ctx.m_strProject, ctx.m_strOperation, ctx.m_strIdempotencyKey),
        dumpJson(jsAudit)));
}

// ---- 选择输入（可信归一化 JSON → 纯策略结构） ----

const char *usageStatusCode(UsageStatus eStatus) {
    switch (eStatus) {
        case UsageStatus::kUsed: return "used";
        case UsageStatus::kNotUsed: return "not_used";
        case UsageStatus::kUnknown: return "unknown";
    }
    return "unknown";
}

const char *dispositionCode(SelectionDisposition eDisposition) {
    switch (eDisposition) {
        case SelectionDisposition::kNotEvaluated: return "not_evaluated";
        case SelectionDisposition::kSelected: return "selected";
        case SelectionDisposition::kReuseRecommended: return "reuse_recommended";
        case SelectionDisposition::kExcluded: return "excluded";
        case SelectionDisposition::kNotSelected: return "not_selected";
    }
    return "not_evaluated";
}

bool parseReviewEligibility(const Json &jsValue, ReviewEligibility &eOut) {
    if (!jsValue.is_string()) return false;
    const std::string strValue = jsValue.get<std::string>();
    if (strValue == "pending_evidence") {
        eOut = ReviewEligibility::kPendingEvidence;
        return true;
    }
    if (strValue == "awaiting_annotation") {
        eOut = ReviewEligibility::kEligibleAwaitingAnnotation;
        return true;
    }
    if (strValue == "approved") {
        eOut = ReviewEligibility::kApproved;
        return true;
    }
    if (strValue == "rejected") {
        eOut = ReviewEligibility::kRejected;
        return true;
    }
    if (strValue == "invalid") {
        eOut = ReviewEligibility::kInvalid;
        return true;
    }
    return false;
}

bool parseEpisodeIdentity(const Json &jsObject, FixedEvidenceIdentity &identity,
                          bool bRequireEpisodeIndex) {
    identity.m_strPackageId = stringField(jsObject, "package_id");
    if (identity.m_strPackageId.empty()) return false;
    uint64_t u64Version = 0;
    if (!jsonUnsigned(jsObject.value("version", Json()), u64Version) || u64Version == 0) {
        return false;
    }
    identity.m_optVersion = u64Version;
    identity.m_strManifestDigest = stringField(jsObject, "manifest_digest");
    if (!isHex64(identity.m_strManifestDigest)) return false;
    if (bRequireEpisodeIndex) {
        uint64_t u64Episode = 0;
        if (!jsonUnsigned(jsObject.value("episode_index", Json()), u64Episode)) return false;
        identity.m_optEpisodeIndex = u64Episode;
    }
    return true;
}

bool parseSelectionInput(const Json &jsSelection, ActiveLearningSelectionInput &input,
                         std::string &strError) {
    if (!jsSelection.is_object()) {
        strError = "selection_input_missing";
        return false;
    }
    bool bProtectedIdentityIncomplete = false;
    const Json jsEpisodes = jsSelection.value("episodes", Json());
    if (!jsEpisodes.is_array()) {
        strError = "selection_episodes_missing";
        return false;
    }
    for (const Json &jsEpisode : jsEpisodes) {
        if (!jsEpisode.is_object()) {
            strError = "selection_episode_invalid";
            return false;
        }
        EpisodeRecord record;
        record.m_strEpisodeId = stringField(jsEpisode, "episode_id");
        record.m_strTaskId = stringField(jsEpisode, "task_id");
        record.m_strSceneId = stringField(jsEpisode, "scene_id");
        record.m_strCollectionBatchId = stringField(jsEpisode, "collection_batch_id");
        record.m_strSourceGroupId = stringField(jsEpisode, "source_group_id");
        if (!validOpaqueId(record.m_strEpisodeId)) {
            strError = "selection_episode_invalid";
            return false;
        }
        const auto iterStarted = jsEpisode.find("started_at");
        if (iterStarted != jsEpisode.end() && iterStarted->is_string()) {
            record.m_optStartedAt = iterStarted->get<std::string>();
        } else if (iterStarted != jsEpisode.end() && !iterStarted->is_null()) {
            strError = "selection_episode_invalid";
            return false;
        }
        if (!parseEpisodeIdentity(objectField(jsEpisode, "original"),
                                  record.m_evidence.m_original, false) ||
            !parseEpisodeIdentity(objectField(jsEpisode, "derived"),
                                  record.m_evidence.m_derived, true)) {
            strError = "selection_episode_invalid";
            return false;
        }
        const Json jsSourceEvidence = objectField(jsEpisode, "source_evidence");
        record.m_evidence.m_sourceEvidence.m_strPath =
            stringField(jsSourceEvidence, "path");
        record.m_evidence.m_sourceEvidence.m_strSha256 =
            stringField(jsSourceEvidence, "sha256");
        if (!parseReviewEligibility(jsEpisode.value("review_eligibility", Json()),
                                    record.m_eReviewEligibility)) {
            strError = "selection_episode_invalid";
            return false;
        }
        // 平台拆分永久保留：映射到该 episode 的精确元组；身份缺失时把隔离范围标为不完整，
        // 而不是合成一个可能碰撞的三元组。
        if (jsonBoolField(jsEpisode, "platform_protected")) {
            if (record.m_strCollectionBatchId.empty() || record.m_strSourceGroupId.empty()) {
                bProtectedIdentityIncomplete = true;
            } else {
                input.m_protected.m_vecProtectedEpisodes.push_back(
                    {record.m_strEpisodeId, record.m_strCollectionBatchId,
                     record.m_strSourceGroupId});
            }
        }
        input.m_vecInventory.push_back(std::move(record));
    }
    const Json jsProtected = jsSelection.value("protected_episodes", Json::array());
    if (!jsProtected.is_array()) {
        strError = "selection_protected_invalid";
        return false;
    }
    for (const Json &jsEpisode : jsProtected) {
        ProtectedEpisodeTuple tuple;
        tuple.m_strEpisodeId = stringField(jsEpisode, "episode_id");
        tuple.m_strCollectionBatchId = stringField(jsEpisode, "collection_batch_id");
        tuple.m_strSourceGroupId = stringField(jsEpisode, "source_group_id");
        // 外部队列签核成员使用权威快照 episode ID（形如 `<package>/<episode>`），
        // 不能套用库存 episode 的不透明 ID 约束；只要求非空、受限且可匹配。
        if (tuple.m_strEpisodeId.empty() || tuple.m_strEpisodeId.size() > 256 ||
            !sp::isValidUtf8(tuple.m_strEpisodeId) ||
            tuple.m_strCollectionBatchId.empty() ||
            tuple.m_strSourceGroupId.empty()) {
            strError = "selection_protected_invalid";
            return false;
        }
        input.m_protected.m_vecProtectedEpisodes.push_back(std::move(tuple));
    }
    const auto fnReadStringSet = [&](const char *szKey,
                                     std::unordered_set<std::string> &setOut) {
        const Json jsItems = jsSelection.value(szKey, Json::array());
        if (!jsItems.is_array()) return false;
        for (const Json &jsItem : jsItems) {
            if (!jsItem.is_string() || jsItem.get<std::string>().empty()) return false;
            setOut.insert(jsItem.get<std::string>());
        }
        return true;
    };
    if (!fnReadStringSet("consumed_episode_ids", input.m_useEvidence.m_setConsumedEpisodeIds) ||
        !fnReadStringSet("consumed_source_group_ids",
                         input.m_useEvidence.m_setConsumedSourceGroupIds)) {
        strError = "selection_consumed_invalid";
        return false;
    }
    input.m_scope.m_bInventoryScanComplete = jsonBoolField(jsSelection, "inventory_complete");
    input.m_scope.m_bIsolationCheckComplete =
        jsonBoolField(jsSelection, "isolation_complete") && !bProtectedIdentityIncomplete;
    input.m_scope.m_bActualTrainUseScopeComplete =
        jsonBoolField(jsSelection, "usage_complete");
    return true;
}

bool loadReservations(MetaState &meta, const std::string &strProject,
                      const std::vector<EpisodeRecord> &vecCandidates,
                      ReservationIndex &reservations) {
    std::set<std::string> setCheckedKeys;
    for (const EpisodeRecord &candidate : vecCandidates) {
        std::vector<std::pair<std::string, bool>> vecKeys;
        vecKeys.emplace_back(reservationEpisodeKey(strProject, candidate.m_strEpisodeId), false);
        if (!candidate.m_strSourceGroupId.empty()) {
            vecKeys.emplace_back(
                reservationSourceKey(strProject, candidate.m_strSourceGroupId), true);
        }
        for (const auto &[strKey, bSourceKey] : vecKeys) {
            if (!setCheckedKeys.insert(strKey).second) continue;
            std::optional<std::string> optRaw;
            try {
                optRaw = meta.getGeneric(MetaState::cfMeta(), strKey);
            } catch (const std::exception &) {
                return false;
            }
            if (!optRaw.has_value()) continue;
            Json jsRecord;
            try {
                jsRecord = parseJsonStrict(*optRaw, "active learning reservation");
            } catch (const std::exception &) {
                return false;
            }
            if (!jsRecord.is_object()) return false;
            const std::string strEpisode = stringField(jsRecord, "episode_id");
            const std::string strSource = stringField(jsRecord, "source_group_id");
            if (strEpisode.empty() || strSource.empty() ||
                (bSourceKey && strSource != candidate.m_strSourceGroupId) ||
                (!bSourceKey && strEpisode != candidate.m_strEpisodeId)) {
                return false;
            }
            reservations.m_setEpisodeIds.insert(strEpisode);
            reservations.m_setSourceGroupIds.insert(strSource);
        }
    }
    return true;
}

// ---- 计划分组归一化 ----

struct GroupRequest {
    std::string m_strTaskId;
    std::string m_strSceneId;
    std::string m_strKind;
    std::string m_strReason;
    Json m_jsAssessment = Json::object();
    uint64_t m_u64PriorityOrder = 0;
    uint64_t m_u64AnnotationQuota = 0;
    uint64_t m_u64RecollectionTarget = 0;
};

std::optional<AlOutcome> parseGroupRequests(const Json &jsGroups,
                                            std::vector<GroupRequest> &vOut) {
    if (!jsGroups.is_array()) {
        return AlOutcome::failure("invalid_request", "groups 必须是数组");
    }
    if (jsGroups.size() > kAlMaxGroups) {
        return AlOutcome::failure("invalid_request", "groups 数量超过上限",
                                  {{"max_groups", kAlMaxGroups}});
    }
    std::set<std::pair<std::string, std::string>> setSeen;
    std::set<uint64_t> setPriorities;
    for (const Json &jsGroup : jsGroups) {
        if (!jsGroup.is_object()) {
            return AlOutcome::failure("invalid_request", "groups 项必须是对象");
        }
        GroupRequest request;
        request.m_strTaskId = stringField(jsGroup, "task_id");
        request.m_strSceneId = stringField(jsGroup, "scene_id");
        if (!validOpaqueId(request.m_strTaskId) || !validOpaqueId(request.m_strSceneId)) {
            return AlOutcome::failure("invalid_request", "task_id/scene_id 无效");
        }
        if (!setSeen.emplace(request.m_strTaskId, request.m_strSceneId).second) {
            return AlOutcome::failure("invalid_request", "同一任务/场景重复",
                                      {{"task_id", request.m_strTaskId},
                                       {"scene_id", request.m_strSceneId}});
        }
        request.m_jsAssessment = objectField(jsGroup, "assessment");
        request.m_strKind = stringField(request.m_jsAssessment, "kind");
        request.m_strReason = stringField(request.m_jsAssessment, "reason");
        if (!assessmentKinds().contains(request.m_strKind)) {
            return AlOutcome::failure("invalid_request", "assessment.kind 不受支持",
                                      {{"kind", request.m_strKind}});
        }
        if (request.m_strReason.empty() || request.m_strReason.size() > kAlMaxReasonBytes) {
            return AlOutcome::failure("invalid_request", "assessment.reason 必填");
        }
        if (!jsonUnsigned(jsGroup.value("priority_order", Json()), request.m_u64PriorityOrder) ||
            request.m_u64PriorityOrder == 0) {
            return AlOutcome::failure("invalid_request", "priority_order 必须是正整数");
        }
        if (!setPriorities.insert(request.m_u64PriorityOrder).second) {
            return AlOutcome::failure("invalid_request", "priority_order 重复",
                                      {{"priority_order", request.m_u64PriorityOrder}});
        }
        if (!jsonUnsigned(jsGroup.value("annotation_quota", Json()),
                          request.m_u64AnnotationQuota) ||
            !jsonUnsigned(jsGroup.value("recollection_target", Json()),
                          request.m_u64RecollectionTarget)) {
            return AlOutcome::failure("invalid_request", "额度必须是非负整数");
        }
        // 非 weak/regressed 只产生补验证/未知建议，不得借额度改写成选择或复采目标。
        if (request.m_strKind != "weak" && request.m_strKind != "regressed" &&
            (request.m_u64AnnotationQuota != 0 || request.m_u64RecollectionTarget != 0)) {
            return AlOutcome::failure(
                "assessment_not_supported", "insufficient_evidence/not_evaluated 不能设置额度",
                {{"task_id", request.m_strTaskId}, {"scene_id", request.m_strSceneId}});
        }
        vOut.push_back(std::move(request));
    }
    return std::nullopt;
}

// 人工 assessment 由计划正文携带（操作者已认证），状态只校验它是否被固定、可规划的
// 报告分组支撑。weak/regressed 必须有匹配任务/场景的可规划报告；regressed 还必须给出
// 可比较的固定依据，口径无法证明时失败关闭。
bool feedbackHasGroup(const LoadedFeedback &feedback, const std::string &strTask,
                      const std::string &strScene) {
    const Json jsGroups = feedback.m_jsRecord.value("groups", Json::array());
    if (!jsGroups.is_array()) return false;
    for (const Json &jsGroup : jsGroups) {
        if (stringField(jsGroup, "task_id") == strTask &&
            stringField(jsGroup, "scene_id") == strScene) {
            return true;
        }
    }
    return false;
}

// 比较协议只看指标定义（name/unit/direction/counting_unit/分子分母是否声明），不看具体
// 数值、观察批次或模型身份：跨模型回归允许，指标口径不一致则不可比较。空指标集合失败关闭。
Json metricProtocolSignature(const LoadedFeedback &feedback, const std::string &strTask,
                             const std::string &strScene, bool &bOk) {
    bOk = false;
    const Json jsGroups = feedback.m_jsRecord.value("groups", Json::array());
    if (!jsGroups.is_array()) return Json::array();
    for (const Json &jsGroup : jsGroups) {
        if (stringField(jsGroup, "task_id") != strTask ||
            stringField(jsGroup, "scene_id") != strScene) {
            continue;
        }
        const Json jsMetrics = jsGroup.value("raw_metrics", Json::array());
        if (!jsMetrics.is_array() || jsMetrics.empty()) return Json::array();
        std::map<std::string, Json> mapMetrics;
        for (const Json &jsMetric : jsMetrics) {
            const std::string strName = stringField(jsMetric, "name");
            if (strName.empty() || mapMetrics.contains(strName)) return Json::array();
            mapMetrics[strName] = Json{{"name", strName},
                                       {"unit", stringField(jsMetric, "unit")},
                                       {"direction", stringField(jsMetric, "direction")},
                                       {"counting_unit",
                                        stringField(jsMetric, "counting_unit")},
                                       {"declares_numerator",
                                        !jsMetric.value("numerator", Json()).is_null()},
                                       {"declares_denominator",
                                        !jsMetric.value("denominator", Json()).is_null()}};
        }
        Json jsOut = Json::array();
        for (const auto &[strKey, jsMetric] : mapMetrics) {
            (void)strKey;
            jsOut.push_back(jsMetric);
        }
        bOk = true;
        return jsOut;
    }
    return Json::array();
}

bool sameFixedRefFields(const Json &jsLeft, const Json &jsRight) {
    if (!jsLeft.is_object() || !jsRight.is_object()) return false;
    if (stringField(jsLeft, "package_id") != stringField(jsRight, "package_id") ||
        jsonUnsignedField(jsLeft, "version") != jsonUnsignedField(jsRight, "version") ||
        stringField(jsLeft, "manifest_digest") !=
            stringField(jsRight, "manifest_digest") ||
        stringField(jsLeft, "path") != stringField(jsRight, "path") ||
        stringField(jsLeft, "sha256") != stringField(jsRight, "sha256")) {
        return false;
    }
    return !stringField(jsLeft, "package_id").empty() &&
           !stringField(jsLeft, "path").empty() &&
           isHex64(stringField(jsLeft, "manifest_digest")) &&
           isHex64(stringField(jsLeft, "sha256"));
}

// 验证固定验证成员表是否被库存隔离声明精确覆盖：data_ref.members_ref 必须与某条
// isolation.datasets[].dataset_ref 的五个固定字段逐项相等。只有 proven membership 才
// 支持正额度选择；缺声明/不可读/子集不一致都不能静默当作已覆盖。
bool feedbackMembershipProtected(const LoadedFeedback &feedback,
                                 const LoadedInventory &inventory) {
    const Json jsFeedback = objectField(feedback.m_jsRecord, "feedback");
    const Json jsDataRef = objectField(jsFeedback, "data_ref");
    const Json jsMembersRef = objectField(jsDataRef, "members_ref");
    if (jsMembersRef.empty()) return stringField(jsFeedback, "source_kind") != "offline_validation";
    const Json jsRecord = objectField(inventory.m_jsRecord, "record");
    const Json jsIsolation = objectField(jsRecord, "isolation");
    const auto iterDatasets = jsIsolation.find("datasets");
    if (iterDatasets == jsIsolation.end() || !iterDatasets->is_array()) return false;
    for (const Json &jsDataset : *iterDatasets) {
        const Json jsDatasetRef = objectField(jsDataset, "dataset_ref");
        if (sameFixedRefFields(jsMembersRef, jsDatasetRef)) return true;
    }
    return false;
}

std::optional<AlOutcome> validateRegressionComparison(AlContext &ctx,
                                                      const LoadedFeedback &feedback,
                                                      const Json &jsCompareTo,
                                                      const GroupRequest &group) {
    const std::string strCompareId = stringField(jsCompareTo, "feedback_id");
    uint64_t u64CompareRevision = 0;
    if (!jsCompareTo.is_object() || !validOpaqueId(strCompareId) ||
        !jsonUnsigned(jsCompareTo.value("revision", Json()), u64CompareRevision) ||
        u64CompareRevision == 0) {
        return AlOutcome::failure("invalid_request", "regressed 必须提供 compare_to",
                                  {{"task_id", group.m_strTaskId},
                                   {"scene_id", group.m_strSceneId}});
    }
    const auto optCompare =
        loadFeedback(ctx.m_meta, ctx.m_strProject, strCompareId, u64CompareRevision);
    if (!optCompare.has_value()) {
        return AlOutcome::failure("not_found", "比较依据报告不存在",
                                  {{"feedback_id", strCompareId},
                                   {"revision", u64CompareRevision}});
    }
    if (!guardsCurrent(ctx, optCompare->m_jsRecord)) {
        return AlOutcome::failure("evidence_unavailable", "比较依据报告守卫已失效",
                                  {{"feedback_id", strCompareId},
                                   {"revision", u64CompareRevision}});
    }
    const std::string strCompareSource =
        stringField(objectField(optCompare->m_jsRecord, "feedback"), "source_kind");
    bool bCurrentProtocolOk = false;
    bool bCompareProtocolOk = false;
    const Json jsCurrentProtocol = metricProtocolSignature(feedback, group.m_strTaskId,
                                                           group.m_strSceneId,
                                                           bCurrentProtocolOk);
    const Json jsCompareProtocol = metricProtocolSignature(*optCompare, group.m_strTaskId,
                                                           group.m_strSceneId,
                                                           bCompareProtocolOk);
    const Json jsProtocolA = feedback.m_jsRecord.value("comparison", Json());
    const Json jsProtocolB = optCompare->m_jsRecord.value("comparison", Json());
    const bool bDeclaredProtocolConsistent =
        (!jsonHasBusinessValue(jsProtocolA) && !jsonHasBusinessValue(jsProtocolB)) ||
        (jsonHasBusinessValue(jsProtocolA) && jsonHasBusinessValue(jsProtocolB) &&
         canonicalJson(jsProtocolA) == canonicalJson(jsProtocolB));
    // 固定计算协议（evaluation_config_ref）若声明就必须两侧一致；一侧声明、另一侧缺失
    // 同样不可比较，失败关闭。
    const Json jsEvalConfigA =
        objectField(feedback.m_jsRecord, "feedback").value("evaluation_config_ref", Json());
    const Json jsEvalConfigB =
        objectField(optCompare->m_jsRecord, "feedback").value("evaluation_config_ref", Json());
    const bool bEvalConfigConsistent =
        (!jsonHasBusinessValue(jsEvalConfigA) && !jsonHasBusinessValue(jsEvalConfigB)) ||
        (jsonHasBusinessValue(jsEvalConfigA) && jsonHasBusinessValue(jsEvalConfigB) &&
         canonicalJson(jsEvalConfigA) == canonicalJson(jsEvalConfigB));
    if (!optCompare->m_bPlannable ||
        optCompare->m_strDatasetRole != feedback.m_strDatasetRole ||
        optCompare->m_strContextMapping.empty() ||
        optCompare->m_strContextMapping != feedback.m_strContextMapping ||
        strCompareSource !=
            stringField(objectField(feedback.m_jsRecord, "feedback"), "source_kind") ||
        !bCurrentProtocolOk || !bCompareProtocolOk ||
        canonicalJson(jsCurrentProtocol) != canonicalJson(jsCompareProtocol) ||
        !bDeclaredProtocolConsistent || !bEvalConfigConsistent) {
        return AlOutcome::failure(
            "assessment_not_supported", "比较依据的固定口径不一致或不可验证",
            {{"task_id", group.m_strTaskId}, {"scene_id", group.m_strSceneId}});
    }
    return std::nullopt;
}

std::optional<AlOutcome> validateGroupAssessment(
    AlContext &ctx, const std::vector<LoadedFeedback> &vFeedback, const GroupRequest &group) {
    if (group.m_strKind != "weak" && group.m_strKind != "regressed") {
        // 无验证覆盖/证据不足只给补验证或未知建议，不声称已确认薄弱项。
        return std::nullopt;
    }
    const LoadedFeedback *pMatched = nullptr;
    for (const LoadedFeedback &feedback : vFeedback) {
        if (feedback.m_bPlannable &&
            feedbackHasGroup(feedback, group.m_strTaskId, group.m_strSceneId)) {
            pMatched = &feedback;
            break;
        }
    }
    if (pMatched == nullptr) {
        return AlOutcome::failure(
            "assessment_not_supported", "weak/regressed 缺少可规划的对应报告分组",
            {{"task_id", group.m_strTaskId},
             {"scene_id", group.m_strSceneId},
             {"kind", group.m_strKind}});
    }
    if (group.m_strKind == "regressed") {
        return validateRegressionComparison(
            ctx, *pMatched, objectField(group.m_jsAssessment, "compare_to"), group);
    }
    return std::nullopt;
}

// 交接必须携带精确的原始/派生/来源证据闭包，不能只给 episode ID；固定库存引用
// 是补充，不替代逐条版本。
Json episodeEvidenceJson(const EpisodeRecord *pEpisode) {
    if (pEpisode == nullptr) return Json::object();
    const auto fnIdentity = [](const FixedEvidenceIdentity &identity,
                               bool bDerived) -> Json {
        Json jsIdentity = {{"package_id", identity.m_strPackageId},
                           {"manifest_digest", identity.m_strManifestDigest}};
        if (identity.m_optVersion.has_value()) jsIdentity["version"] = *identity.m_optVersion;
        if (bDerived && identity.m_optEpisodeIndex.has_value()) {
            jsIdentity["episode_index"] = *identity.m_optEpisodeIndex;
        }
        return jsIdentity;
    };
    return {{"original", fnIdentity(pEpisode->m_evidence.m_original, false)},
            {"derived", fnIdentity(pEpisode->m_evidence.m_derived, true)},
            {"source_evidence",
             {{"path", pEpisode->m_evidence.m_sourceEvidence.m_strPath},
              {"sha256", pEpisode->m_evidence.m_sourceEvidence.m_strSha256}}}};
}

const EpisodeRecord *episodeAt(const std::vector<EpisodeRecord> &vEpisodes,
                               std::size_t nIndex) {
    if (nIndex >= vEpisodes.size()) return nullptr;
    return &vEpisodes[nIndex];
}

Json selectionItemJson(const SelectionItem &item,
                       const std::vector<EpisodeRecord> &vEpisodes) {
    Json jsItem = {{"episode_id", item.m_strEpisodeId},
                   {"collection_batch_id", item.m_strCollectionBatchId},
                   {"source_group_id", item.m_strSourceGroupId},
                   {"disposition", dispositionCode(item.m_eDisposition)},
                   {"reason", item.m_strReason},
                   {"usage_status", usageStatusCode(item.m_eUsageStatus)}};
    const Json jsEvidence = episodeEvidenceJson(episodeAt(vEpisodes, item.m_nRecordIndex));
    if (!jsEvidence.empty()) jsItem["evidence"] = jsEvidence;
    return jsItem;
}

Json selectedEpisodeJson(const SelectedEpisode &selected,
                         const std::vector<EpisodeRecord> &vEpisodes) {
    Json jsSelected = {{"episode_id", selected.m_strEpisodeId},
                       {"collection_batch_id", selected.m_strCollectionBatchId},
                       {"source_group_id", selected.m_strSourceGroupId},
                       {"selection_rank", selected.m_u64SelectionRank},
                       {"reason", selected.m_strReason},
                       {"usage_status", usageStatusCode(selected.m_eUsageStatus)}};
    if (selected.m_optStartedAt.has_value()) jsSelected["started_at"] = *selected.m_optStartedAt;
    jsSelected["evidence"] = episodeEvidenceJson(episodeAt(vEpisodes, selected.m_nRecordIndex));
    return jsSelected;
}

Json reuseJson(const ReuseRecommendation &reuse,
               const std::vector<EpisodeRecord> &vEpisodes) {
    return {{"episode_id", reuse.m_strEpisodeId},
            {"collection_batch_id", reuse.m_strCollectionBatchId},
            {"source_group_id", reuse.m_strSourceGroupId},
            {"reason", reuse.m_strReason},
            {"usage_status", usageStatusCode(reuse.m_eUsageStatus)},
            {"evidence", episodeEvidenceJson(episodeAt(vEpisodes, reuse.m_nRecordIndex))}};
}

Json buildPlanGroups(const std::vector<GroupRequest> &vGroups,
                     const ActiveLearningSelectionPlan &selection,
                     const std::vector<EpisodeRecord> &vEpisodes,
                     std::string &strDigestInput) {
    Json jsGroups = Json::array();
    Json jsDigest = Json::array();
    for (std::size_t nIndex = 0; nIndex < vGroups.size(); ++nIndex) {
        const GroupRequest &request = vGroups[nIndex];
        const AnnotationGroupSelection *pSelection = nullptr;
        if (nIndex < selection.m_vecGroups.size()) pSelection = &selection.m_vecGroups[nIndex];
        Json jsGroup = {{"task_id", request.m_strTaskId},
                        {"scene_id", request.m_strSceneId},
                        {"assessment", request.m_jsAssessment},
                        {"priority_order", request.m_u64PriorityOrder},
                        {"annotation_quota", request.m_u64AnnotationQuota},
                        {"recollection_target", request.m_u64RecollectionTarget}};
        std::string strGroupStatus = "inventory_scope_incomplete";
        Json jsSelected = Json::array();
        Json jsReuse = Json::array();
        Json jsExclusions = Json::array();
        uint64_t u64SelectedCount = 0;
        Json jsShortfall = nullptr;
        if (pSelection != nullptr) {
            strGroupStatus = groupStatusCode(pSelection->m_eStatus);
            for (const SelectedEpisode &selected : pSelection->m_vecSelected) {
                jsSelected.push_back(selectedEpisodeJson(selected, vEpisodes));
            }
            for (const ReuseRecommendation &reuse : pSelection->m_vecReuseRecommendations) {
                jsReuse.push_back(reuseJson(reuse, vEpisodes));
            }
            for (const SelectionItem &item : pSelection->m_vecItems) {
                if (item.m_eDisposition == SelectionDisposition::kSelected ||
                    item.m_eDisposition == SelectionDisposition::kReuseRecommended) {
                    continue;
                }
                jsExclusions.push_back(selectionItemJson(item, vEpisodes));
            }
            u64SelectedCount = pSelection->m_u64SelectedCount;
            if (pSelection->m_optAnnotationShortfall.has_value()) {
                jsShortfall = *pSelection->m_optAnnotationShortfall;
            }
        }
        jsGroup["status"] = strGroupStatus;
        jsGroup["selected"] = std::move(jsSelected);
        jsGroup["reuse_recommendations"] = std::move(jsReuse);
        jsGroup["exclusions"] = std::move(jsExclusions);
        jsGroup["selected_count"] = u64SelectedCount;
        jsGroup["annotation_shortfall"] = jsShortfall;
        jsDigest.push_back({{"task_id", request.m_strTaskId},
                            {"scene_id", request.m_strSceneId},
                            {"selected", jsGroup["selected"]}});
        jsGroups.push_back(std::move(jsGroup));
    }
    strDigestInput = canonicalJson(jsDigest);
    return jsGroups;
}

// ---- 反馈引用 ----

struct FeedbackRef {
    std::string m_strFeedbackId;
    uint64_t m_u64Revision = 0;
};

std::optional<AlOutcome> parseFeedbackRefs(const Json &jsRefs,
                                           std::vector<FeedbackRef> &vRefs) {
    if (!jsRefs.is_array()) {
        return AlOutcome::failure("invalid_request", "feedback_refs 必须是数组");
    }
    if (jsRefs.size() > kAlMaxFeedbackRefs) {
        return AlOutcome::failure("invalid_request", "feedback_refs 数量超过上限",
                                  {{"max_refs", kAlMaxFeedbackRefs}});
    }
    std::set<std::pair<std::string, uint64_t>> setSeen;
    for (const Json &jsRef : jsRefs) {
        if (!jsRef.is_object()) {
            return AlOutcome::failure("invalid_request", "feedback_refs 项必须是对象");
        }
        FeedbackRef ref;
        ref.m_strFeedbackId = stringField(jsRef, "feedback_id");
        if (!validOpaqueId(ref.m_strFeedbackId) ||
            !jsonUnsigned(jsRef.value("revision", Json()), ref.m_u64Revision) ||
            ref.m_u64Revision == 0) {
            return AlOutcome::failure("invalid_request", "feedback_refs 项身份无效");
        }
        if (!setSeen.emplace(ref.m_strFeedbackId, ref.m_u64Revision).second) {
            return AlOutcome::failure("invalid_request", "feedback_refs 重复",
                                      {{"feedback_id", ref.m_strFeedbackId},
                                       {"revision", ref.m_u64Revision}});
        }
        vRefs.push_back(std::move(ref));
    }
    return std::nullopt;
}

std::vector<FeedbackRef> feedbackRefsFromPlan(const Json &jsPlan) {
    std::vector<FeedbackRef> vRefs;
    const Json jsRefs = jsPlan.value("feedback_refs", Json::array());
    if (!jsRefs.is_array()) return vRefs;
    for (const Json &jsRef : jsRefs) {
        FeedbackRef ref;
        ref.m_strFeedbackId = stringField(jsRef, "feedback_id");
        if (!jsonUnsigned(jsRef.value("revision", Json()), ref.m_u64Revision)) continue;
        if (!ref.m_strFeedbackId.empty() && ref.m_u64Revision != 0) {
            vRefs.push_back(ref);
        }
    }
    return vRefs;
}

std::vector<FeedbackRef> compareRefsFromPlan(const Json &jsPlan) {
    std::vector<FeedbackRef> vRefs;
    std::set<std::pair<std::string, uint64_t>> setSeen;
    const Json jsGroups = jsPlan.value("groups", Json::array());
    if (!jsGroups.is_array()) return vRefs;
    for (const Json &jsGroup : jsGroups) {
        const Json jsCompareTo =
            objectField(objectField(jsGroup, "assessment"), "compare_to");
        FeedbackRef ref;
        ref.m_strFeedbackId = stringField(jsCompareTo, "feedback_id");
        if (!jsonUnsigned(jsCompareTo.value("revision", Json()), ref.m_u64Revision)) continue;
        if (!validOpaqueId(ref.m_strFeedbackId) || ref.m_u64Revision == 0) continue;
        if (setSeen.emplace(ref.m_strFeedbackId, ref.m_u64Revision).second) {
            vRefs.push_back(std::move(ref));
        }
    }
    return vRefs;
}

std::vector<GroupRequest> groupRequestsFromPlan(const Json &jsPlan) {
    std::vector<GroupRequest> vGroups;
    const Json jsGroups = jsPlan.value("groups", Json::array());
    if (!jsGroups.is_array()) return vGroups;
    for (const Json &jsGroup : jsGroups) {
        GroupRequest request;
        request.m_strTaskId = stringField(jsGroup, "task_id");
        request.m_strSceneId = stringField(jsGroup, "scene_id");
        request.m_jsAssessment = objectField(jsGroup, "assessment");
        request.m_strKind = stringField(request.m_jsAssessment, "kind");
        request.m_strReason = stringField(request.m_jsAssessment, "reason");
        if (!jsonUnsigned(jsGroup.value("priority_order", Json()), request.m_u64PriorityOrder) ||
            !jsonUnsigned(jsGroup.value("annotation_quota", Json()),
                          request.m_u64AnnotationQuota) ||
            !jsonUnsigned(jsGroup.value("recollection_target", Json()),
                          request.m_u64RecollectionTarget)) {
            return {};
        }
        if (jsGroup.contains("condition_ref")) return {};
        vGroups.push_back(std::move(request));
    }
    return vGroups;
}

// ---- 固定复采提案（cv41） ----

// 固定提案引用的请求正文必须与只读预览入口完全一致：只允许四个字段，避免把计划
// 正文里的其它决定夹带进预览重算。
bool validProposalPreviewRequest(const Json &jsPreview) {
    if (!jsPreview.is_object() || jsPreview.size() != 4) return false;
    if (!jsPreview.contains("feedback_ref") || !jsPreview.contains("input_artifact") ||
        !jsPreview.contains("policy_ref") || !jsPreview.contains("inventory_id")) {
        return false;
    }
    const Json &jsFeedbackRef = jsPreview["feedback_ref"];
    if (!jsFeedbackRef.is_object() || jsFeedbackRef.size() != 2) return false;
    uint64_t u64Revision = 0;
    if (!validOpaqueId(stringField(jsFeedbackRef, "feedback_id")) ||
        !jsonUnsigned(jsFeedbackRef.value("revision", Json()), u64Revision) ||
        u64Revision == 0) {
        return false;
    }
    if (!validArtifactShape(jsPreview["input_artifact"]) ||
        !validArtifactShape(jsPreview["policy_ref"]) ||
        !validOpaqueId(stringField(jsPreview, "inventory_id"))) {
        return false;
    }
    return true;
}

bool parseProposalRef(const Json &jsRef, Json &jsPreviewOut, std::string &strDigestOut) {
    jsPreviewOut = Json();
    strDigestOut.clear();
    if (!jsRef.is_object() || jsRef.size() != 2 || !jsRef.contains("preview") ||
        !jsRef.contains("proposal_digest")) {
        return false;
    }
    const Json &jsPreview = jsRef["preview"];
    const Json &jsDigest = jsRef["proposal_digest"];
    if (!validProposalPreviewRequest(jsPreview) || !jsDigest.is_string()) return false;
    strDigestOut = jsDigest.get<std::string>();
    if (!isHex64(strDigestOut)) return false;
    jsPreviewOut = jsPreview;
    return true;
}

const Json *proposalPreviewGroup(const Json &jsPreview, const std::string &strTask,
                                 const std::string &strScene) {
    const auto iterGroups = jsPreview.find("groups");
    if (iterGroups == jsPreview.end() || !iterGroups->is_array()) return nullptr;
    for (const Json &jsGroup : *iterGroups) {
        if (jsGroup.is_object() && stringField(jsGroup, "task_id") == strTask &&
            stringField(jsGroup, "scene_id") == strScene) {
            return &jsGroup;
        }
    }
    return nullptr;
}

// 核对预览输出中的分组确实是可承接的薄弱新采建议，并固定分组摘要。
std::optional<AlOutcome> validatePreviewProposalGroup(const Json &jsGroup,
                                                      const std::string &strDigest) {
    const std::string strGroupDigest = stringField(jsGroup, "proposal_digest");
    if (!isHex64(strGroupDigest) || strGroupDigest != strDigest) {
        return AlOutcome::failure("invalid_evidence", "提案摘要与复采预览分组不一致");
    }
    const std::string strDecision = stringField(jsGroup, "decision");
    if (strDecision != "recollect_demo" && strDecision != "annotate_existing") {
        return AlOutcome::failure("evidence_changed", "固定提案已不是可承接的建议");
    }
    if (!jsonBoolField(jsGroup, "weak")) {
        return AlOutcome::failure("invalid_evidence", "固定提案分组不是薄弱分组");
    }
    const Json jsCounts = objectField(jsGroup, "counts");
    if (strDecision == "annotate_existing") {
        // 待标注库存建议不消耗新采额度，但必须至少存在一个可用的待标注候选。
        uint64_t u64Pending = 0;
        if (!jsonUnsigned(jsCounts.value("pending_annotation_sources", Json()), u64Pending) ||
            u64Pending == 0) {
            return AlOutcome::failure("invalid_evidence", "固定提案缺少待标注来源");
        }
        const Json jsInventory = objectField(jsGroup, "inventory");
        const auto iterCandidates = jsInventory.find("pending_annotation_candidates");
        if (iterCandidates == jsInventory.end() || !iterCandidates->is_array() ||
            iterCandidates->empty()) {
            return AlOutcome::failure("invalid_evidence", "固定提案缺少待标注候选证据");
        }
        return std::nullopt;
    }
    if (!jsonBoolField(jsGroup, "can_generate_request")) {
        return AlOutcome::failure("evidence_changed", "固定提案已不是可承接的新采建议");
    }
    uint64_t u64Suggested = 0;
    if (!jsonUnsigned(jsCounts.value("suggested_new_qualified_count", Json()),
                      u64Suggested) ||
        u64Suggested == 0) {
        return AlOutcome::failure("invalid_evidence", "固定提案缺少正的建议新增数量");
    }
    const Json jsAcquisition = objectField(jsGroup, "acquisition_spec");
    const std::string strInstruction = stringField(jsAcquisition, "instruction");
    if (strInstruction.empty() || strInstruction.size() > kAlMaxReasonBytes) {
        return AlOutcome::failure("invalid_evidence", "固定提案缺少可执行采集指令");
    }
    return std::nullopt;
}

Json proposalBindingFromGroup(const Json &jsPreview, const Json &jsGroup,
                              uint64_t u64Target, uint64_t u64AnnotationQuota) {
    const Json jsCounts = objectField(jsGroup, "counts");
    const Json jsAcquisition = objectField(jsGroup, "acquisition_spec");
    if (stringField(jsGroup, "decision") != "annotate_existing") {
        // cv41 复采绑定保持历史 8 字段形状；不得加入 cv43 的待标注字段，
        // 否则历史草稿确认与 plan_ref 协议会被静默改变。
        return Json{{"task_id", stringField(jsGroup, "task_id")},
                    {"scene_id", stringField(jsGroup, "scene_id")},
                    {"proposal_digest", stringField(jsGroup, "proposal_digest")},
                    {"input_digest", stringField(jsGroup, "input_digest")},
                    {"observed_state_digest",
                     stringField(jsPreview, "observed_state_digest")},
                    {"suggested_new_qualified_count",
                     jsonUnsignedField(jsCounts, "suggested_new_qualified_count")},
                    {"instruction", stringField(jsAcquisition, "instruction")},
                    {"recollection_target", u64Target}};
    }
    // cv43 待标注绑定是独立扩展形状；旧 cv41 永远不产生、也不接受这些字段。
    return Json{{"task_id", stringField(jsGroup, "task_id")},
                {"scene_id", stringField(jsGroup, "scene_id")},
                {"recommendation_kind", "annotation"},
                {"proposal_digest", stringField(jsGroup, "proposal_digest")},
                {"input_digest", stringField(jsGroup, "input_digest")},
                {"observed_state_digest",
                 stringField(jsPreview, "observed_state_digest")},
                {"suggested_new_qualified_count",
                 jsonUnsignedField(jsCounts, "suggested_new_qualified_count")},
                {"suggested_annotation_count",
                 jsonUnsignedField(jsCounts, "pending_annotation_sources")},
                {"annotation_quota", u64AnnotationQuota},
                {"instruction", std::string()},
                {"recollection_target", u64Target}};
}

// 固定提案只能承接一个正目标的薄弱任务×场景分组；目标必须由负责人在建议数量内
// 明确给出，待标注额度必须为 0，且反馈/库存必须与预览请求完全一致。
std::optional<AlOutcome> validateProposalForPlan(
    const Json &jsProposalRef, const Json &jsBinding, const std::string &strInventoryId,
    const std::vector<FeedbackRef> &vRefs, const std::vector<GroupRequest> &vGroups,
    bool bAnnotationProposalOp) {
    Json jsPreview;
    std::string strDigest;
    if (!parseProposalRef(jsProposalRef, jsPreview, strDigest)) {
        return AlOutcome::failure("invalid_evidence", "固定提案引用不完整或格式无效");
    }
    if (!jsBinding.is_object() || jsBinding.empty()) {
        return AlOutcome::failure("invalid_evidence", "缺少服务端生成的提案绑定");
    }
    static const std::set<std::string> s_setBindingFields = {
        "task_id",          "scene_id",
        "recommendation_kind", "proposal_digest",  "input_digest",
        "observed_state_digest", "suggested_new_qualified_count",
        "suggested_annotation_count", "annotation_quota",
        "instruction",      "recollection_target"};
    for (auto iterField = jsBinding.begin(); iterField != jsBinding.end(); ++iterField) {
        if (!s_setBindingFields.contains(iterField.key())) {
            return AlOutcome::failure("invalid_evidence", "提案绑定包含未知字段",
                                      {{"field", iterField.key()}});
        }
    }
    const std::string strTask = stringField(jsBinding, "task_id");
    const std::string strScene = stringField(jsBinding, "scene_id");
    const std::string strProposalDigest = stringField(jsBinding, "proposal_digest");
    const std::string strInputDigest = stringField(jsBinding, "input_digest");
    const std::string strObservedDigest = stringField(jsBinding, "observed_state_digest");
    const std::string strInstruction = stringField(jsBinding, "instruction");
    uint64_t u64Suggested = 0;
    uint64_t u64SuggestedAnnotation = 0;
    uint64_t u64BindingQuota = 0;
    uint64_t u64BindingTarget = 0;
    if (!validOpaqueId(strTask) || !validOpaqueId(strScene) ||
        !isHex64(strProposalDigest) || strProposalDigest != strDigest ||
        !isHex64(strInputDigest) ||
        (!strObservedDigest.empty() && !isHex64(strObservedDigest)) ||
        !jsonUnsigned(jsBinding.value("suggested_new_qualified_count", Json()),
                      u64Suggested) ||
        !jsonUnsigned(jsBinding.value("recollection_target", Json()), u64BindingTarget) ||
        strInstruction.size() > kAlMaxReasonBytes) {
        return AlOutcome::failure("invalid_evidence", "提案绑定字段不完整或无效");
    }
    // cv41 复采绑定必须保持历史 8 字段形状：不得携带 pending annotation 的
    // recommendation_kind/suggested_annotation_count/annotation_quota。cv43 才使用
    // 扩展形状，并只接受 annotation。
    static const std::set<std::string> s_setAnnotationBindingFields = {
        "recommendation_kind", "suggested_annotation_count", "annotation_quota"};
    if (bAnnotationProposalOp) {
        if (stringField(jsBinding, "recommendation_kind") != "annotation" ||
            !jsonUnsigned(jsBinding.value("suggested_annotation_count", Json()),
                          u64SuggestedAnnotation) ||
            !jsonUnsigned(jsBinding.value("annotation_quota", Json()), u64BindingQuota)) {
            return AlOutcome::failure("invalid_evidence",
                                      "待标注提案绑定形状不完整");
        }
    } else {
        for (const std::string &strField : s_setAnnotationBindingFields) {
            if (jsBinding.contains(strField)) {
                return AlOutcome::failure(
                    "invalid_evidence", "复采提案绑定必须保持历史 8 字段形状",
                    {{"field", strField}});
            }
        }
    }
    const std::string strRecommendationKind =
        bAnnotationProposalOp ? std::string("annotation")
                              : std::string("recollection");
    if (vGroups.size() != 1) {
        return AlOutcome::failure("invalid_evidence", "一个固定提案只能承接一个任务×场景分组");
    }
    const GroupRequest &group = vGroups.front();
    if (group.m_strTaskId != strTask || group.m_strSceneId != strScene) {
        return AlOutcome::failure("invalid_evidence", "提案绑定与计划分组不一致",
                                  {{"task_id", group.m_strTaskId},
                                   {"scene_id", group.m_strSceneId}});
    }
    if (group.m_strKind != "weak" || group.m_strReason.empty() ||
        group.m_strReason.size() > kAlMaxReasonBytes) {
        return AlOutcome::failure("invalid_evidence", "固定提案只承接带理由的薄弱分组");
    }
    // proposal_ref 保存的是四字段请求；预览分组由 Leader 重算，apply 用已核验边界与绑定裁决。
    if (strRecommendationKind == "annotation") {
        // 待标注建议固定 0 复采目标，额度在建议候选数以内且由负责人显式决定。
        if (group.m_u64RecollectionTarget != 0 || u64BindingTarget != 0 ||
            u64Suggested != 0 || u64SuggestedAnnotation == 0 ||
            group.m_u64AnnotationQuota == 0 ||
            group.m_u64AnnotationQuota != u64BindingQuota ||
            u64BindingQuota > u64SuggestedAnnotation ||
            !strInstruction.empty()) {
            return AlOutcome::failure("invalid_evidence",
                                      "待标注提案目标或额度与固定预览不一致");
        }
    } else {
        // 复采建议保持原有契约：正目标且不超过建议新增数量，待标注额度必须为 0。
        if (u64Suggested == 0 ||
            group.m_u64RecollectionTarget == 0 ||
            group.m_u64RecollectionTarget > u64Suggested ||
            group.m_u64RecollectionTarget != u64BindingTarget ||
            group.m_u64AnnotationQuota != 0 || u64BindingQuota != 0 ||
            strInstruction.empty()) {
            return AlOutcome::failure("invalid_evidence",
                                      "复采提案目标或额度与固定预览不一致");
        }
    }
    if (vRefs.size() != 1) {
        return AlOutcome::failure("invalid_evidence", "固定提案必须精确绑定一份反馈报告");
    }
    const Json jsFeedbackRef = objectField(jsPreview, "feedback_ref");
    if (stringField(jsFeedbackRef, "feedback_id") != vRefs.front().m_strFeedbackId ||
        jsonUnsignedField(jsFeedbackRef, "revision") != vRefs.front().m_u64Revision) {
        return AlOutcome::failure("invalid_evidence", "固定提案反馈与计划不一致");
    }
    if (stringField(jsPreview, "inventory_id") != strInventoryId) {
        return AlOutcome::failure("invalid_evidence", "固定提案库存与计划不一致");
    }
    return std::nullopt;
}

std::string proposalClaimKey(const std::string &strProject,
                             const std::string &strProposalDigest) {
    return "active-learning/recollection-proposal-claim/" + encodeSegment(strProject) +
           encodeSegment(strProposalDigest);
}

// ---- 反馈登记 ----

AlOutcome handleFeedbackRegister(AlContext &ctx, const Json &jsInput,
                                 std::vector<MetaState::RawWrite> &vWrites) {
    const Json jsArtifact = jsInput.value("artifact", Json());
    if (!validArtifactShape(jsArtifact)) {
        return AlOutcome::failure("invalid_artifact", "artifact 固定引用不完整");
    }
    const std::string strReviewReason = stringField(jsInput, "review_reason");
    if (strReviewReason.empty() || strReviewReason.size() > kAlMaxReasonBytes) {
        return AlOutcome::failure("invalid_request", "review_reason 必填");
    }
    const Json jsPrepared = jsInput.value("prepared", Json());
    const Json jsRecord = objectField(jsPrepared, "record");
    if (jsRecord.empty()) {
        return AlOutcome::failure("invalid_evidence", "缺少已准备的报告证据");
    }
    const std::string strDigest = evidenceDigest(jsRecord);
    if (stringField(jsInput, "evidence_digest") != strDigest) {
        return AlOutcome::failure("invalid_evidence", "报告证据摘要不一致");
    }
    if (!guardsCurrent(ctx, jsPrepared)) {
        return AlOutcome::failure("evidence_unavailable", "报告引用在提交前已不可用");
    }
    const Json jsFeedback = objectField(jsRecord, "feedback");
    const std::string strFeedbackId = stringField(jsFeedback, "feedback_id");
    uint64_t u64Revision = 0;
    if (!validOpaqueId(strFeedbackId) ||
        !jsonUnsigned(jsFeedback.value("revision", Json()), u64Revision) || u64Revision == 0) {
        return AlOutcome::failure("invalid_evidence", "报告缺少 feedback_id/revision");
    }
    if (jsonBoolField(jsRecord, "plannable") &&
        !jsonHasBusinessValue(jsRecord.value("context_mapping_ref", Json()))) {
        return AlOutcome::failure("invalid_evidence", "报告缺少 context_mapping_ref");
    }
    const std::string strKey = feedbackKey(ctx.m_strProject, strFeedbackId, u64Revision);
    if (const auto optExisting = readRecord(ctx.m_meta, strKey, "active learning feedback");
        optExisting.has_value()) {
        // 同身份同摘要重放返回首次记录；不同摘要或不同人工决定是冲突，不覆盖首次记录。
        if (stringField(*optExisting, "evidence_digest") == strDigest) {
            return AlOutcome::success(*optExisting);
        }
        return AlOutcome::failure("feedback_conflict", "同一报告版本已登记不同内容",
                                  {{"feedback_id", strFeedbackId}, {"revision", u64Revision}});
    }

    Json jsStored = {{"schema_version", 1},
                     {"project_id", ctx.m_strProject},
                     {"feedback_id", strFeedbackId},
                     {"revision", u64Revision},
                     {"plannable", jsonBoolField(jsRecord, "plannable")},
                     {"feedback", jsFeedback},
                     {"groups", jsRecord.value("groups", Json::array())},
                     {"gaps", jsRecord.value("gaps", Json::array())},
                     {"exclusions", jsRecord.value("exclusions", Json::array())},
                     {"context_mapping_ref", jsRecord.value("context_mapping_ref", Json())},
                     {"comparison", jsRecord.value("comparison", Json())},
                     {"record", jsRecord},
                     {"guards", jsPrepared.value("guards", Json::object())},
                     {"evidence_digest", strDigest},
                     {"review",
                      {{"reason", strReviewReason},
                       {"by", ctx.m_strActor},
                       {"at", ctx.m_strCreatedAt}}},
                     {"artifact", jsArtifact},
                     {"registered_by", ctx.m_strActor},
                     {"registered_at", ctx.m_strCreatedAt}};
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), strKey, dumpJson(jsStored)));
    appendAudit(vWrites, ctx, "feedback-register", strFeedbackId,
                {{"revision", u64Revision}});
    return AlOutcome::success(jsStored);
}

// ---- 库存冻结 ----

AlOutcome handleInventoryFreeze(AlContext &ctx, const Json &jsInput,
                                std::vector<MetaState::RawWrite> &vWrites) {
    const Json jsArtifact = jsInput.value("artifact", Json());
    if (!validArtifactShape(jsArtifact)) {
        return AlOutcome::failure("invalid_artifact", "artifact 固定引用不完整");
    }
    const std::string strReviewReason = stringField(jsInput, "review_reason");
    if (strReviewReason.empty() || strReviewReason.size() > kAlMaxReasonBytes) {
        return AlOutcome::failure("invalid_request", "review_reason 必填");
    }
    const Json jsPrepared = jsInput.value("prepared", Json());
    const Json jsRecord = objectField(jsPrepared, "record");
    if (jsRecord.empty()) {
        return AlOutcome::failure("invalid_evidence", "缺少已准备的库存证据");
    }
    const std::string strDigest = evidenceDigest(jsRecord);
    if (stringField(jsInput, "evidence_digest") != strDigest) {
        return AlOutcome::failure("invalid_evidence", "库存证据摘要不一致");
    }
    if (!guardsCurrent(ctx, jsPrepared)) {
        return AlOutcome::failure("evidence_unavailable", "库存引用在提交前已不可用");
    }
    if (!jsonHasBusinessValue(jsRecord.value("reference_model_ref", Json())) ||
        !jsonHasBusinessValue(jsRecord.value("context_mapping_ref", Json())) ||
        !jsRecord.contains("scope") || !jsRecord["scope"].is_object() ||
        !jsRecord.contains("watermark")) {
        return AlOutcome::failure("invalid_evidence", "库存缺少参考模型/映射/范围/水位");
    }
    ActiveLearningSelectionInput checkInput;
    std::string strSelectionError;
    if (!parseSelectionInput(jsRecord.value("selection_input", Json()), checkInput,
                             strSelectionError)) {
        return AlOutcome::failure("invalid_evidence", "库存选择输入不合法",
                                  {{"reason", strSelectionError}});
    }
    const std::string strInventoryId = sha256Hex(canonicalJson(
        Json{{"artifact", jsArtifact},
             {"selection_input", jsRecord["selection_input"]},
             {"reference_model_ref", jsRecord["reference_model_ref"]},
             {"context_mapping_ref", jsRecord["context_mapping_ref"]},
             {"scope", jsRecord["scope"]},
             {"watermark", jsRecord["watermark"]}}))
        .substr(0, 32);
    const std::string strKey = inventoryKey(ctx.m_strProject, strInventoryId);
    if (const auto optExisting = readRecord(ctx.m_meta, strKey, "active learning inventory");
        optExisting.has_value()) {
        if (stringField(*optExisting, "evidence_digest") == strDigest) {
            return AlOutcome::success(*optExisting);
        }
        return AlOutcome::failure("plan_conflict", "同一库存身份已冻结不同内容",
                                  {{"inventory_id", strInventoryId}});
    }
    Json jsStored = {{"schema_version", 1},
                     {"inventory_id", strInventoryId},
                     {"project_id", ctx.m_strProject},
                     {"reference_model_ref", jsRecord["reference_model_ref"]},
                     {"context_mapping_ref", jsRecord["context_mapping_ref"]},
                     {"plannable", jsonBoolField(jsRecord, "plannable", true)},
                     {"scope", jsRecord["scope"]},
                     {"watermark", jsRecord["watermark"]},
                     {"observed_at", stringField(jsRecord, "observed_at")},
                     {"selection_input", jsRecord["selection_input"]},
                     {"record", jsRecord},
                     {"guards", jsPrepared.value("guards", Json::object())},
                     {"evidence_digest", strDigest},
                     {"artifact", jsArtifact},
                     {"review",
                      {{"reason", strReviewReason},
                       {"by", ctx.m_strActor},
                       {"at", ctx.m_strCreatedAt}}},
                     {"registered_by", ctx.m_strActor},
                     {"registered_at", ctx.m_strCreatedAt}};
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), strKey, dumpJson(jsStored)));
    appendAudit(vWrites, ctx, "inventory-freeze", strInventoryId, Json::object());
    return AlOutcome::success(jsStored);
}

// ---- 计划草稿 ----

AlOutcome composePlan(AlContext &ctx, const std::string &strPlanId, uint64_t u64Revision,
                      const std::string &strInventoryId, const std::vector<FeedbackRef> &vRefs,
                      const std::vector<GroupRequest> &vGroups,
                      const std::string &strChangeReason, uint64_t u64Supersedes,
                      Json &jsPlanOut) {
    const auto optInventory = loadInventory(ctx.m_meta, ctx.m_strProject, strInventoryId);
    if (!optInventory.has_value()) {
        return AlOutcome::failure("not_found", "库存不存在",
                                  {{"inventory_id", strInventoryId}});
    }
    if (!guardsCurrent(ctx, optInventory->m_jsRecord)) {
        return AlOutcome::failure("evidence_unavailable", "库存证据守卫已失效",
                                  {{"inventory_id", strInventoryId}});
    }
    if (optInventory->m_strReferenceModel.empty() ||
        optInventory->m_strContextMapping.empty()) {
        return AlOutcome::failure("invalid_evidence", "库存缺少参考模型或映射");
    }
    std::vector<LoadedFeedback> vFeedback;
    for (const FeedbackRef &ref : vRefs) {
        const auto optFeedback =
            loadFeedback(ctx.m_meta, ctx.m_strProject, ref.m_strFeedbackId, ref.m_u64Revision);
        if (!optFeedback.has_value()) {
            return AlOutcome::failure("not_found", "反馈报告不存在",
                                      {{"feedback_id", ref.m_strFeedbackId},
                                       {"revision", ref.m_u64Revision}});
        }
        if (!guardsCurrent(ctx, optFeedback->m_jsRecord)) {
            return AlOutcome::failure("evidence_unavailable", "反馈证据守卫已失效",
                                      {{"feedback_id", ref.m_strFeedbackId},
                                       {"revision", ref.m_u64Revision}});
        }
        if (!optFeedback->m_bPlannable) {
            return AlOutcome::failure("invalid_evidence", "反馈报告不可规划",
                                      {{"feedback_id", ref.m_strFeedbackId},
                                       {"revision", ref.m_u64Revision}});
        }
        // 一次规划固定参考模型与映射；两种来源不默认对应同一模型，必须逐项相等，
        // 否则 409，不静默挑选其中一个。
        if (optFeedback->m_strModelRef != optInventory->m_strReferenceModel) {
            return AlOutcome::failure(
                "reference_mismatch", "反馈报告与库存的参考模型不一致",
                {{"feedback_id", ref.m_strFeedbackId},
                 {"revision", ref.m_u64Revision},
                 {"reason", "model_ref_mismatch"}});
        }
        if (optFeedback->m_strContextMapping != optInventory->m_strContextMapping) {
            return AlOutcome::failure(
                "reference_mismatch", "反馈报告与库存的任务/场景映射不一致",
                {{"feedback_id", ref.m_strFeedbackId},
                 {"revision", ref.m_u64Revision},
                 {"reason", "context_mapping_mismatch"}});
        }
        vFeedback.push_back(*optFeedback);
    }
    for (const GroupRequest &group : vGroups) {
        if (const auto optError = validateGroupAssessment(ctx, vFeedback, group)) {
            return *optError;
        }
    }
    // 正额度意味着会生成实际选择名单；此时每条被消费的报告固定成员表必须被库存隔离
    // 声明精确覆盖。零额度的计划不生成名单，可保留 blocked/待补证草稿。
    const bool bAnyPositiveQuota = std::any_of(
        vGroups.begin(), vGroups.end(), [](const GroupRequest &group) {
            return group.m_u64AnnotationQuota > 0;
        });
    if (bAnyPositiveQuota) {
        Json jsUnproven = Json::array();
        for (const GroupRequest &group : vGroups) {
            if (group.m_u64AnnotationQuota == 0) continue;
            for (const LoadedFeedback &feedback : vFeedback) {
                if (!feedbackHasGroup(feedback, group.m_strTaskId, group.m_strSceneId)) {
                    continue;
                }
                if (!feedbackMembershipProtected(feedback, *optInventory)) {
                    jsUnproven.push_back(
                        {{"feedback_id", feedback.m_strFeedbackId},
                         {"revision", feedback.m_u64Revision},
                         {"task_id", group.m_strTaskId},
                         {"scene_id", group.m_strSceneId}});
                }
            }
        }
        if (!jsUnproven.empty()) {
            return AlOutcome::failure(
                "isolation_unproven",
                "报告固定验证成员表未被库存隔离声明精确覆盖，不能生成正额度名单",
                {{"unproven", jsUnproven}});
        }
    }

    ActiveLearningSelectionInput selectionInput;
    std::string strSelectionError;
    if (!parseSelectionInput(optInventory->m_jsRecord.value("selection_input", Json()),
                             selectionInput, strSelectionError)) {
        return AlOutcome::failure("invalid_evidence", "库存选择输入不合法",
                                  {{"reason", strSelectionError}});
    }
    if (!loadReservations(ctx.m_meta, ctx.m_strProject,
                          selectionInput.m_vecInventory,
                          selectionInput.m_reservations)) {
        return AlOutcome::failure("evidence_unavailable",
                                  "库存候选的工作预留记录不可读取");
    }
    for (const GroupRequest &group : vGroups) {
        selectionInput.m_vecGroups.push_back(
            {group.m_strTaskId, group.m_strSceneId, group.m_u64AnnotationQuota});
    }
    const ActiveLearningSelectionPlan selection = selectBatchRoundRobinV1(selectionInput);
    std::string strDigestInput;
    const Json jsGroups = buildPlanGroups(vGroups, selection, selectionInput.m_vecInventory,
                                          strDigestInput);

    Json jsInventoryRef = {{"inventory_id", strInventoryId},
                           {"artifact", optInventory->m_jsRecord.value("artifact", Json())},
                           {"evidence_digest", optInventory->m_strEvidenceDigest}};
    Json jsFeedbackRefs = Json::array();
    for (const LoadedFeedback &feedback : vFeedback) {
        const Json jsFeedback = objectField(feedback.m_jsRecord, "feedback");
        jsFeedbackRefs.push_back(
            {{"feedback_id", feedback.m_strFeedbackId},
             {"revision", feedback.m_u64Revision},
             {"source_kind", stringField(jsFeedback, "source_kind")},
             {"dataset_role", stringField(jsFeedback, "dataset_role")},
             {"evidence_digest", feedback.m_strEvidenceDigest},
             {"artifact", feedback.m_jsRecord.value("artifact", Json())}});
    }
    std::string strObservedAt = stringField(optInventory->m_jsRecord, "observed_at");
    if (strObservedAt.empty()) {
        strObservedAt = stringField(objectField(optInventory->m_jsRecord, "scope"), "observed_at");
    }
    jsPlanOut = {{"schema_version", 1},
                 {"plan_id", strPlanId},
                 {"revision", u64Revision},
                 {"policy_id", kBatchRoundRobinPolicyId},
                 {"project_id", ctx.m_strProject},
                 {"inventory_id", strInventoryId},
                 {"inventory_ref", jsInventoryRef},
                 {"inventory_observed_at", strObservedAt},
                 {"lineage_watermark",
                  optInventory->m_jsRecord.value("watermark", Json())},
                 {"reference_model_ref",
                  optInventory->m_jsRecord.value("reference_model_ref", Json())},
                 {"context_mapping_ref",
                  optInventory->m_jsRecord.value("context_mapping_ref", Json())},
                 {"feedback_refs", jsFeedbackRefs},
                 {"groups", jsGroups},
                 {"selection_digest", sha256Hex(strDigestInput)},
                 {"change_reason", strChangeReason},
                 {"created_by", ctx.m_strActor},
                 {"created_at", ctx.m_strCreatedAt}};
    if (u64Supersedes != 0) jsPlanOut["supersedes_revision"] = u64Supersedes;
    return AlOutcome::success(jsPlanOut);
}

std::string newPlanId(const AlContext &ctx, const std::string &strInventoryId,
                      const std::vector<FeedbackRef> &vRefs,
                      const std::vector<GroupRequest> &vGroups) {
    Json jsRefs = Json::array();
    for (const FeedbackRef &ref : vRefs) {
        jsRefs.push_back({{"feedback_id", ref.m_strFeedbackId}, {"revision", ref.m_u64Revision}});
    }
    Json jsGroups = Json::array();
    for (const GroupRequest &group : vGroups) {
        Json jsGroup = {{"task_id", group.m_strTaskId},
                        {"scene_id", group.m_strSceneId},
                        {"assessment", group.m_jsAssessment},
                        {"priority_order", group.m_u64PriorityOrder},
                        {"annotation_quota", group.m_u64AnnotationQuota},
                        {"recollection_target", group.m_u64RecollectionTarget}};
        jsGroups.push_back(std::move(jsGroup));
    }
    return sha256Hex(canonicalJson(Json{{"project_id", ctx.m_strProject},
                                         {"idempotency_key", ctx.m_strIdempotencyKey},
                                         {"inventory_id", strInventoryId},
                                         {"feedback_refs", jsRefs},
                                         {"groups", jsGroups},
                                         {"created_at", ctx.m_strCreatedAt}}))
        .substr(0, 32);
}

AlOutcome handlePlanCreate(AlContext &ctx, const Json &jsInput,
                           std::vector<MetaState::RawWrite> &vWrites,
                           bool bAnnotationProposalOp) {
    uint64_t u64Expected = 0;
    if (!jsonUnsigned(jsInput.value("expected_revision", Json()), u64Expected) ||
        u64Expected != 0) {
        return AlOutcome::failure("version_conflict", "创建草稿要求 expected_revision=0");
    }
    const std::string strInventoryId = stringField(jsInput, "inventory_id");
    if (!validOpaqueId(strInventoryId)) {
        return AlOutcome::failure("invalid_request", "缺少 inventory_id");
    }
    std::vector<FeedbackRef> vRefs;
    if (const auto optError = parseFeedbackRefs(jsInput.value("feedback_refs", Json()), vRefs)) {
        return *optError;
    }
    std::vector<GroupRequest> vGroups;
    if (const auto optError = parseGroupRequests(jsInput.value("groups", Json()), vGroups)) {
        return *optError;
    }
    const std::string strChangeReason = stringField(jsInput, "change_reason");
    const std::string strPlanId = newPlanId(ctx, strInventoryId, vRefs, vGroups);
    if (readPlanState(ctx.m_meta, ctx.m_strProject, strPlanId).has_value()) {
        return AlOutcome::failure("plan_conflict", "计划身份已存在",
                                  {{"plan_id", strPlanId}});
    }
    Json jsPlan;
    if (const auto optResult = composePlan(ctx, strPlanId, 1, strInventoryId, vRefs, vGroups,
                                           strChangeReason, 0, jsPlan);
        !optResult.m_bOk) {
        return optResult;
    }
    const bool bHasProposal = jsInput.contains("proposal_ref");
    if (!bHasProposal && jsInput.contains("proposal_binding")) {
        return AlOutcome::failure("invalid_request", "不得直接提交服务端提案绑定");
    }
    if (bHasProposal) {
        const Json jsProposalRef = jsInput["proposal_ref"];
        const Json jsProposalBinding = jsInput.value("proposal_binding", Json());
        if (const auto optError = validateProposalForPlan(
                jsProposalRef, jsProposalBinding, strInventoryId, vRefs, vGroups,
                bAnnotationProposalOp)) {
            return *optError;
        }
        jsPlan["proposal_ref"] = jsProposalRef;
        jsPlan["proposal_binding"] = jsProposalBinding;
    }
    Json jsState = {{"schema_version", 1},
                    {"plan_id", strPlanId},
                    {"project_id", ctx.m_strProject},
                    {"current_revision", uint64_t{1}},
                    {"status", "draft"},
                    {"confirmed_revision", uint64_t{0}},
                    {"event_seq", uint64_t{0}},
                    {"record_seq", uint64_t{0}},
                    {"created_at", ctx.m_strCreatedAt},
                    {"updated_at", ctx.m_strCreatedAt}};
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), planRevisionKey(ctx.m_strProject, strPlanId, 1), dumpJson(jsPlan)));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), planStateKey(ctx.m_strProject, strPlanId), dumpJson(jsState)));
    appendAudit(vWrites, ctx, "plan-create", strPlanId, {{"revision", uint64_t{1}}});
    Json jsResponse = jsPlan;
    jsResponse["status"] = "draft";
    return AlOutcome::success(jsResponse);
}

AlOutcome handlePlanRevise(AlContext &ctx, const Json &jsInput,
                           std::vector<MetaState::RawWrite> &vWrites,
                           bool bAnnotationProposalOp) {
    const std::string strPlanId = stringField(jsInput, "plan_id");
    const auto optState = readPlanState(ctx.m_meta, ctx.m_strProject, strPlanId);
    if (!optState.has_value()) {
        return AlOutcome::failure("not_found", "计划不存在", {{"plan_id", strPlanId}});
    }
    Json jsState = *optState;
    const std::string strStatus = stringField(jsState, "status");
    uint64_t u64Expected = 0;
    uint64_t u64Current = 0;
    uint64_t u64Confirmed = 0;
    if (!jsonUnsigned(jsInput.value("expected_revision", Json()), u64Expected) ||
        !jsonUnsigned(jsState.value("current_revision", Json()), u64Current) ||
        !jsonUnsigned(jsState.value("confirmed_revision", Json()), u64Confirmed)) {
        return AlOutcome::failure("invalid_request", "expected_revision 无效");
    }
    // 取消后的计划保持关闭，不允许借修订重新打开。
    if (strStatus == "cancelled") {
        return AlOutcome::failure("invalid_state", "已取消的计划不能修订",
                                  {{"status", strStatus}});
    }
    // 修订目标只能是当前草稿，或当前已确认版本（确认后重新起草）。旧确认版本与其
    // 已占用工作保持不可变：不释放预留、不复用已分配工作项。
    uint64_t u64BaseRevision = 0;
    if (strStatus == "draft") {
        if (u64Expected != u64Current) {
            return AlOutcome::failure("version_conflict", "预期版本与当前版本不符",
                                      {{"current_revision", u64Current}});
        }
        u64BaseRevision = u64Current;
    } else if (strStatus == "confirmed") {
        if (u64Confirmed == 0 || u64Expected != u64Confirmed) {
            return AlOutcome::failure("version_conflict", "预期版本与已确认版本不符",
                                      {{"confirmed_revision", u64Confirmed},
                                       {"current_revision", u64Current}});
        }
        u64BaseRevision = u64Confirmed;
    } else {
        return AlOutcome::failure("invalid_state", "计划状态不允许修订",
                                  {{"status", strStatus}});
    }
    const auto optPrior =
        readPlanRevision(ctx.m_meta, ctx.m_strProject, strPlanId, u64BaseRevision);
    if (!optPrior.has_value()) {
        return AlOutcome::failure("not_found", "当前计划版本不可读",
                                  {{"revision", u64BaseRevision}});
    }
    // 固定提案只能在未确认草稿内承接/替换；已确认提案是当前范围承诺，必须等它结清后
    // 另建新计划，不能借修订把同一计划改成另一个承诺。
    const Json jsPriorProposalRef = objectField(*optPrior, "proposal_ref");
    const Json jsPriorProposalBinding = objectField(*optPrior, "proposal_binding");
    const bool bPriorProposal =
        !jsPriorProposalRef.empty() || !jsPriorProposalBinding.empty();
    const bool bHasProposal = jsInput.contains("proposal_ref");
    if (bPriorProposal) {
        if (jsPriorProposalRef.empty() || jsPriorProposalBinding.empty()) {
            return AlOutcome::failure("invalid_state", "当前版本的提案绑定不完整",
                                      {{"revision", u64BaseRevision}});
        }
        if (strStatus == "confirmed") {
            return AlOutcome::failure(
                "invalid_state", "已确认的固定提案计划不能直接修订，请在其范围承诺结清后新建计划",
                {{"revision", u64BaseRevision}});
        }
        if (!bHasProposal) {
            return AlOutcome::failure("invalid_state", "固定提案草稿不能改成纯人工草稿",
                                      {{"revision", u64BaseRevision}});
        }
    }
    if (!bHasProposal && jsInput.contains("proposal_binding")) {
        return AlOutcome::failure("invalid_request", "不得直接提交服务端提案绑定");
    }
    const std::string strChangeReason = stringField(jsInput, "change_reason");
    if (strChangeReason.empty() || strChangeReason.size() > kAlMaxReasonBytes) {
        return AlOutcome::failure("invalid_request", "change_reason 必填");
    }
    std::string strInventoryId = stringField(jsInput, "inventory_id");
    if (strInventoryId.empty()) strInventoryId = stringField(*optPrior, "inventory_id");
    std::vector<FeedbackRef> vRefs;
    if (jsInput.contains("feedback_refs")) {
        if (const auto optError =
                parseFeedbackRefs(jsInput["feedback_refs"], vRefs)) {
            return *optError;
        }
    } else {
        vRefs = feedbackRefsFromPlan(*optPrior);
    }
    std::vector<GroupRequest> vGroups;
    if (jsInput.contains("groups")) {
        if (const auto optError = parseGroupRequests(jsInput["groups"], vGroups)) {
            return *optError;
        }
    } else {
        vGroups = groupRequestsFromPlan(*optPrior);
        if (vGroups.empty() && !optPrior->value("groups", Json::array()).empty()) {
            return AlOutcome::failure("invalid_state", "当前计划分组不可复用");
        }
    }
    const uint64_t u64Revision = u64Current + 1;
    Json jsPlan;
    if (const auto optResult = composePlan(ctx, strPlanId, u64Revision, strInventoryId, vRefs,
                                           vGroups, strChangeReason, u64BaseRevision, jsPlan);
        !optResult.m_bOk) {
        return optResult;
    }
    if (readPlanRevision(ctx.m_meta, ctx.m_strProject, strPlanId, u64Revision).has_value()) {
        return AlOutcome::failure("plan_conflict", "目标版本已存在",
                                  {{"revision", u64Revision}});
    }
    if (bHasProposal) {
        const Json jsProposalRef = jsInput["proposal_ref"];
        const Json jsProposalBinding = jsInput.value("proposal_binding", Json());
        if (const auto optError = validateProposalForPlan(
                jsProposalRef, jsProposalBinding, strInventoryId, vRefs, vGroups,
                bAnnotationProposalOp)) {
            return *optError;
        }
        jsPlan["proposal_ref"] = jsProposalRef;
        jsPlan["proposal_binding"] = jsProposalBinding;
    }
    jsState["current_revision"] = u64Revision;
    // 已确认版本保持为当前生效确认，直到新版本被确认；新版本此时只是草稿。
    jsState["status"] = "draft";
    jsState["updated_at"] = ctx.m_strCreatedAt;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), planRevisionKey(ctx.m_strProject, strPlanId, u64Revision),
        dumpJson(jsPlan)));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), planStateKey(ctx.m_strProject, strPlanId), dumpJson(jsState)));
    appendAudit(vWrites, ctx, "plan-revise", strPlanId,
                {{"revision", u64Revision}, {"supersedes_revision", u64BaseRevision}});
    Json jsResponse = jsPlan;
    jsResponse["status"] = "draft";
    jsResponse["confirmed_revision"] = u64Confirmed;
    return AlOutcome::success(jsResponse);
}

// ---- 计划确认 ----

struct ReservationCandidate {
    std::string m_strEpisodeId;
    std::string m_strSourceGroupId;
    std::string m_strTaskId;
    std::string m_strSceneId;
};

std::vector<ReservationCandidate> planSelectedWork(const Json &jsPlan) {
    std::vector<ReservationCandidate> vWork;
    const Json jsGroups = jsPlan.value("groups", Json::array());
    if (!jsGroups.is_array()) return vWork;
    for (const Json &jsGroup : jsGroups) {
        const std::string strTask = stringField(jsGroup, "task_id");
        const std::string strScene = stringField(jsGroup, "scene_id");
        const Json jsSelected = jsGroup.value("selected", Json::array());
        if (!jsSelected.is_array()) continue;
        for (const Json &jsItem : jsSelected) {
            ReservationCandidate candidate;
            candidate.m_strEpisodeId = stringField(jsItem, "episode_id");
            candidate.m_strSourceGroupId = stringField(jsItem, "source_group_id");
            candidate.m_strTaskId = strTask;
            candidate.m_strSceneId = strScene;
            if (!candidate.m_strEpisodeId.empty()) vWork.push_back(std::move(candidate));
        }
    }
    return vWork;
}

AlOutcome handlePlanConfirm(AlContext &ctx, const Json &jsInput,
                            std::vector<MetaState::RawWrite> &vWrites,
                            bool bAnnotationProposalOp) {
    const std::string strPlanId = stringField(jsInput, "plan_id");
    const auto optState = readPlanState(ctx.m_meta, ctx.m_strProject, strPlanId);
    if (!optState.has_value()) {
        return AlOutcome::failure("not_found", "计划不存在", {{"plan_id", strPlanId}});
    }
    Json jsState = *optState;
    const std::string strStatus = stringField(jsState, "status");
    uint64_t u64Expected = 0;
    uint64_t u64Current = 0;
    if (!jsonUnsigned(jsInput.value("expected_revision", Json()), u64Expected) ||
        !jsonUnsigned(jsState.value("current_revision", Json()), u64Current)) {
        return AlOutcome::failure("invalid_request", "expected_revision 无效");
    }
    if (strStatus != "draft") {
        return AlOutcome::failure("invalid_state", "计划不是可确认的草稿",
                                  {{"status", strStatus}});
    }
    if (u64Expected != u64Current) {
        return AlOutcome::failure("version_conflict", "预期版本与当前版本不符",
                                  {{"current_revision", u64Current}});
    }
    const std::string strReason = stringField(jsInput, "reason");
    if (strReason.empty() || strReason.size() > kAlMaxReasonBytes) {
        return AlOutcome::failure("invalid_request", "reason 必填");
    }
    const auto optPlan = readPlanRevision(ctx.m_meta, ctx.m_strProject, strPlanId, u64Expected);
    if (!optPlan.has_value()) {
        return AlOutcome::failure("not_found", "计划版本不可读");
    }
    const Json jsPlan = *optPlan;
    // 固定提案计划在提交时只接受 Leader 重新计算并携带的同一绑定；apply 不重新读取
    // Blob，但会对照不可变计划正文复核分组、目标、摘要与预览请求。
    const Json jsPlanProposalRef = objectField(jsPlan, "proposal_ref");
    const Json jsPlanProposalBinding = objectField(jsPlan, "proposal_binding");
    const bool bProposalPlan =
        !jsPlanProposalRef.empty() || !jsPlanProposalBinding.empty();
    if (bProposalPlan) {
        if (jsPlanProposalRef.empty() || jsPlanProposalBinding.empty()) {
            return AlOutcome::failure("invalid_state", "固定提案计划绑定不完整");
        }
        const std::string strInventoryId = stringField(jsPlan, "inventory_id");
        const std::vector<FeedbackRef> vPlanRefs = feedbackRefsFromPlan(jsPlan);
        const std::vector<GroupRequest> vPlanGroups = groupRequestsFromPlan(jsPlan);
        if (const auto optError =
                validateProposalForPlan(jsPlanProposalRef, jsPlanProposalBinding,
                                        strInventoryId, vPlanRefs, vPlanGroups,
                                        bAnnotationProposalOp)) {
            return *optError;
        }
        const Json jsPreparedBinding = objectField(jsInput, "proposal_binding");
        if (jsPreparedBinding.empty()) {
            return AlOutcome::failure("invalid_evidence", "确认缺少重新核对的提案绑定");
        }
        if (const auto optError =
                validateProposalForPlan(jsPlanProposalRef, jsPreparedBinding, strInventoryId,
                                        vPlanRefs, vPlanGroups, bAnnotationProposalOp)) {
            return *optError;
        }
        if (canonicalJson(jsPreparedBinding) != canonicalJson(jsPlanProposalBinding)) {
            return AlOutcome::failure("evidence_changed", "固定提案在草稿生成后已变化",
                                      {{"plan_id", strPlanId},
                                       {"revision", u64Expected}});
        }
    } else if (jsInput.contains("proposal_binding")) {
        return AlOutcome::failure("invalid_request", "不得直接提交服务端提案绑定");
    }
    // 正额度分组必须在草稿生成时已有确定性结果：冻结范围不完整或短缺是 unknown 时
    // 不允许确认，也不把未知范围算成数字短缺。实际使用缺失等 incomplete 一律 409。
    for (const Json &jsGroup : jsPlan.value("groups", Json::array())) {
        const uint64_t u64Quota = jsonUnsignedField(jsGroup, "annotation_quota");
        if (u64Quota == 0) continue;
        const std::string strGroupStatus = stringField(jsGroup, "status");
        uint64_t u64Shortfall = 0;
        const Json jsShortfall = jsGroup.value("annotation_shortfall", Json());
        if (strGroupStatus != "complete" || !jsonUnsigned(jsShortfall, u64Shortfall)) {
            return AlOutcome::failure(
                "evidence_unavailable",
                "正额度分组没有确定性完成状态或数字短缺，不能确认",
                {{"task_id", stringField(jsGroup, "task_id")},
                 {"scene_id", stringField(jsGroup, "scene_id")},
                 {"status", strGroupStatus}});
        }
    }

    // 1) 逐项比对 Leader 重新准备后的确定性证据摘要；缺项或不等一律 409，不落任何写。
    Json jsRechecks = jsInput.value("evidence_rechecks", Json::array());
    if (!jsRechecks.is_array()) {
        return AlOutcome::failure("invalid_request", "evidence_rechecks 必须是数组");
    }
    std::map<std::string, std::string> mapRecheck;
    for (const Json &jsRecheck : jsRechecks) {
        if (!jsRecheck.is_object()) continue;
        const std::string strKind = stringField(jsRecheck, "kind");
        const std::string strIdentity = stringField(jsRecheck, "identity");
        const std::string strDigest = stringField(jsRecheck, "evidence_digest");
        if (!strKind.empty() && !strIdentity.empty() && !strDigest.empty()) {
            mapRecheck[strKind + "|" + strIdentity] = strDigest;
        }
    }
    const std::string strInventoryId = stringField(jsPlan, "inventory_id");
    const auto optInventory = loadInventory(ctx.m_meta, ctx.m_strProject, strInventoryId);
    if (!optInventory.has_value()) {
        return AlOutcome::failure("evidence_unavailable", "库存不可读",
                                  {{"inventory_id", strInventoryId}});
    }
    if (!guardsCurrent(ctx, optInventory->m_jsRecord)) {
        return AlOutcome::failure("evidence_unavailable", "库存证据守卫已失效",
                                  {{"inventory_id", strInventoryId}});
    }
    const auto iterInventoryRecheck =
        mapRecheck.find(std::string(kAlInventoryKind) + "|" + strInventoryId);
    if (iterInventoryRecheck == mapRecheck.end()) {
        return AlOutcome::failure("evidence_unavailable", "库存未被重新核验",
                                  {{"inventory_id", strInventoryId}});
    }
    if (iterInventoryRecheck->second != optInventory->m_strEvidenceDigest) {
        return AlOutcome::failure("evidence_changed", "库存证据已变化",
                                  {{"inventory_id", strInventoryId}});
    }
    for (const FeedbackRef &ref : feedbackRefsFromPlan(jsPlan)) {
        const auto optFeedback =
            loadFeedback(ctx.m_meta, ctx.m_strProject, ref.m_strFeedbackId, ref.m_u64Revision);
        if (!optFeedback.has_value()) {
            return AlOutcome::failure("evidence_unavailable", "反馈报告不可读",
                                      {{"feedback_id", ref.m_strFeedbackId},
                                       {"revision", ref.m_u64Revision}});
        }
        if (!guardsCurrent(ctx, optFeedback->m_jsRecord)) {
            return AlOutcome::failure("evidence_unavailable", "反馈证据守卫已失效",
                                      {{"feedback_id", ref.m_strFeedbackId},
                                       {"revision", ref.m_u64Revision}});
        }
        const std::string strIdentity =
            ref.m_strFeedbackId + "|" + std::to_string(ref.m_u64Revision);
        const auto iterRecheck =
            mapRecheck.find(std::string(kAlFeedbackKind) + "|" + strIdentity);
        if (iterRecheck == mapRecheck.end()) {
            return AlOutcome::failure("evidence_unavailable", "反馈报告未被重新核验",
                                      {{"feedback_id", ref.m_strFeedbackId},
                                       {"revision", ref.m_u64Revision}});
        }
        if (iterRecheck->second != optFeedback->m_strEvidenceDigest) {
            return AlOutcome::failure("evidence_changed", "反馈证据已变化",
                                      {{"feedback_id", ref.m_strFeedbackId},
                                       {"revision", ref.m_u64Revision}});
        }
    }
    for (const FeedbackRef &ref : compareRefsFromPlan(jsPlan)) {
        const auto optCompare =
            loadFeedback(ctx.m_meta, ctx.m_strProject, ref.m_strFeedbackId, ref.m_u64Revision);
        if (!optCompare.has_value() || !optCompare->m_bPlannable ||
            !guardsCurrent(ctx, optCompare->m_jsRecord)) {
            return AlOutcome::failure("evidence_unavailable", "比较依据报告不可用",
                                      {{"feedback_id", ref.m_strFeedbackId},
                                       {"revision", ref.m_u64Revision}});
        }
        const std::string strIdentity =
            ref.m_strFeedbackId + "|" + std::to_string(ref.m_u64Revision);
        const auto iterRecheck =
            mapRecheck.find(std::string(kAlFeedbackKind) + "|" + strIdentity);
        if (iterRecheck == mapRecheck.end() ||
            iterRecheck->second != optCompare->m_strEvidenceDigest) {
            return AlOutcome::failure("evidence_changed", "比较依据证据已变化",
                                      {{"feedback_id", ref.m_strFeedbackId},
                                       {"revision", ref.m_u64Revision}});
        }
    }

    // 2) 工作占用复核：只读预留，冲突时列出有限项；确认不替换过期项。
    const std::vector<ReservationCandidate> vWork = planSelectedWork(jsPlan);
    Json jsConflicts = Json::array();
    std::set<std::string> setEpisodeSeen;
    std::set<std::string> setSourceSeen;
    for (const ReservationCandidate &candidate : vWork) {
        const auto fnCheck = [&](const std::string &strKey, const std::string &strEpisode,
                                 const std::string &strSource) {
            const auto optReserved =
                readRecord(ctx.m_meta, strKey, "active learning reservation");
            if (!optReserved.has_value()) return;
            // 既有预留一律不可复用，包括同一计划历史确认版本的预留：修订/取消不释放
            // 已分配工作，新名单必须在生成时排除它们。
            if (jsConflicts.size() < kAlMaxConflictDetails) {
                jsConflicts.push_back({{"episode_id", strEpisode},
                                       {"source_group_id", strSource},
                                       {"reserved_by_plan_id",
                                        stringField(*optReserved, "plan_id")},
                                       {"reserved_revision",
                                        jsonUnsignedField(*optReserved, "revision")}});
            }
        };
        if (setEpisodeSeen.insert(candidate.m_strEpisodeId).second) {
            fnCheck(reservationEpisodeKey(ctx.m_strProject, candidate.m_strEpisodeId),
                    candidate.m_strEpisodeId, candidate.m_strSourceGroupId);
        }
        if (!candidate.m_strSourceGroupId.empty() &&
            setSourceSeen.insert(candidate.m_strSourceGroupId).second) {
            fnCheck(reservationSourceKey(ctx.m_strProject, candidate.m_strSourceGroupId),
                    candidate.m_strEpisodeId, candidate.m_strSourceGroupId);
        }
    }
    if (!jsConflicts.empty()) {
        return AlOutcome::failure("work_conflict", "计划选中的工作项已被其他确认计划占用",
                                  {{"conflicts", jsConflicts}});
    }

    // 2.5) 任务×场景复采承诺：普通人工计划与新提案计划都要核对同一范围锁；损坏或
    // 仍在生效的记录一律 409，绝不从不可读状态推断“没有占用”。
    for (const Json &jsGroup : jsPlan.value("groups", Json::array())) {
        const uint64_t u64Target = jsonUnsignedField(jsGroup, "recollection_target");
        if (u64Target == 0) continue;
        const std::string strTask = stringField(jsGroup, "task_id");
        const std::string strScene = stringField(jsGroup, "scene_id");
        Json jsExistingCommitment;
        if (!readRecollectionCommitment(ctx.m_meta, ctx.m_strProject, strTask, strScene,
                                        jsExistingCommitment)) {
            return AlOutcome::failure("recollection_conflict",
                                      "复采承诺记录损坏，不能确认该范围",
                                      {{"task_id", strTask}, {"scene_id", strScene}});
        }
        if (!jsExistingCommitment.is_null()) {
            bool bOpen = false;
            if (!readRecollectionCommitmentOpen(ctx.m_meta, jsExistingCommitment,
                                                ctx.m_fnGuard, bOpen,
                                                ctx.m_bStrictOrderScope)) {
                return AlOutcome::failure("recollection_conflict",
                                          "复采承诺记录不完整，不能确认该范围",
                                          {{"task_id", strTask}, {"scene_id", strScene}});
            }
            if (bOpen) {
                return AlOutcome::failure(
                    "recollection_conflict", "该任务×场景已有生效中的复采承诺",
                    {{"task_id", strTask},
                     {"scene_id", strScene},
                     {"plan_id", stringField(
                                    objectField(jsExistingCommitment, "plan_ref"),
                                    "plan_id")}});
            }
        }
    }
    // 同一固定提案摘要只能在项目内被承接一次。即使旧范围已达标或被新提案取代，
    // 原反馈也不能换计划重新打开完全相同的请求；幂等重放已在更早处返回首结果。
    std::string strProposalClaimKey;
    if (bProposalPlan) {
        const std::string strProposalDigest =
            stringField(jsPlanProposalBinding, "proposal_digest");
        strProposalClaimKey = proposalClaimKey(ctx.m_strProject, strProposalDigest);
        if (const auto optClaim =
                ctx.m_meta.getGeneric(MetaState::cfMeta(), strProposalClaimKey);
            optClaim.has_value()) {
            bool bValidClaim = false;
            try {
                const Json jsClaim = parseJsonStrict(*optClaim, "复采提案承接声明");
                bValidClaim = jsClaim.is_object() &&
                              validOpaqueId(stringField(jsClaim, "plan_id")) &&
                              jsonUnsignedField(jsClaim, "revision") > 0;
            } catch (const std::exception &) {
                bValidClaim = false;
            }
            if (!bValidClaim) {
                return AlOutcome::failure("recollection_conflict",
                                          "复采提案承接记录损坏");
            }
            return AlOutcome::failure("recollection_conflict",
                                      "同一固定提案已经被其他计划承接",
                                      {{"proposal_digest", strProposalDigest}});
        }
    }

    // 3) 写入占用、确认事件与计划状态（与幂等/审计同批）。
    Json jsEpisodeIds = Json::array();
    Json jsSourceIds = Json::array();
    setEpisodeSeen.clear();
    setSourceSeen.clear();
    for (const ReservationCandidate &candidate : vWork) {
        Json jsReservation = {{"plan_id", strPlanId},
                              {"revision", u64Expected},
                              {"task_id", candidate.m_strTaskId},
                              {"scene_id", candidate.m_strSceneId},
                              {"episode_id", candidate.m_strEpisodeId},
                              {"source_group_id", candidate.m_strSourceGroupId},
                              {"created_at", ctx.m_strCreatedAt}};
        if (setEpisodeSeen.insert(candidate.m_strEpisodeId).second) {
            vWrites.push_back(MetaState::rawPut(
                MetaState::cfMeta(),
                reservationEpisodeKey(ctx.m_strProject, candidate.m_strEpisodeId),
                dumpJson(jsReservation)));
            jsEpisodeIds.push_back(candidate.m_strEpisodeId);
        }
        if (!candidate.m_strSourceGroupId.empty() &&
            setSourceSeen.insert(candidate.m_strSourceGroupId).second) {
            vWrites.push_back(MetaState::rawPut(
                MetaState::cfMeta(),
                reservationSourceKey(ctx.m_strProject, candidate.m_strSourceGroupId),
                dumpJson(jsReservation)));
            jsSourceIds.push_back(candidate.m_strSourceGroupId);
        }
    }
    if (bProposalPlan) {
        const std::string strProposalDigest =
            stringField(jsPlanProposalBinding, "proposal_digest");
        const std::string strTask = stringField(jsPlanProposalBinding, "task_id");
        const std::string strScene = stringField(jsPlanProposalBinding, "scene_id");
        // 提案承接声明不可变：同一摘要即使原范围已结清也不能再次确认。
        // 待标注建议同样承接一次（候选名单已由预留冻结），但不会产生复采承诺。
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(), strProposalClaimKey,
            dumpJson(Json{{"plan_id", strPlanId}, {"revision", u64Expected}})));
        if (stringField(jsPlanProposalBinding, "recommendation_kind") != "annotation") {
            uint64_t u64Target = 0;
            for (const Json &jsGroup : jsPlan.value("groups", Json::array())) {
                if (stringField(jsGroup, "task_id") == strTask &&
                    stringField(jsGroup, "scene_id") == strScene) {
                    u64Target = jsonUnsignedField(jsGroup, "recollection_target");
                    break;
                }
            }
            // 范围承诺与确认状态同批写入，失败不会留下半份占用。
            const Json jsCommitment = {
                {"schema_version", 1},
                {"project_id", ctx.m_strProject},
                {"task_id", strTask},
                {"scene_id", strScene},
                {"plan_ref",
                 {{"plan_id", strPlanId},
                  {"revision", u64Expected},
                  {"sha256", planRevisionSha256(jsPlan)}}},
                {"proposal_digest", strProposalDigest},
                {"target_count", u64Target},
                {"allocated_count", uint64_t{0}},
                {"instruction", stringField(jsPlanProposalBinding, "instruction")}};
            vWrites.push_back(MetaState::rawPut(
                MetaState::cfMeta(),
                recollectionCommitmentKey(ctx.m_strProject, strTask, strScene),
                dumpJson(jsCommitment)));
        }
    }
    uint64_t u64EventSeq = jsonUnsignedField(jsState, "event_seq") + 1;
    const Json jsConfirmation = {{"type", "confirmed"},
                                 {"revision", u64Expected},
                                 {"reason", strReason},
                                 {"by", ctx.m_strActor},
                                 {"at", ctx.m_strCreatedAt},
                                 {"selection_digest", stringField(jsPlan, "selection_digest")}};
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(),
        planEventKey(ctx.m_strProject, strPlanId, u64EventSeq),
        dumpJson(Json{{"seq", u64EventSeq}, {"event", jsConfirmation}})));
    jsState["status"] = "confirmed";
    jsState["confirmed_revision"] = u64Expected;
    jsState["confirmed_selection_digest"] = stringField(jsPlan, "selection_digest");
    jsState["event_seq"] = u64EventSeq;
    jsState["updated_at"] = ctx.m_strCreatedAt;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), planStateKey(ctx.m_strProject, strPlanId), dumpJson(jsState)));
    appendAudit(vWrites, ctx, "plan-confirm", strPlanId,
                {{"revision", u64Expected}, {"event_seq", u64EventSeq}});
    Json jsResponse = jsPlan;
    jsResponse["status"] = "confirmed";
    jsResponse["confirmation"] = jsConfirmation;
    jsResponse["confirmed_revision"] = u64Expected;
    jsResponse["reservations"] = {{"episode_ids", jsEpisodeIds},
                                  {"source_group_ids", jsSourceIds}};
    return AlOutcome::success(jsResponse);
}

// ---- 计划取消 ----

AlOutcome handlePlanCancel(AlContext &ctx, const Json &jsInput,
                           std::vector<MetaState::RawWrite> &vWrites,
                           bool bRecollectionCancel) {
    const std::string strPlanId = stringField(jsInput, "plan_id");
    const auto optState = readPlanState(ctx.m_meta, ctx.m_strProject, strPlanId);
    if (!optState.has_value()) {
        return AlOutcome::failure("not_found", "计划不存在", {{"plan_id", strPlanId}});
    }
    Json jsState = *optState;
    const std::string strStatus = stringField(jsState, "status");
    uint64_t u64Expected = 0;
    uint64_t u64Current = 0;
    if (!jsonUnsigned(jsInput.value("expected_revision", Json()), u64Expected) ||
        !jsonUnsigned(jsState.value("current_revision", Json()), u64Current)) {
        return AlOutcome::failure("invalid_request", "expected_revision 无效");
    }
    if (strStatus == "cancelled") {
        return AlOutcome::failure("invalid_state", "计划已取消", {{"status", strStatus}});
    }
    if (u64Expected != u64Current) {
        return AlOutcome::failure("version_conflict", "预期版本与当前版本不符",
                                  {{"current_revision", u64Current}});
    }
    const std::string strReason = stringField(jsInput, "reason");
    if (strReason.empty() || strReason.size() > kAlMaxReasonBytes) {
        return AlOutcome::failure("invalid_request", "reason 必填");
    }
    const uint64_t u64Confirmed = jsonUnsignedField(jsState, "confirmed_revision");
    if (bRecollectionCancel ||
        (u64Confirmed != 0 &&
         ctx.m_meta.maxCommandVersion() >= cmd::kRecollectionSettlementCommandVersion)) {
        const auto optCurrent = readPlanRevision(ctx.m_meta, ctx.m_strProject, strPlanId,
                                                 u64Current);
        const auto optConfirmed = u64Confirmed == u64Current ? optCurrent :
            readPlanRevision(ctx.m_meta, ctx.m_strProject, strPlanId, u64Confirmed);
        if (!optCurrent || (u64Confirmed != 0 && !optConfirmed)) {
            return AlOutcome::failure("invalid_state", "计划正文不可读");
        }
        const bool bConfirmedProposal = optConfirmed && optConfirmed->contains("proposal_ref");
        const bool bProposalPlan = bConfirmedProposal || optCurrent->contains("proposal_ref");
        if (bProposalPlan != bRecollectionCancel) {
            return AlOutcome::failure("recollection_conflict", "计划取消协议与确认版本不匹配");
        }
        if (bConfirmedProposal) {
            const Json jsPlanRef = {{"plan_id", strPlanId}, {"revision", u64Confirmed},
                                    {"sha256", planRevisionSha256(*optConfirmed)}};
            bool bUnsettled = false;
            if (!readUnsettledRecollectionTasks(ctx.m_meta, ctx.m_strProject, jsPlanRef,
                                                bUnsettled)) {
                return AlOutcome::failure("recollection_conflict", "采集结算记录暂不可核对");
            }
            if (bUnsettled) {
                return AlOutcome::failure("recollection_conflict",
                                          "请先处置该计划的采集任务、执行单和结项反馈");
            }
        }
    }
    uint64_t u64EventSeq = jsonUnsignedField(jsState, "event_seq") + 1;
    const Json jsCancellation = {{"type", "cancelled"},
                                 {"revision", u64Expected},
                                 {"reason", strReason},
                                 {"by", ctx.m_strActor},
                                 {"at", ctx.m_strCreatedAt},
                                 {"confirmed_revision",
                                  jsonUnsignedField(jsState, "confirmed_revision")}};
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(),
        planEventKey(ctx.m_strProject, strPlanId, u64EventSeq),
        dumpJson(Json{{"seq", u64EventSeq}, {"event", jsCancellation}})));
    // 曾经确认并占用的工作不因取消自动重新分配：预留键保留，本版不释放。
    jsState["status"] = "cancelled";
    jsState["event_seq"] = u64EventSeq;
    jsState["updated_at"] = ctx.m_strCreatedAt;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), planStateKey(ctx.m_strProject, strPlanId), dumpJson(jsState)));
    appendAudit(vWrites, ctx, "plan-cancel", strPlanId,
                {{"revision", u64Expected}, {"event_seq", u64EventSeq}});
    Json jsResponse = readPlanRevision(ctx.m_meta, ctx.m_strProject, strPlanId, u64Expected)
                          .value_or(Json::object());
    jsResponse["status"] = "cancelled";
    jsResponse["cancellation"] = jsCancellation;
    return AlOutcome::success(jsResponse);
}

// ---- 结果追加 ----

// 人工交接（无外部固定文件的 kind=handover/receipt）：只接受规范三字段正文，并把
// manifest_sha256 绑定到该确认版本冻结名单的 selection_digest。未知字段、超限、非规范
// 摘要一律拒绝；因此交接不能附带另一套名单或另一计划版本的结果。
constexpr std::size_t kAlMaxHandoverBytes = 2048;
constexpr std::size_t kAlMaxRecipientBytes = 256;

std::optional<AlOutcome> normalizeHandover(const Json &jsHandover, Json &jsOut) {
    if (!jsHandover.is_object()) {
        return AlOutcome::failure("invalid_request", "handover 必须是对象");
    }
    for (auto iterField = jsHandover.begin(); iterField != jsHandover.end(); ++iterField) {
        if (iterField.key() != "work_type" && iterField.key() != "recipient" &&
            iterField.key() != "manifest_sha256") {
            return AlOutcome::failure("invalid_request", "handover 包含未知字段",
                                      {{"field", iterField.key()}});
        }
    }
    const std::string strWorkType = stringField(jsHandover, "work_type");
    if (strWorkType != "annotation" && strWorkType != "recollection") {
        return AlOutcome::failure("invalid_request", "handover.work_type 无效",
                                  {{"work_type", strWorkType}});
    }
    const std::string strRecipient = stringField(jsHandover, "recipient");
    if (strRecipient.empty() || strRecipient.size() > kAlMaxRecipientBytes ||
        !sp::isValidUtf8(strRecipient)) {
        return AlOutcome::failure("invalid_request", "handover.recipient 无效");
    }
    const std::string strManifest = stringField(jsHandover, "manifest_sha256");
    if (!isHex64(strManifest)) {
        return AlOutcome::failure("invalid_request", "handover.manifest_sha256 无效");
    }
    const std::string strCanonical = canonicalJson(jsHandover);
    if (strCanonical.size() > kAlMaxHandoverBytes) {
        return AlOutcome::failure("invalid_request", "handover 超过长度上限");
    }
    jsOut = {{"work_type", strWorkType},
             {"recipient", strRecipient},
             {"manifest_sha256", strManifest}};
    return std::nullopt;
}

bool timeStrictlyAfter(const std::string &strLater, const std::string &strEarlier) {
    const auto optLater = parseRfc3339(strLater);
    const auto optEarlier = parseRfc3339(strEarlier);
    if (!optLater.has_value() || !optEarlier.has_value()) return false;
    return *optLater > *optEarlier;
}

bool timeStrictlyBeforeCommandSecond(const std::string &strValue,
                                     int64_t i64CommandNowMs) {
    if (i64CommandNowMs <= 0) return false;
    const auto optValue = parseRfc3339(strValue);
    if (!optValue.has_value()) return false;
    const int64_t i64ValueSeconds =
        std::chrono::duration_cast<std::chrono::seconds>(
            optValue->time_since_epoch())
            .count();
    const int64_t i64CommandSeconds = i64CommandNowMs / 1000;
    return i64ValueSeconds < i64CommandSeconds;
}

struct RecollectionExclusions {
    std::set<std::string> m_setInventoryEpisodes;
    std::set<std::string> m_setInventoryBatches;
    std::set<std::string> m_setInventorySources;
    std::set<std::string> m_setConsumedEpisodes;
    std::set<std::string> m_setConsumedSources;
    std::vector<Json> m_vecProtectedTuples;
};

RecollectionExclusions loadRecollectionExclusions(const Json &jsInventoryRecord) {
    RecollectionExclusions exclusions;
    const Json jsRecord = objectField(jsInventoryRecord, "record");
    const Json jsSelection = objectField(jsRecord, "selection_input");
    const auto fnReadStringSet = [](const Json &jsItems, std::set<std::string> &setOut) {
        if (!jsItems.is_array()) return;
        for (const Json &jsItem : jsItems) {
            if (jsItem.is_string() && !jsItem.get<std::string>().empty()) {
                setOut.insert(jsItem.get<std::string>());
            }
        }
    };
    fnReadStringSet(jsSelection.value("consumed_episode_ids", Json::array()),
                    exclusions.m_setConsumedEpisodes);
    fnReadStringSet(jsSelection.value("consumed_source_group_ids", Json::array()),
                    exclusions.m_setConsumedSources);
    const Json jsEpisodes = jsSelection.value("episodes", Json::array());
    if (jsEpisodes.is_array()) {
        for (const Json &jsEpisode : jsEpisodes) {
            const std::string strEpisodeId = stringField(jsEpisode, "episode_id");
            const std::string strBatchId = stringField(jsEpisode, "collection_batch_id");
            const std::string strSourceId = stringField(jsEpisode, "source_group_id");
            if (!strEpisodeId.empty()) exclusions.m_setInventoryEpisodes.insert(strEpisodeId);
            if (!strBatchId.empty()) exclusions.m_setInventoryBatches.insert(strBatchId);
            if (!strSourceId.empty()) exclusions.m_setInventorySources.insert(strSourceId);
            if (jsonBoolField(jsEpisode, "platform_protected") && !strEpisodeId.empty() &&
                !strBatchId.empty() && !strSourceId.empty()) {
                exclusions.m_vecProtectedTuples.push_back(
                    {{"episode_id", strEpisodeId},
                     {"collection_batch_id", strBatchId},
                     {"source_group_id", strSourceId}});
            }
        }
    }
    const Json jsProtected = jsSelection.value("protected_episodes", Json::array());
    if (jsProtected.is_array()) {
        for (const Json &jsTuple : jsProtected) {
            if (!jsTuple.is_object()) continue;
            exclusions.m_vecProtectedTuples.push_back(jsTuple);
        }
    }
    return exclusions;
}

bool matchesProtectedMembership(const RecollectionExclusions &exclusions,
                                const std::string &strEpisodeId,
                                const std::string &strBatchId,
                                const std::string &strSourceId) {
    for (const Json &jsTuple : exclusions.m_vecProtectedTuples) {
        const std::string strProtectedEpisode = stringField(jsTuple, "episode_id");
        const std::string strProtectedBatch = stringField(jsTuple, "collection_batch_id");
        const std::string strProtectedSource = stringField(jsTuple, "source_group_id");
        if ((!strProtectedEpisode.empty() && strProtectedEpisode == strEpisodeId) ||
            (!strProtectedBatch.empty() && strProtectedBatch == strBatchId) ||
            (!strProtectedSource.empty() && strProtectedSource == strSourceId)) {
            return true;
        }
    }
    return false;
}

// 当前复制的训练集合归属：键方案与 engine_training 完全一致。返回空表示“明确无记录”
// 或明确的 train；不可读/畸形/val/test（任意非 train）返回拒绝原因，信用一律不写。
std::optional<std::string> trainingSplitRejection(MetaState &meta,
                                                  const std::string &strSplitKey) {
    std::vector<MetaState::RawEntry> vEntries;
    if (!meta.scanGenericWithKeysChecked(MetaState::cfMeta(), strSplitKey, vEntries)) {
        return std::string("split_unreadable");
    }
    const MetaState::RawEntry *pEntry = nullptr;
    for (const MetaState::RawEntry &entry : vEntries) {
        if (entry.m_strKey == strSplitKey) {
            pEntry = &entry;
            break;
        }
    }
    if (pEntry == nullptr) return std::nullopt;
    try {
        const Json jsSplit = parseJsonStrict(pEntry->m_strValue, "training split");
        if (!jsSplit.is_object() || !jsSplit.contains("split") ||
            !jsSplit["split"].is_string()) {
            return std::string("split_malformed");
        }
        if (jsSplit["split"].get<std::string>() == "train") return std::nullopt;
        return std::string("split_not_train");
    } catch (const std::exception &) {
        return std::string("split_malformed");
    }
}

// 复采复核只承认逐集归一化 `qualified_evidence` 的稳定身份：分组（任务/场景）、
// episode、同源、采集批次与原始来源时间必须逐字段相等。任一字段变化都按“不再是同一条
// 已入账证据”处理，不能拿新采集或改名批次冒充原交付。
bool sameQualifiedEvidenceIdentity(const Json &jsLeft, const Json &jsRight) {
    if (!jsLeft.is_object() || !jsRight.is_object()) return false;
    for (const char *szField : {"episode_id", "source_group_id", "collection_batch_id",
                                "task_id", "scene_id", "started_at"}) {
        const std::string strLeft = stringField(jsLeft, szField);
        if (strLeft.empty() || strLeft != stringField(jsRight, szField)) return false;
    }
    return true;
}

// 把一份归一化结果记录中的非空合格证据按 episode 建索引；重复 episode 单独标记，复核时
// 一律按不确定/无效处理，绝不任选其中一条。
void indexQualifiedEvidence(const Json &jsRecord, std::map<std::string, Json> &mapOut,
                            std::set<std::string> &setDuplicates) {
    mapOut.clear();
    setDuplicates.clear();
    const Json jsEpisodes = jsRecord.value("episodes", Json::array());
    if (!jsEpisodes.is_array()) return;
    for (const Json &jsEpisode : jsEpisodes) {
        const Json jsQualified = objectField(jsEpisode, "qualified_evidence");
        if (jsQualified.empty()) continue;
        const std::string strEpisodeId = stringField(jsQualified, "episode_id");
        if (strEpisodeId.empty()) continue;
        if (mapOut.contains(strEpisodeId)) {
            setDuplicates.insert(strEpisodeId);
            continue;
        }
        mapOut[strEpisodeId] = jsQualified;
    }
}

// 复核通道的逐集对象索引：即使该集已没有合格证据，也必须能找到 episode 对象上的
// 显式撤销标记与验证原因。重复 episode 不任选其一。
void indexEpisodeObjects(const Json &jsRecord, std::map<std::string, Json> &mapOut,
                         std::set<std::string> &setDuplicates) {
    mapOut.clear();
    setDuplicates.clear();
    const Json jsEpisodes = jsRecord.value("episodes", Json::array());
    if (!jsEpisodes.is_array()) return;
    for (const Json &jsEpisode : jsEpisodes) {
        const std::string strEpisodeId = stringField(jsEpisode, "episode_id");
        if (strEpisodeId.empty()) continue;
        if (mapOut.contains(strEpisodeId)) {
            setDuplicates.insert(strEpisodeId);
            continue;
        }
        mapOut[strEpisodeId] = jsEpisode;
    }
}

// 证据实现单元只有在服务端权威/质检状态已明确撤销该集、且已完成归一化核验时才输出
// 显式撤销标记。cv16 只接受规范形状：
//   "verified_revocation": {"verified": true, "reason": "...",
//                           "identity": {episode_id, source_group_id,
//                                        collection_batch_id, task_id,
//                                        scene_id, started_at}}
// 且 identity 必须与被复核入账条目的稳定身份逐字段相等。verified=false、仅 status、
// 缺 reason/identity 或身份来自另一集/批次都 fail-closed 为未撤销，不能写成 invalid。
bool verifiedRevocationReason(const Json &jsEpisode, const Json &jsCreditedIdentity,
                              std::string &strReasonOut) {
    const Json jsMarker = objectField(jsEpisode, "verified_revocation");
    if (jsMarker.empty() || !jsonBoolField(jsMarker, "verified")) return false;
    const std::string strReason = stringField(jsMarker, "reason");
    if (strReason.empty() || strReason.size() > kAlMaxReasonBytes) return false;
    const Json jsIdentity = objectField(jsMarker, "identity");
    if (jsIdentity.empty() ||
        !sameQualifiedEvidenceIdentity(jsIdentity, jsCreditedIdentity)) {
        return false;
    }
    strReasonOut = strReason;
    return true;
}

bool splitReadIsUnknown(const std::string &strReason) {
    return strReason == "split_unreadable" || strReason == "split_malformed";
}

// 类型化结果只绑定到精确确认版本中匹配的任务×场景分组；annotation/quality 还须
// 指向该分组已冻结选中（或建议复用）的具体 episode、派生包与集号。只比对冻结名单，
// 不改写服务端质检/审核状态，也不计入复采合格数。
const Json *findTypedTargetGroup(const Json &jsPlan, const std::string &strTaskId,
                                 const std::string &strSceneId) {
    const auto iterGroups = jsPlan.find("groups");
    if (iterGroups == jsPlan.end() || !iterGroups->is_array()) return nullptr;
    for (const Json &jsGroup : *iterGroups) {
        if (stringField(jsGroup, "task_id") == strTaskId &&
            stringField(jsGroup, "scene_id") == strSceneId) {
            return &jsGroup;
        }
    }
    return nullptr;
}

bool typedAssociationMatchesEntry(const Json &jsEntry, const Json &jsAssociation) {
    if (stringField(jsEntry, "episode_id") !=
        stringField(jsAssociation, "episode_id")) {
        return false;
    }
    const Json jsDerived = objectField(objectField(jsEntry, "evidence"), "derived");
    if (stringField(jsDerived, "package_id") !=
        stringField(jsAssociation, "package_id")) {
        return false;
    }
    uint64_t u64AssociationIndex = 0;
    if (!jsonUnsigned(jsAssociation.value("episode_index", Json()),
                     u64AssociationIndex)) {
        return false;
    }
    return jsonUnsignedField(jsDerived, "episode_index",
                             std::numeric_limits<uint64_t>::max()) ==
           u64AssociationIndex;
}

bool typedAssociationMatchesGroup(const Json &jsGroup, const Json &jsAssociation) {
    if (stringField(jsAssociation, "episode_id").empty() ||
        stringField(jsAssociation, "package_id").empty()) {
        return false;
    }
    for (const char *szList : {"selected", "reuse_recommendations"}) {
        const auto iterList = jsGroup.find(szList);
        if (iterList == jsGroup.end() || !iterList->is_array()) continue;
        for (const Json &jsEntry : *iterList) {
            if (typedAssociationMatchesEntry(jsEntry, jsAssociation)) return true;
        }
    }
    return false;
}

// 归一化固定引用必须仍是完整 pin（包/版本/清单摘要/路径/摘要），并且带证据实现单元
// 从实际读取得到的 blob_id/size_bytes；不接受只带路径或观察投影的残缺对象。
bool normalizedFixedRefPresent(const Json &jsRef) {
    if (!jsRef.is_object()) return false;
    const std::string strPackageId = stringField(jsRef, "package_id");
    const std::string strManifestDigest = stringField(jsRef, "manifest_digest");
    const std::string strPath = stringField(jsRef, "path");
    const std::string strSha256 = stringField(jsRef, "sha256");
    const std::string strBlobId = stringField(jsRef, "blob_id");
    if (!validOpaqueId(strPackageId) || strPackageId.size() != 32) return false;
    if (!validOpaqueId(strBlobId)) return false;
    uint64_t u64Version = 0;
    if (!jsonUnsigned(jsRef.value("version", Json()), u64Version) || u64Version == 0 ||
        u64Version > static_cast<uint64_t>(nMaxPackageVersion)) {
        return false;
    }
    uint64_t u64Size = 0;
    if (!jsonUnsigned(jsRef.value("size_bytes", Json()), u64Size)) return false;
    if (!isHex64(strManifestDigest) || !isHex64(strSha256)) return false;
    return !strPath.empty() && strPath.size() <= 1024;
}

bool sameFixedPin(const Json &jsLeft, const Json &jsRight) {
    if (!jsLeft.is_object() || !jsRight.is_object()) return false;
    return stringField(jsLeft, "package_id") == stringField(jsRight, "package_id") &&
           jsonUnsignedField(jsLeft, "version") ==
               jsonUnsignedField(jsRight, "version") &&
           stringField(jsLeft, "manifest_digest") ==
               stringField(jsRight, "manifest_digest") &&
           stringField(jsLeft, "path") == stringField(jsRight, "path") &&
           stringField(jsLeft, "sha256") == stringField(jsRight, "sha256");
}

const Json *guardArrayField(const Json &jsGuards, const char *szField) {
    const auto iterField = jsGuards.find(szField);
    if (iterField == jsGuards.end() || !iterField->is_array()) return nullptr;
    return &*iterField;
}

// 包 guard 必须仍然钉住该引用当时的 PUBLISHED 版本与清单摘要；空摘要或不可读条目不算。
bool guardPackageMatches(const Json &jsGuards, const Json &jsRef) {
    const Json *pPackages = guardArrayField(jsGuards, "packages");
    if (pPackages == nullptr) return false;
    const std::string strPackageId = stringField(jsRef, "package_id");
    const uint64_t u64Version = jsonUnsignedField(jsRef, "version");
    const std::string strManifestDigest = stringField(jsRef, "manifest_digest");
    for (const Json &jsEntry : *pPackages) {
        if (stringField(jsEntry, "package_id") != strPackageId ||
            jsonUnsignedField(jsEntry, "version") != u64Version ||
            stringField(jsEntry, "manifest_digest") != strManifestDigest) {
            continue;
        }
        const std::string strDigest = stringField(jsEntry, "digest");
        if (!jsonBoolField(jsEntry, "present") ||
            stringField(jsEntry, "state") != "PUBLISHED" || strDigest.empty() ||
            strDigest == "unreadable") {
            continue;
        }
        return true;
    }
    return false;
}

// 对象 guard 以精确 blob_id 标识，而不是 guard 当前记录的单一路径：同一 blob 的合法
// 路径别名不应被误判。必须仍为 COMMITTED，期望/实际摘要与大小都等于引用声明值。
bool guardObjectMatches(const Json &jsGuards, const Json &jsRef) {
    const Json *pObjects = guardArrayField(jsGuards, "objects");
    if (pObjects == nullptr) return false;
    const std::string strBlobId = stringField(jsRef, "blob_id");
    const std::string strSha256 = stringField(jsRef, "sha256");
    uint64_t u64Size = 0;
    if (!jsonUnsigned(jsRef.value("size_bytes", Json()), u64Size)) return false;
    for (const Json &jsEntry : *pObjects) {
        if (stringField(jsEntry, "blob_id") != strBlobId) continue;
        uint64_t u64ExpectedSize = 0;
        if (!jsEntry.contains("expected_size_bytes") ||
            !jsonUnsigned(jsEntry["expected_size_bytes"], u64ExpectedSize) ||
            u64ExpectedSize != u64Size) {
            continue;
        }
        uint64_t u64ActualSize = 0;
        if (!jsEntry.contains("size_bytes") ||
            !jsonUnsigned(jsEntry["size_bytes"], u64ActualSize) ||
            u64ActualSize != u64Size) {
            continue;
        }
        const std::string strDigest = stringField(jsEntry, "digest");
        if (!jsonBoolField(jsEntry, "present") ||
            stringField(jsEntry, "state") != "COMMITTED" ||
            stringField(jsEntry, "expected_sha256") != strSha256 ||
            stringField(jsEntry, "sha256") != strSha256 || strDigest.empty() ||
            strDigest == "unreadable") {
            continue;
        }
        return true;
    }
    return false;
}

// 从复制元数据核对固定引用的包版本清单确实把 ref.path 解析到声称的 blob_id。
// 只读已提交元数据，不读 Blob 正文，也不改变 cv14 语义。
std::optional<std::string> pinnedManifestBlobMismatch(MetaState &meta,
                                                      const std::string &strProject,
                                                      const Json &jsRef) {
    const std::string strPackageId = stringField(jsRef, "package_id");
    const uint64_t u64Version = jsonUnsignedField(jsRef, "version");
    const std::string strManifestDigest = stringField(jsRef, "manifest_digest");
    const std::string strPath = stringField(jsRef, "path");
    const std::string strBlobId = stringField(jsRef, "blob_id");
    const auto optPackage = readPackageMetaStrict(meta, strPackageId);
    if (!optPackage.has_value()) return std::string("package_missing");
    if (packageFromJson(*optPackage).m_strProjectId != strProject) {
        return std::string("package_cross_project");
    }
    const auto optRaw = meta.getPackageVersion(strPackageId, u64Version);
    if (!optRaw.has_value()) return std::string("version_missing");
    const VersionStore version = versionFromJson(*optRaw);
    if (version.m_strPackageId != strPackageId || version.m_u64Version != u64Version) {
        return std::string("version_mismatch");
    }
    if (version.m_strState != "PUBLISHED") return std::string("version_not_published");
    if (version.m_strManifestDigest != strManifestDigest) {
        return std::string("version_manifest_mismatch");
    }
    if (!version.m_optManifest.has_value() || !version.m_optManifest->is_object()) {
        return std::string("manifest_missing");
    }
    const auto iterEntries = version.m_optManifest->find("entries");
    if (iterEntries == version.m_optManifest->end() || !iterEntries->is_array()) {
        return std::string("manifest_entries_missing");
    }
    int nPathMatches = 0;
    bool bBlobMatch = false;
    for (const Json &jsEntry : *iterEntries) {
        if (!jsEntry.is_object() || stringField(jsEntry, "path") != strPath) continue;
        ++nPathMatches;
        if (stringField(jsEntry, "blob_id") == strBlobId) bBlobMatch = true;
    }
    if (nPathMatches != 1) return std::string("manifest_path_not_unique");
    if (!bBlobMatch) return std::string("manifest_blob_mismatch");
    return std::nullopt;
}

// 内部 CT 来源必须是固定四字段对象；未知字段/非规范标识一律拒绝。公开路径不会调用，
// 因此不改变任何既有 plan-record 输入/响应。
std::optional<AlOutcome> normalizeCollectionFeedbackOrigin(const Json &jsOrigin,
                                                           Json &jsOut) {
    if (!jsOrigin.is_object()) {
        return AlOutcome::failure("invalid_request", "内部来源必须是对象");
    }
    static const std::set<std::string> s_setAllowed = {
        "collection_task_id", "collection_task_revision", "closure_id",
        "collection_batch_id"};
    for (auto iterField = jsOrigin.begin(); iterField != jsOrigin.end(); ++iterField) {
        if (!s_setAllowed.contains(iterField.key())) {
            return AlOutcome::failure("invalid_request", "内部来源包含未知字段",
                                      {{"field", iterField.key()}});
        }
    }
    const std::string strTaskId = stringField(jsOrigin, "collection_task_id");
    const std::string strClosureId = stringField(jsOrigin, "closure_id");
    const std::string strBatchId = stringField(jsOrigin, "collection_batch_id");
    uint64_t u64TaskRevision = 0;
    if (!validOpaqueId(strTaskId) || !validOpaqueId(strClosureId) ||
        !validOpaqueId(strBatchId) ||
        !jsonUnsigned(jsOrigin.value("collection_task_revision", Json()), u64TaskRevision) ||
        u64TaskRevision == 0) {
        return AlOutcome::failure("invalid_request", "内部来源标识无效");
    }
    jsOut = {{"collection_task_id", strTaskId},
             {"collection_task_revision", u64TaskRevision},
             {"closure_id", strClosureId},
             {"collection_batch_id", strBatchId}};
    return std::nullopt;
}

// 内部结果重放必须同时匹配证据摘要、来源对象与来源指纹；公开路径保持原判据不变。
bool collectionFeedbackOriginMatches(const Json &jsExisting, const Json &jsOrigin) {
    if (jsOrigin.empty()) return true;
    const auto iterOrigin = jsExisting.find(kAlCollectionFeedbackOriginField);
    if (iterOrigin == jsExisting.end() || !iterOrigin->is_object()) return false;
    if (canonicalJson(*iterOrigin) != canonicalJson(jsOrigin)) return false;
    return stringField(jsExisting, "origin_fingerprint") ==
           collectionFeedbackOriginFingerprint(jsOrigin);
}

AlOutcome handlePlanRecord(AlContext &ctx, const Json &jsInput,
                           std::vector<MetaState::RawWrite> &vWrites,
                           bool bTypedResultEnvelope,
                           const Json &jsInternalOrigin = Json::object()) {
    const std::string strPlanId = stringField(jsInput, "plan_id");
    const auto optState = readPlanState(ctx.m_meta, ctx.m_strProject, strPlanId);
    if (!optState.has_value()) {
        return AlOutcome::failure("not_found", "计划不存在", {{"plan_id", strPlanId}});
    }
    Json jsState = *optState;
    uint64_t u64Expected = 0;
    uint64_t u64Confirmed = 0;
    if (!jsonUnsigned(jsInput.value("expected_revision", Json()), u64Expected) ||
        !jsonUnsigned(jsState.value("confirmed_revision", Json()), u64Confirmed)) {
        return AlOutcome::failure("invalid_request", "expected_revision 无效");
    }
    const bool bRevisionConfirmed = u64Expected == u64Confirmed ||
        planRevisionConfirmed(ctx.m_meta, ctx.m_strProject, strPlanId, u64Expected);
    const auto optPlan =
        readPlanRevision(ctx.m_meta, ctx.m_strProject, strPlanId, u64Expected);
    if (!bRevisionConfirmed || !optPlan.has_value()) {
        return AlOutcome::failure("invalid_state", "结果只能绑定精确的已确认版本",
                                  {{"confirmed_revision", u64Confirmed},
                                   {"requested_revision", u64Expected}});
    }
    const std::string strKind = stringField(jsInput, "kind");
    if (!recordKinds().contains(strKind)) {
        return AlOutcome::failure("invalid_request", "kind 不受支持", {{"kind", strKind}});
    }
    if (optPlan->contains("proposal_ref") && jsInternalOrigin.empty() &&
        (strKind == "handover" || strKind == "recollection")) {
        return AlOutcome::failure("recollection_conflict",
                                  "提案复采须通过采集执行单交接和结项回写");
    }
    const std::string strReason = stringField(jsInput, "reason");
    if (strReason.empty() || strReason.size() > kAlMaxReasonBytes) {
        return AlOutcome::failure("invalid_request", "reason 必填");
    }
    Json jsCollectionOrigin = Json::object();
    if (!jsInternalOrigin.empty()) {
        if (bTypedResultEnvelope) {
            return AlOutcome::failure("invalid_request",
                                      "内部 CT 反馈不允许类型化结果信封");
        }
        if (strKind != "recollection") {
            return AlOutcome::failure("invalid_request",
                                      "内部 CT 反馈只允许 recollection");
        }
        if (const auto optError =
                normalizeCollectionFeedbackOrigin(jsInternalOrigin, jsCollectionOrigin)) {
            return *optError;
        }
        // 保留标记必须与可信内部来源逐字节一致；公开调用不传内部来源，因此同名字段
        // 不会激活内部路径，也不会被持久化。
        const auto iterMarker = jsInput.find(kAlCollectionFeedbackOriginField);
        if (iterMarker == jsInput.end() || !iterMarker->is_object() ||
            canonicalJson(*iterMarker) != canonicalJson(jsCollectionOrigin)) {
            return AlOutcome::failure("invalid_request",
                                      "内部来源标记与可信来源不一致");
        }
    }
    const Json jsArtifact = jsInput.value("artifact", Json::object());
    const bool bHasArtifact = jsArtifact.is_object() && !jsArtifact.empty();
    if (bHasArtifact && !validArtifactShape(jsArtifact)) {
        return AlOutcome::failure("invalid_artifact", "artifact 固定引用不完整");
    }
    // 人工交接/回执允许不带外部固定文件；其他结果必须有可核验的固定 artifact。
    const bool bManualHandover = !bHasArtifact;
    if (bManualHandover && strKind != "handover" && strKind != "receipt") {
        return AlOutcome::failure("invalid_artifact", "该 kind 必须提供固定 artifact");
    }
    uint64_t u64Seq = jsonUnsignedField(jsState, "record_seq") + 1;
    Json jsStored = {{"schema_version", 1},
                     {"plan_id", strPlanId},
                     {"revision", u64Expected},
                     {"seq", u64Seq},
                     {"kind", strKind},
                     {"reason", strReason},
                     {"project_id", ctx.m_strProject},
                     // 外部执行方声明原样保留供审计，但绝不直接计作合格示范或训练使用。
                     {"declared", jsInput.value("declared", Json())},
                     {"counts_toward_target", false},
                     {"content", jsInput.value("content", Json())},
                     {"appended_by", ctx.m_strActor},
                     {"appended_at", ctx.m_strCreatedAt}};
    if (!jsCollectionOrigin.empty()) {
        jsStored[kAlCollectionFeedbackOriginField] = jsCollectionOrigin;
        jsStored["origin_fingerprint"] =
            collectionFeedbackOriginFingerprint(jsCollectionOrigin);
    }
    Json jsHandoverResponse = nullptr;
    std::string strResultKey;
    bool bRecollectionRecord = (strKind == "recollection");
    const bool bTypedRecord = bTypedResultEnvelope && typedResultKinds().contains(strKind);
    std::string strTypedResultKey;
    std::string strTypedResultId;
    uint64_t u64TypedResultRevision = 0;
    std::string strTypedEvidenceState;
    if (bManualHandover) {
        Json jsHandover;
        if (const auto optError =
                normalizeHandover(jsInput.value("handover", Json()), jsHandover)) {
            return *optError;
        }
        // 交接名单摘要必须精确等于该确认版本冻结名单的摘要：不得附带另一套名单或
        // 另一个计划版本的结果。
        const std::string strSelection = stringField(*optPlan, "selection_digest");
        if (strSelection.empty() ||
            stringField(jsHandover, "manifest_sha256") != strSelection) {
            return AlOutcome::failure(
                "evidence_changed", "交接名单摘要与该确认版本的固定名单不一致",
                {{"plan_id", strPlanId}, {"revision", u64Expected}});
        }
        jsStored["handover"] = jsHandover;
        jsStored["selection_digest"] = strSelection;
        jsHandoverResponse = jsHandover;
    } else {
        const Json jsPrepared = jsInput.value("prepared", Json());
        const Json jsRecord = objectField(jsPrepared, "record");
        if (jsRecord.empty()) {
            return AlOutcome::failure("invalid_evidence", "缺少已准备的结果证据");
        }
        const std::string strDigest = evidenceDigest(jsRecord);
        if (stringField(jsInput, "evidence_digest") != strDigest) {
            return AlOutcome::failure("invalid_evidence", "结果证据摘要不一致");
        }
        if (!guardsCurrent(ctx, jsPrepared)) {
            return AlOutcome::failure("evidence_unavailable", "结果证据引用已不可用");
        }
        // 归一化结果必须声明并匹配实际目标计划与精确版本；不接受其他计划/版本的结果。
        if (stringField(jsRecord, "plan_id") != strPlanId ||
            jsonUnsignedField(jsRecord, "plan_revision") != u64Expected) {
            return AlOutcome::failure(
                "invalid_evidence", "结果记录的 plan_id/plan_revision 与目标不一致",
                {{"plan_id", strPlanId}, {"revision", u64Expected}});
        }
        // 类型化结果只接受解析通道产出的归一化记录：缺少 result_type 标记一律拒绝，
        // 防止裸 cv15 命令绕过解析器把自填字段直接登记为类型化证据。旧 cv14 复采/
        // 回执记录没有该标记，仍走原有分支不变。
        if (bTypedRecord) {
            const std::string strResultType = stringField(jsRecord, "result_type");
            if (strResultType.empty()) {
                return AlOutcome::failure(
                    "invalid_evidence",
                    "类型化结果缺少 result_type 标记，不能绕过解析通道");
            }
            if (strResultType != strKind) {
                return AlOutcome::failure(
                    "invalid_evidence", "结果 result_type 与请求 kind 不一致",
                    {{"kind", strKind}, {"result_type", strResultType}});
            }
            strTypedResultId = stringField(jsRecord, "result_id");
            u64TypedResultRevision = jsonUnsignedField(jsRecord, "revision");
            if (strTypedResultId.empty() || strTypedResultId.size() > 256 ||
                u64TypedResultRevision == 0) {
                return AlOutcome::failure("invalid_evidence",
                                          "类型化结果缺少稳定 result_id/revision");
            }
            const Json *pGroup = findTypedTargetGroup(
                *optPlan, stringField(jsRecord, "task_id"),
                stringField(jsRecord, "scene_id"));
            if (pGroup == nullptr) {
                return AlOutcome::failure(
                    "invalid_evidence", "结果任务/场景不在该确认版本的分组中",
                    {{"task_id", stringField(jsRecord, "task_id")},
                     {"scene_id", stringField(jsRecord, "scene_id")}});
            }
            // annotation/quality 必须指向该分组冻结名单中的具体 episode 与派生包；
            // 类型化结果不参与复采计数，因此不实现以精确身份入账的 schema 扩展。
            if (strKind == "annotation" || strKind == "quality") {
                const Json jsAssociation = objectField(jsRecord, "association");
                if (jsAssociation.empty() ||
                    !typedAssociationMatchesGroup(*pGroup, jsAssociation)) {
                    return AlOutcome::failure(
                        "invalid_evidence",
                        "标注/质量结果未绑定到该分组已冻结的 episode 与派生包",
                        {{"episode_id", stringField(jsAssociation, "episode_id")},
                         {"package_id", stringField(jsAssociation, "package_id")}});
                }
            }
            // Oracle finding（仅 cv15）：归一化结果的验证状态、必需固定引用与 guard 必须
            // 自洽。cv14 旧 record 不进入本分支，语义保持不变。
            const Json jsVerification = objectField(jsRecord, "verification");
            strTypedEvidenceState = stringField(jsVerification, "status");
            if (stringField(jsVerification, "byte_validation") != "passed") {
                return AlOutcome::failure(
                    "invalid_evidence", "类型化结果缺少实际字节校验",
                    {{"kind", strKind}});
            }
            const bool bAuditOnly = strTypedEvidenceState == "audit_only";
            if (strTypedEvidenceState != "unverified" && !bAuditOnly) {
                return AlOutcome::failure(
                    "invalid_evidence", "类型化结果验证状态仅允许 unverified/audit_only",
                    {{"kind", strKind}, {"status", strTypedEvidenceState}});
            }
            if (strKind == "validation") {
                const Json jsValidation = objectField(jsRecord, "validation");
                const Json jsValidationFeedback =
                    objectField(jsValidation, "feedback");
                const std::string strDatasetRole =
                    stringField(jsValidationFeedback, "dataset_role");
                if (strDatasetRole != "validation" && strDatasetRole != "diagnostic" &&
                    strDatasetRole != "independent_test") {
                    return AlOutcome::failure(
                        "invalid_evidence", "验证结果 dataset_role 不受支持",
                        {{"dataset_role", strDatasetRole}});
                }
                const bool bIndependentTest = strDatasetRole == "independent_test";
                // 独立测试必须且只能审计登记；其他验证/诊断角色不得冒用 audit_only。
                if (bIndependentTest != bAuditOnly) {
                    return AlOutcome::failure(
                        "invalid_evidence",
                        "独立测试必须为 audit_only，其他验证角色不得为 audit_only",
                        {{"dataset_role", strDatasetRole}});
                }
            } else if (bAuditOnly) {
                return AlOutcome::failure(
                    "invalid_evidence", "仅 independent_test 验证结果允许 audit_only",
                    {{"kind", strKind}});
            }
            // 顶层 artifact 必须仍是被请求的那个完整固定 pin；不能由正文另指一套文件。
            const Json jsRecordArtifact = objectField(jsRecord, "artifact");
            if (!normalizedFixedRefPresent(jsRecordArtifact) ||
                !sameFixedPin(jsRecordArtifact, jsArtifact)) {
                return AlOutcome::failure(
                    "invalid_evidence", "类型化结果 artifact 缺失或与请求固定引用不一致",
                    {{"kind", strKind}});
            }
            std::vector<Json> vRequiredRefs = {jsRecordArtifact};
            if (strKind == "annotation") {
                vRequiredRefs.push_back(objectField(jsRecord, "annotation_ref"));
            } else if (strKind == "quality") {
                vRequiredRefs.push_back(objectField(jsRecord, "qc_ref"));
                vRequiredRefs.push_back(objectField(jsRecord, "review_ref"));
            } else if (strKind == "training") {
                vRequiredRefs.push_back(objectField(jsRecord, "usage_ref"));
            } else {
                vRequiredRefs.push_back(objectField(jsRecord, "feedback_ref"));
                // 验证报告的子引用只有实际完成字节核验的才要求 guard 覆盖；缺失/不可读
                // 条目必须带显式的未解析标记，不能伪装成已核对。
                const Json jsValidationRecord = objectField(jsRecord, "validation");
                if (!jsValidationRecord.contains("nested_refs") ||
                    !jsValidationRecord["nested_refs"].is_array()) {
                    return AlOutcome::failure(
                        "invalid_evidence", "验证结果缺少嵌套引用清单",
                        {{"kind", strKind}});
                }
                const Json &jsNestedRefs = jsValidationRecord["nested_refs"];
                for (const Json &jsNested : jsNestedRefs) {
                    if (!jsNested.is_object()) {
                        return AlOutcome::failure(
                            "invalid_evidence", "验证结果嵌套引用形状非法",
                            {{"kind", strKind}});
                    }
                    const std::string strResolution =
                        stringField(jsNested, "resolution");
                    if (strResolution.empty()) {
                        return AlOutcome::failure(
                            "invalid_evidence", "验证结果嵌套引用缺少解析状态",
                            {{"kind", strKind}});
                    }
                    if (strResolution != "bytes_verified") continue;
                    vRequiredRefs.push_back(jsNested);
                }
            }
            const Json jsGuards = objectField(jsPrepared, "guards");
            if (!jsonBoolField(jsGuards, "complete")) {
                return AlOutcome::failure("invalid_evidence",
                                          "类型化结果证据守卫不完整",
                                          {{"kind", strKind}});
            }
            // 严格固定 pin 标记只由类型化证据实现单元写入；缺失即不是可登记的严格快照。
            if (!jsonBoolField(jsGuards, "strict_fixed_pins")) {
                return AlOutcome::failure(
                    "invalid_evidence", "类型化结果缺少严格固定 pin 标记",
                    {{"kind", strKind}});
            }
            for (const Json &jsRef : vRequiredRefs) {
                if (!normalizedFixedRefPresent(jsRef)) {
                    return AlOutcome::failure(
                        "invalid_evidence", "类型化结果缺少完整固定引用",
                        {{"kind", strKind},
                         {"package_id", stringField(jsRef, "package_id")},
                         {"path", stringField(jsRef, "path")}});
                }
                if (const auto optReason = pinnedManifestBlobMismatch(
                        ctx.m_meta, ctx.m_strProject, jsRef);
                    optReason.has_value()) {
                    return AlOutcome::failure(
                        "invalid_evidence", "固定引用的包清单未解析到声称的 Blob",
                        {{"kind", strKind},
                         {"package_id", stringField(jsRef, "package_id")},
                         {"version", jsonUnsignedField(jsRef, "version")},
                         {"path", stringField(jsRef, "path")},
                         {"blob_id", stringField(jsRef, "blob_id")},
                         {"reason", *optReason}});
                }
                if (!guardPackageMatches(jsGuards, jsRef)) {
                    return AlOutcome::failure(
                        "invalid_evidence", "类型化结果缺少匹配的已发布包 guard",
                        {{"kind", strKind},
                         {"package_id", stringField(jsRef, "package_id")},
                         {"version", jsonUnsignedField(jsRef, "version")}});
                }
                if (!guardObjectMatches(jsGuards, jsRef)) {
                    return AlOutcome::failure(
                        "invalid_evidence", "类型化结果缺少匹配的已提交对象 guard",
                        {{"kind", strKind},
                         {"blob_id", stringField(jsRef, "blob_id")},
                         {"sha256", stringField(jsRef, "sha256")}});
                }
            }
            strTypedResultKey = typedResultKey(
                ctx.m_strProject, strPlanId, u64Expected, strKind, strTypedResultId,
                u64TypedResultRevision);
            if (const auto optExisting =
                    readRecord(ctx.m_meta, strTypedResultKey,
                               "active learning typed result");
                optExisting.has_value()) {
                if (stringField(*optExisting, "evidence_digest") == strDigest) {
                    // 同一 project/计划版本/类型/result_id/revision 同摘要：返回首次
                    // 结果，不追加新记录，也不推进 record_seq。
                    return AlOutcome::success(
                        optExisting->value("response", Json::object()));
                }
                return AlOutcome::failure(
                    "record_conflict", "同一类型结果身份已登记不同内容",
                    {{"plan_id", strPlanId},
                     {"plan_revision", u64Expected},
                     {"result_type", strKind},
                     {"result_id", strTypedResultId},
                     {"result_revision", u64TypedResultRevision}});
            }
        }
        jsStored["artifact"] = jsArtifact;
        jsStored["record"] = jsRecord;
        jsStored["guards"] = jsPrepared.value("guards", Json::object());
        jsStored["evidence_digest"] = strDigest;

        if (strKind == "recollection") {
            const std::string strResultId = stringField(jsRecord, "result_id");
            const uint64_t u64ResultRevision = jsonUnsignedField(jsRecord, "revision");
            const bool bResultIdentity = !strResultId.empty() &&
                                         strResultId.size() <= 256 &&
                                         u64ResultRevision > 0;
            Json jsCredit = {{"credited", Json::array()},
                             {"unverified", Json::array()},
                             {"counts_toward_target", false}};
            if (bResultIdentity) {
                strResultKey = collectionFeedbackResultKey(
                    ctx.m_strProject, strPlanId, u64Expected, strResultId, u64ResultRevision,
                    jsCollectionOrigin);
                if (const auto optExisting =
                        readRecord(ctx.m_meta, strResultKey, "active learning result credit");
                    optExisting.has_value()) {
                    if (jsCollectionOrigin.empty()) {
                        // 公开路径完全保持原判据/文案/响应。
                        if (stringField(*optExisting, "evidence_digest") == strDigest) {
                            // 同一 result_id/revision 同内容重放：返回首次结果，不重复计数。
                            return AlOutcome::success(
                                optExisting->value("response", Json::object()));
                        }
                        return AlOutcome::failure(
                            "record_conflict", "同一 result_id/revision 已登记不同内容",
                            {{"plan_id", strPlanId},
                             {"plan_revision", u64Expected},
                             {"result_id", strResultId},
                             {"result_revision", u64ResultRevision}});
                    }
                    const bool bSameOrigin =
                        collectionFeedbackOriginMatches(*optExisting, jsCollectionOrigin);
                    if (bSameOrigin &&
                        stringField(*optExisting, "evidence_digest") == strDigest) {
                        // 同一内部来源与结果身份同内容重放：返回首次结果，不重复计数。
                        return AlOutcome::success(
                            optExisting->value("response", Json::object()));
                    }
                    return AlOutcome::failure(
                        "record_conflict", "同一内部结果身份已登记不同内容或来源",
                        {{"plan_id", strPlanId},
                         {"plan_revision", u64Expected},
                         {"result_id", strResultId},
                         {"result_revision", u64ResultRevision},
                         {"reason", bSameOrigin ? "content_mismatch" : "origin_mismatch"}});
                }
                if (!jsCollectionOrigin.empty()) {
                    // CT 路径只读取自己的命名空间。公开结果即使 result_id/revision 相同，
                    // 也绝不能被当作 CT 回执；明确失败而不静默生成并行身份。公开路径
                    // 不执行本检查，既有响应与历史保持不变。
                    const std::string strPublicKey =
                        resultCreditKey(ctx.m_strProject, strPlanId, u64Expected, strResultId,
                                        u64ResultRevision);
                    if (readRecord(ctx.m_meta, strPublicKey,
                                   "active learning public result credit")
                            .has_value()) {
                        return AlOutcome::failure(
                            "record_conflict",
                            "同一 result_id/revision 已被公开结果占用，不能作为采集回执",
                            {{"plan_id", strPlanId},
                             {"plan_revision", u64Expected},
                             {"result_id", strResultId},
                             {"result_revision", u64ResultRevision},
                             {"reason", "foreign_public_result"}});
                    }
                }
            }
            const std::string strConfirmedAt =
                planConfirmedAt(ctx.m_meta, ctx.m_strProject, strPlanId, u64Expected);
            const auto optInventory =
                loadInventory(ctx.m_meta, ctx.m_strProject,
                              stringField(*optPlan, "inventory_id"));
            RecollectionExclusions exclusions;
            bool bInventoryAvailable = false;
            if (optInventory.has_value()) {
                const Json jsInventoryRecord =
                    objectField(optInventory->m_jsRecord, "record");
                if (jsInventoryRecord.is_object() &&
                    objectField(jsInventoryRecord, "selection_input").is_object()) {
                    bInventoryAvailable = true;
                    exclusions = loadRecollectionExclusions(optInventory->m_jsRecord);
                }
            }
            std::map<std::pair<std::string, std::string>, uint64_t> mapTargets;
            const Json jsPlanGroups = optPlan->value("groups", Json::array());
            if (jsPlanGroups.is_array()) {
                for (const Json &jsGroup : jsPlanGroups) {
                    mapTargets[{stringField(jsGroup, "task_id"),
                                stringField(jsGroup, "scene_id")}] =
                        jsonUnsignedField(jsGroup, "recollection_target");
                }
            }
            std::map<std::pair<std::string, std::string>, uint64_t> mapCounts;
            for (const JsonRecord &counter :
                 scanRecords(ctx.m_meta,
                             creditCounterPrefix(ctx.m_strProject, strPlanId, u64Expected),
                             "active learning credit counter")) {
                const std::string strTask = stringField(counter.m_jsRecord, "task_id");
                const std::string strScene = stringField(counter.m_jsRecord, "scene_id");
                if (strTask.empty() || strScene.empty()) continue;
                mapCounts[{strTask, strScene}] =
                    jsonUnsignedField(counter.m_jsRecord, "qualified_count");
            }
            std::set<std::string> setSeenEpisodes;
            std::set<std::string> setSeenSources;
            const auto fnUnverified = [&](const Json &jsEpisode, const Json &jsQualified,
                                          const std::string &strCreditReason) {
                if (jsCredit["unverified"].size() >= kAlMaxCreditEpisodes) return;
                std::string strEpisodeId = stringField(jsQualified, "episode_id");
                if (strEpisodeId.empty()) {
                    strEpisodeId = stringField(jsEpisode, "episode_id");
                }
                jsCredit["unverified"].push_back(
                    {{"episode_id", strEpisodeId},
                     {"source_group_id", stringField(jsQualified, "source_group_id")},
                     {"collection_batch_id",
                      stringField(jsQualified, "collection_batch_id")},
                      {"reason", strCreditReason}});
            };
            const Json jsEpisodes = jsRecord.value("episodes", Json::array());
            if (jsEpisodes.is_array() && jsEpisodes.size() > kAlMaxCreditEpisodes) {
                return AlOutcome::failure("invalid_evidence", "结果 episode 数超过上限");
            }
            if (jsEpisodes.is_array()) {
                for (const Json &jsEpisode : jsEpisodes) {
                    const Json jsQualified = objectField(jsEpisode, "qualified_evidence");
                    const std::string strEpisodeId =
                        stringField(jsQualified, "episode_id");
                    const std::string strSourceId =
                        stringField(jsQualified, "source_group_id");
                    const std::string strBatchId =
                        stringField(jsQualified, "collection_batch_id");
                    const std::string strTask = stringField(jsQualified, "task_id");
                    const std::string strScene = stringField(jsQualified, "scene_id");
                    const std::string strStartedAt =
                        stringField(jsQualified, "started_at");
                    if (jsQualified.empty() || strEpisodeId.empty() ||
                        strSourceId.empty() || strBatchId.empty() || strTask.empty() ||
                        strScene.empty() || strStartedAt.empty()) {
                        fnUnverified(jsEpisode, jsQualified, "qualified_evidence_missing");
                        continue;
                    }
                    if (!bResultIdentity) {
                        fnUnverified(jsEpisode, jsQualified, "result_identity_missing");
                        continue;
                    }
                    if (!isHex64(strSourceId)) {
                        fnUnverified(jsEpisode, jsQualified, "source_not_canonical_sha256");
                        continue;
                    }
                    const auto iterTarget = mapTargets.find({strTask, strScene});
                    if (iterTarget == mapTargets.end() || iterTarget->second == 0) {
                        fnUnverified(jsEpisode, jsQualified, "group_not_recollection");
                        continue;
                    }
                    if (strConfirmedAt.empty() ||
                        !timeStrictlyAfter(strStartedAt, strConfirmedAt)) {
                        fnUnverified(jsEpisode, jsQualified, "not_after_confirmation");
                        continue;
                    }
                    if (!timeStrictlyBeforeCommandSecond(strStartedAt, ctx.m_i64Now)) {
                        fnUnverified(jsEpisode, jsQualified, "started_after_command_time");
                        continue;
                    }
                    if (!bInventoryAvailable) {
                        fnUnverified(jsEpisode, jsQualified, "inventory_unavailable");
                        continue;
                    }
                    if (const auto optSplitReason = trainingSplitRejection(
                            ctx.m_meta,
                            "training/split/" + seg(ctx.m_strProject) + seg(strBatchId));
                        optSplitReason.has_value()) {
                        fnUnverified(jsEpisode, jsQualified, *optSplitReason);
                        continue;
                    }
                    if (const auto optSplitReason = trainingSplitRejection(
                            ctx.m_meta,
                            "training/source-split/" + seg(ctx.m_strProject) +
                                seg(strSourceId));
                        optSplitReason.has_value()) {
                        fnUnverified(jsEpisode, jsQualified, *optSplitReason);
                        continue;
                    }
                    if (setSeenEpisodes.contains(strEpisodeId) ||
                        setSeenSources.contains(strSourceId)) {
                        fnUnverified(jsEpisode, jsQualified, "duplicate_in_delivery");
                        continue;
                    }
                    if (readRecord(ctx.m_meta,
                                   creditEpisodeKey(ctx.m_strProject, strEpisodeId),
                                   "active learning episode credit")
                            .has_value()) {
                        fnUnverified(jsEpisode, jsQualified, "duplicate_episode");
                        continue;
                    }
                    if (readRecord(ctx.m_meta,
                                   creditSourceKey(ctx.m_strProject, strSourceId),
                                   "active learning source credit")
                            .has_value()) {
                        fnUnverified(jsEpisode, jsQualified, "duplicate_source");
                        continue;
                    }
                    if (exclusions.m_setInventoryEpisodes.contains(strEpisodeId) ||
                        exclusions.m_setInventoryBatches.contains(strBatchId) ||
                        exclusions.m_setInventorySources.contains(strSourceId)) {
                        fnUnverified(jsEpisode, jsQualified, "already_in_inventory");
                        continue;
                    }
                    if (exclusions.m_setConsumedEpisodes.contains(strEpisodeId) ||
                        exclusions.m_setConsumedSources.contains(strSourceId)) {
                        fnUnverified(jsEpisode, jsQualified, "prior_usage");
                        continue;
                    }
                    if (matchesProtectedMembership(exclusions, strEpisodeId, strBatchId,
                                                   strSourceId)) {
                        fnUnverified(jsEpisode, jsQualified, "protected_membership");
                        continue;
                    }
                    setSeenEpisodes.insert(strEpisodeId);
                    setSeenSources.insert(strSourceId);
                    const Json jsEntry = {{"episode_id", strEpisodeId},
                                          {"source_group_id", strSourceId},
                                          {"collection_batch_id", strBatchId},
                                          {"task_id", strTask},
                                          {"scene_id", strScene},
                                          {"started_at", strStartedAt},
                                          {"result_id", strResultId},
                                          {"result_revision", u64ResultRevision},
                                          {"counts_toward_target", true}};
                    jsCredit["credited"].push_back(jsEntry);
                    Json jsLedger = jsEntry;
                    jsLedger["plan_id"] = strPlanId;
                    jsLedger["plan_revision"] = u64Expected;
                    jsLedger["credited_at"] = ctx.m_strCreatedAt;
                    vWrites.push_back(MetaState::rawPut(
                        MetaState::cfMeta(),
                        creditEpisodeKey(ctx.m_strProject, strEpisodeId),
                        dumpJson(jsLedger)));
                    vWrites.push_back(MetaState::rawPut(
                        MetaState::cfMeta(),
                        creditSourceKey(ctx.m_strProject, strSourceId),
                        dumpJson(jsLedger)));
                    ++mapCounts[{strTask, strScene}];
                }
            }
            Json jsProgress = Json::array();
            for (const auto &[pairGroup, u64Target] : mapTargets) {
                const uint64_t u64Count = mapCounts[pairGroup];
                const Json jsCounter = {{"task_id", pairGroup.first},
                                        {"scene_id", pairGroup.second},
                                        {"recollection_target", u64Target},
                                        {"qualified_count", u64Count},
                                        {"remaining_target",
                                         u64Target > u64Count ? u64Target - u64Count : 0},
                                        {"updated_at", ctx.m_strCreatedAt},
                                        {"last_result_id", strResultId},
                                        {"last_result_revision", u64ResultRevision},
                                        {"last_record_seq", u64Seq}};
                vWrites.push_back(MetaState::rawPut(
                    MetaState::cfMeta(),
                    creditCounterKey(ctx.m_strProject, strPlanId, u64Expected,
                                     pairGroup.first, pairGroup.second),
                    dumpJson(jsCounter)));
                jsProgress.push_back(
                    {{"task_id", pairGroup.first},
                     {"scene_id", pairGroup.second},
                     {"recollection_target", u64Target},
                     {"qualified_count", u64Count},
                     {"remaining_target", u64Target > u64Count ? u64Target - u64Count : 0}});
            }
            jsCredit["progress"] = jsProgress;
            jsCredit["counts_toward_target"] = !jsCredit["credited"].empty();
            jsStored["credit"] = jsCredit;
            jsStored["counts_toward_target"] = jsCredit["counts_toward_target"];
        }
    }
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), planRecordKey(ctx.m_strProject, strPlanId, u64Expected, u64Seq),
        dumpJson(jsStored)));
    jsState["record_seq"] = u64Seq;
    jsState["updated_at"] = ctx.m_strCreatedAt;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), planStateKey(ctx.m_strProject, strPlanId), dumpJson(jsState)));
    Json jsResponse = {{"plan_id", strPlanId},
                       {"revision", u64Expected},
                       {"record_seq", u64Seq},
                       {"kind", strKind},
                       {"counts_toward_target",
                        jsonBoolField(jsStored, "counts_toward_target")},
                       {"declared", jsInput.value("declared", Json())},
                       {"appended_at", ctx.m_strCreatedAt}};
    Json jsAuditDetails = {{"revision", u64Expected}, {"seq", u64Seq}, {"kind", strKind}};
    if (bRecollectionRecord) {
        const Json jsCredit = jsStored.value("credit", Json::object());
        jsResponse["credit"] = jsCredit;
        if (jsCredit.contains("progress")) {
            jsResponse["recollection_progress"] = jsCredit["progress"];
        } else {
            jsResponse["recollection_progress"] = Json::array();
        }
        jsAuditDetails["credited_count"] =
            jsCredit.value("credited", Json::array()).size();
        jsAuditDetails["unverified_count"] =
            jsCredit.value("unverified", Json::array()).size();
        jsAuditDetails["counts_toward_target"] =
            jsCredit.value("counts_toward_target", false);
    }
    if (bTypedRecord) {
        jsResponse["result_type"] = strKind;
        jsResponse["result_id"] = strTypedResultId;
        jsResponse["result_revision"] = u64TypedResultRevision;
        jsResponse["evidence_state"] = strTypedEvidenceState;
    }
    appendAudit(vWrites, ctx, "plan-record", strPlanId, jsAuditDetails);
    if (!strResultKey.empty() && bRecollectionRecord) {
        Json jsResultMeta = {{"evidence_digest", stringField(jsStored, "evidence_digest")},
                             {"record_seq", u64Seq},
                             {"record", jsStored.value("record", Json::object())},
                             {"credit", jsStored.value("credit", Json::object())},
                             {"response", jsResponse}};
        if (!jsCollectionOrigin.empty()) {
            jsResultMeta[kAlCollectionFeedbackOriginField] = jsCollectionOrigin;
            jsResultMeta["origin_fingerprint"] =
                collectionFeedbackOriginFingerprint(jsCollectionOrigin);
        }
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(), strResultKey, dumpJson(jsResultMeta)));
    }
    if (!strTypedResultKey.empty()) {
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(), strTypedResultKey,
            dumpJson({{"evidence_digest", stringField(jsStored, "evidence_digest")},
                      {"record_seq", u64Seq},
                      {"result_type", strKind},
                      {"result_id", strTypedResultId},
                      {"result_revision", u64TypedResultRevision},
                      {"evidence_state", strTypedEvidenceState},
                      {"response", jsResponse}})));
    }
    if (!jsHandoverResponse.is_null()) jsResponse["handover"] = jsHandoverResponse;
    return AlOutcome::success(jsResponse);
}

// ---- 复采当前有效性复核（cv=16） ----

// 复采复核只追加一条独立记录：原交付、冻结计划正文、历史计数/占用都不改写。逐集判定
// 使用 Leader 从原交付固定 artifact 重新归一化出的 `qualified_evidence`，apply 再对
// 原记录与随命令提交的同一份归一化证据做交叉核对，并在当前训练 split 上重新裁决。
AlOutcome handleRecollectionRecheck(AlContext &ctx, const Json &jsInput,
                                    std::vector<MetaState::RawWrite> &vWrites) {
    const std::string strPlanId = stringField(jsInput, "plan_id");
    const auto optState = readPlanState(ctx.m_meta, ctx.m_strProject, strPlanId);
    if (!optState.has_value()) {
        return AlOutcome::failure("not_found", "计划不存在", {{"plan_id", strPlanId}});
    }
    Json jsState = *optState;
    uint64_t u64Expected = 0;
    uint64_t u64RecordSeq = 0;
    if (!jsonUnsigned(jsInput.value("expected_revision", Json()), u64Expected) ||
        u64Expected == 0 ||
        !jsonUnsigned(jsInput.value("record_seq", Json()), u64RecordSeq) ||
        u64RecordSeq == 0) {
        return AlOutcome::failure("invalid_request",
                                  "expected_revision/record_seq 必须是正整数");
    }
    const uint64_t u64Confirmed = jsonUnsignedField(jsState, "confirmed_revision");
    const bool bRevisionConfirmed =
        u64Expected == u64Confirmed ||
        planRevisionConfirmed(ctx.m_meta, ctx.m_strProject, strPlanId, u64Expected);
    const auto optPlan =
        readPlanRevision(ctx.m_meta, ctx.m_strProject, strPlanId, u64Expected);
    if (!bRevisionConfirmed || !optPlan.has_value()) {
        return AlOutcome::failure("invalid_state", "复核只能绑定精确的已确认版本",
                                  {{"confirmed_revision", u64Confirmed},
                                   {"requested_revision", u64Expected}});
    }
    const std::string strInputKind = stringField(jsInput, "kind");
    if (!strInputKind.empty() && strInputKind != kAlRecollectionRecheckKind) {
        return AlOutcome::failure("invalid_request", "kind 必须是 recollection_recheck",
                                  {{"kind", strInputKind}});
    }
    const std::string strReason = stringField(jsInput, "reason");
    if (strReason.empty() || strReason.size() > kAlMaxReasonBytes) {
        return AlOutcome::failure("invalid_request", "reason 必填");
    }
    // 目标必须是同一项目/计划/版本下的一条已入账复采交付记录。
    const auto optOriginal = readRecord(
        ctx.m_meta,
        planRecordKey(ctx.m_strProject, strPlanId, u64Expected, u64RecordSeq),
        "active learning plan record");
    if (!optOriginal.has_value()) {
        return AlOutcome::failure("invalid_state", "目标结果记录不存在",
                                  {{"plan_id", strPlanId},
                                   {"revision", u64Expected},
                                   {"record_seq", u64RecordSeq}});
    }
    const Json jsOriginal = *optOriginal;
    if (stringField(jsOriginal, "kind") != "recollection" ||
        stringField(jsOriginal, "plan_id") != strPlanId ||
        stringField(jsOriginal, "project_id") != ctx.m_strProject ||
        jsonUnsignedField(jsOriginal, "revision") != u64Expected) {
        return AlOutcome::failure(
            "invalid_state", "目标记录不是同一计划版本的复采交付",
            {{"plan_id", strPlanId},
             {"revision", u64Expected},
             {"record_seq", u64RecordSeq},
             {"kind", stringField(jsOriginal, "kind")}});
    }
    const Json jsOriginalRecord = objectField(jsOriginal, "record");
    if (jsOriginalRecord.empty()) {
        return AlOutcome::failure("invalid_evidence", "缺少原复采归一化证据");
    }
    const std::string strOriginalDigest = stringField(jsInput, "original_record_digest");
    if (strOriginalDigest.empty() ||
        evidenceDigest(jsOriginalRecord) != strOriginalDigest) {
        return AlOutcome::failure("evidence_changed", "原复采证据与 Leader 预检不一致");
    }
    // Leader 已从原交付的固定 artifact 重新准备同一份归一化证据；apply 只做确定性复核，
    // 不读 Blob、不重新解析外部文件。
    const Json jsPrepared = jsInput.value("prepared", Json::object());
    if (!jsPrepared.is_object()) {
        return AlOutcome::failure("invalid_evidence", "缺少已准备的复核证据");
    }
    const Json jsNewRecord = objectField(jsPrepared, "record");
    if (jsNewRecord.empty()) {
        return AlOutcome::failure("invalid_evidence", "缺少已准备的结果证据");
    }
    const Json jsGuards = objectField(jsPrepared, "guards");
    if (!jsonBoolField(jsGuards, "complete")) {
        return AlOutcome::failure("invalid_evidence", "复核证据守卫不完整");
    }
    // 复核只接受严格固定 pin 的完整守卫；缺失说明 evidence lane 没有按复核通道
    // 核验固定包/对象/流转，不能把“未核验”当成“无效”落盘。
    if (!jsonBoolField(jsGuards, "strict_fixed_pins")) {
        return AlOutcome::failure("invalid_evidence", "复核证据缺少严格固定 pin 标记");
    }
    if (stringField(jsNewRecord, "plan_id") != strPlanId ||
        jsonUnsignedField(jsNewRecord, "plan_revision") != u64Expected) {
        return AlOutcome::failure(
            "invalid_evidence", "复核证据的 plan_id/plan_revision 与目标不一致",
            {{"plan_id", strPlanId}, {"revision", u64Expected}});
    }
    // 归一化证据必须仍钉住原交付保存的同一固定 artifact，不能由正文另指一套文件。
    if (!sameFixedPin(objectField(jsNewRecord, "artifact"),
                      objectField(jsOriginal, "artifact"))) {
        return AlOutcome::failure(
            "invalid_evidence", "复核证据 artifact 与原交付固定引用不一致",
            {{"plan_id", strPlanId}, {"revision", u64Expected}});
    }
    if (stringField(jsInput, "prepared_digest") != evidenceDigest(jsNewRecord)) {
        return AlOutcome::failure("invalid_evidence", "复核证据摘要不一致");
    }
    // 守卫必须是现有证据实现单元产出的完整快照，并且提交时仍与当前元数据一致；否则
    // 明确失败，不把过期快照当成“仍有效”。
    if (!ctx.m_fnGuard || !ctx.m_fnGuard(ctx.m_strProject, jsGuards)) {
        return AlOutcome::failure("evidence_changed", "复核证据引用已不可用");
    }

    std::map<std::string, Json> mapOriginalQualified;
    std::set<std::string> setOriginalDuplicates;
    indexQualifiedEvidence(jsOriginalRecord, mapOriginalQualified, setOriginalDuplicates);
    std::map<std::string, Json> mapNewQualified;
    std::set<std::string> setNewDuplicates;
    indexQualifiedEvidence(jsNewRecord, mapNewQualified, setNewDuplicates);
    std::map<std::string, Json> mapNewEpisodes;
    std::set<std::string> setNewEpisodeDuplicates;
    indexEpisodeObjects(jsNewRecord, mapNewEpisodes, setNewEpisodeDuplicates);

    const Json jsCredit = objectField(jsOriginal, "credit");
    const Json jsCredited = jsCredit.value("credited", Json::array());
    if (!jsCredited.is_array() || jsCredited.empty()) {
        return AlOutcome::failure("invalid_state", "目标记录没有已入账复采",
                                  {{"record_seq", u64RecordSeq}});
    }
    if (jsCredited.size() > kAlMaxCreditEpisodes) {
        return AlOutcome::failure("invalid_evidence", "原复采入账 episode 数超过上限");
    }
    Json jsChecks = Json::array();
    uint64_t u64Valid = 0;
    uint64_t u64Invalid = 0;
    uint64_t u64Unknown = 0;
    for (const Json &jsCreditEntry : jsCredited) {
        const std::string strEpisodeId = stringField(jsCreditEntry, "episode_id");
        const std::string strSourceId = stringField(jsCreditEntry, "source_group_id");
        const std::string strBatchId = stringField(jsCreditEntry, "collection_batch_id");
        if (strEpisodeId.empty() || strSourceId.empty() || strBatchId.empty()) {
            return AlOutcome::failure(
                "invalid_evidence", "原复采入账缺少稳定 episode/同源/批次身份",
                {{"record_seq", u64RecordSeq}});
        }
        const auto iterOriginalQualified = mapOriginalQualified.find(strEpisodeId);
        if (iterOriginalQualified == mapOriginalQualified.end() ||
            setOriginalDuplicates.contains(strEpisodeId) ||
            !sameQualifiedEvidenceIdentity(iterOriginalQualified->second, jsCreditEntry)) {
            return AlOutcome::failure(
                "invalid_evidence", "缺少可核对的原复采合格证据",
                {{"record_seq", u64RecordSeq}, {"episode_id", strEpisodeId}});
        }
        const auto iterNewQualified = mapNewQualified.find(strEpisodeId);
        const auto iterNewEpisode = mapNewEpisodes.find(strEpisodeId);
        const bool bDuplicateNewEpisode =
            setNewEpisodeDuplicates.contains(strEpisodeId);
        std::string strRevocationReason;
        const bool bVerifiedRevocation =
            !bDuplicateNewEpisode && iterNewEpisode != mapNewEpisodes.end() &&
            verifiedRevocationReason(iterNewEpisode->second, jsCreditEntry,
                                     strRevocationReason);
        const bool bQualifiedStable =
            !bDuplicateNewEpisode && iterNewQualified != mapNewQualified.end() &&
            sameQualifiedEvidenceIdentity(iterOriginalQualified->second,
                                          iterNewQualified->second);
        std::string strCheckStatus = "unknown";
        std::string strCheckReason;
        if (bVerifiedRevocation) {
            if (bQualifiedStable) {
                // 同一集既给出当前合格证据又声明已核验撤销：互相矛盾，不能任选其一。
                strCheckReason = "revocation_conflicts_with_qualified_evidence";
            } else {
                strCheckStatus = "invalid";
                strCheckReason = strRevocationReason;
            }
        } else if (bDuplicateNewEpisode) {
            strCheckReason = "duplicate_episode_in_recheck";
        } else if (iterNewEpisode == mapNewEpisodes.end()) {
            strCheckReason = "episode_evidence_missing";
        } else if (iterNewQualified == mapNewQualified.end()) {
            strCheckReason = "qualified_evidence_missing";
        } else if (!bQualifiedStable) {
            strCheckReason = "stable_evidence_mismatch";
        } else if (const auto optBatchSplitReason = trainingSplitRejection(
                       ctx.m_meta,
                       "training/split/" + seg(ctx.m_strProject) + seg(strBatchId));
                   optBatchSplitReason.has_value()) {
            if (splitReadIsUnknown(*optBatchSplitReason)) {
                strCheckReason = *optBatchSplitReason;
            } else {
                strCheckStatus = "invalid";
                strCheckReason = *optBatchSplitReason;
            }
        } else if (const auto optSourceSplitReason = trainingSplitRejection(
                       ctx.m_meta,
                       "training/source-split/" + seg(ctx.m_strProject) + seg(strSourceId));
                   optSourceSplitReason.has_value()) {
            if (splitReadIsUnknown(*optSourceSplitReason)) {
                strCheckReason = *optSourceSplitReason;
            } else {
                strCheckStatus = "invalid";
                strCheckReason = *optSourceSplitReason;
            }
        } else {
            strCheckStatus = "valid";
            strCheckReason = "stable_evidence_matches";
        }
        if (strCheckStatus == "valid") {
            ++u64Valid;
        } else if (strCheckStatus == "invalid") {
            ++u64Invalid;
        } else {
            ++u64Unknown;
        }
        jsChecks.push_back({{"episode_id", strEpisodeId},
                            {"source_group_id", strSourceId},
                            {"status", strCheckStatus},
                            {"reason", strCheckReason}});
    }
    const uint64_t u64Seq = jsonUnsignedField(jsState, "record_seq") + 1;
    Json jsStored = {{"schema_version", 1},
                     {"plan_id", strPlanId},
                     {"revision", u64Expected},
                     {"seq", u64Seq},
                     {"record_seq", u64Seq},
                     {"kind", kAlRecollectionRecheckKind},
                     {"target_record_seq", u64RecordSeq},
                     {"reason", strReason},
                     {"project_id", ctx.m_strProject},
                     {"checked_by", ctx.m_strActor},
                     {"checked_at", ctx.m_strCreatedAt},
                     {"checks", jsChecks},
                     {"guards", jsGuards},
                     {"prepared_digest", stringField(jsInput, "prepared_digest")},
                     {"original_record_digest", strOriginalDigest},
                     {"counts_toward_target", false}};
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(),
        planRecordKey(ctx.m_strProject, strPlanId, u64Expected, u64Seq),
        dumpJson(jsStored)));
    jsState["record_seq"] = u64Seq;
    jsState["updated_at"] = ctx.m_strCreatedAt;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), planStateKey(ctx.m_strProject, strPlanId), dumpJson(jsState)));
    appendAudit(vWrites, ctx, "recollection-recheck", strPlanId,
                {{"revision", u64Expected},
                 {"seq", u64Seq},
                 {"target_record_seq", u64RecordSeq},
                 {"valid_count", u64Valid},
                 {"invalid_count", u64Invalid},
                 {"unknown_count", u64Unknown}});
    Json jsResponse = {{"plan_id", strPlanId},
                       {"revision", u64Expected},
                       {"record_seq", u64Seq},
                       {"kind", kAlRecollectionRecheckKind},
                       {"target_record_seq", u64RecordSeq},
                       {"reason", strReason},
                       {"checked_by", ctx.m_strActor},
                       {"checked_at", ctx.m_strCreatedAt},
                       {"checks", jsChecks},
                       {"guards", jsGuards},
                       {"counts_toward_target", false}};
    return AlOutcome::success(std::move(jsResponse));
}

// ---- 读接口辅助 ----

std::optional<int> listLimit(const Json &jsInput, int &nLimit) {
    if (!jsInput.contains("limit")) {
        nLimit = kAlDefaultListLimit;
        return std::nullopt;
    }
    uint64_t u64Limit = 0;
    if (!jsonUnsigned(jsInput["limit"], u64Limit) || u64Limit < 1 ||
        u64Limit > kAlMaxListLimit) {
        return 400;
    }
    nLimit = static_cast<int>(u64Limit);
    return std::nullopt;
}

}  // namespace
}  // namespace sp::engine

namespace sp::engine {
namespace {

// ---- 列表/详情/导出（只读，不提交命令） ----

AlOutcome readFeedbackList(MetaState &meta, const std::string &strProject,
                           const Json &jsInput) {
    int nLimit = kAlDefaultListLimit;
    if (const auto optStatus = listLimit(jsInput, nLimit); optStatus.has_value()) {
        return AlOutcome::failure("invalid_request", "limit 应为 1 到 200",
                                  {{"max_limit", kAlMaxListLimit}});
    }
    const std::vector<JsonRecord> vRecords =
        scanRecords(meta, feedbackPrefix(strProject), "active learning feedback");
    Json jsItems = Json::array();
    Json jsNext = nullptr;
    bool bMore = false;
    const std::string strCursor = stringField(jsInput, "cursor");
    for (const JsonRecord &record : vRecords) {
        if (!strCursor.empty() && record.m_strKey <= strCursor) continue;
        if (jsItems.size() >= static_cast<std::size_t>(nLimit)) {
            bMore = true;
            break;
        }
        const Json &jsStored = record.m_jsRecord;
        const Json jsFeedback = objectField(jsStored, "feedback");
        Json jsItem = {{"feedback_id", stringField(jsStored, "feedback_id")},
                       {"revision", jsonUnsignedField(jsStored, "revision")},
                       {"source_kind", stringField(jsFeedback, "source_kind")},
                       {"dataset_role", stringField(jsFeedback, "dataset_role")},
                       {"model_ref", jsFeedback.value("model_ref", Json())},
                       {"plannable", jsonBoolField(jsStored, "plannable")},
                       {"context_mapping_ref",
                        jsStored.value("context_mapping_ref", Json())},
                       {"group_count",
                        jsStored.value("groups", Json::array()).size()},
                       {"gap_count", jsStored.value("gaps", Json::array()).size()},
                       {"evidence_digest", stringField(jsStored, "evidence_digest")},
                       {"review", jsStored.value("review", Json::object())},
                       {"registered_at", stringField(jsStored, "registered_at")}};
        bool bGroupsTruncated = false;
        jsItem["groups"] = feedbackGroupSummary(jsStored.value("groups", Json::array()),
                                                bGroupsTruncated);
        jsItem["groups_truncated"] = bGroupsTruncated;
        bool bGapsTruncated = false;
        jsItem["gaps"] = boundedArray(jsStored.value("gaps", Json::array()), 32,
                                      bGapsTruncated);
        jsItem["gaps_truncated"] = bGapsTruncated;
        jsItems.push_back(std::move(jsItem));
        jsNext = record.m_strKey;
    }
    if (!bMore) jsNext = nullptr;
    return AlOutcome::success({{"items", jsItems}, {"next_cursor", jsNext}});
}

AlOutcome readInventoryList(MetaState &meta, const std::string &strProject,
                            const Json &jsInput) {
    int nLimit = kAlDefaultListLimit;
    if (const auto optStatus = listLimit(jsInput, nLimit); optStatus.has_value()) {
        return AlOutcome::failure("invalid_request", "limit 应为 1 到 200",
                                  {{"max_limit", kAlMaxListLimit}});
    }
    const std::vector<JsonRecord> vRecords =
        scanRecords(meta, inventoryPrefix(strProject), "active learning inventory");
    Json jsItems = Json::array();
    Json jsNext = nullptr;
    bool bMore = false;
    const std::string strCursor = stringField(jsInput, "cursor");
    for (const JsonRecord &record : vRecords) {
        if (!strCursor.empty() && record.m_strKey <= strCursor) continue;
        if (jsItems.size() >= static_cast<std::size_t>(nLimit)) {
            bMore = true;
            break;
        }
        const Json &jsStored = record.m_jsRecord;
        Json jsItem = {{"inventory_id", stringField(jsStored, "inventory_id")},
                       {"reference_model_ref",
                        jsStored.value("reference_model_ref", Json())},
                       {"context_mapping_ref",
                        jsStored.value("context_mapping_ref", Json())},
                       {"scope", jsStored.value("scope", Json::object())},
                       {"watermark", jsStored.value("watermark", Json())},
                       {"observed_at", stringField(jsStored, "observed_at")},
                       {"evidence_digest", stringField(jsStored, "evidence_digest")},
                       {"review", jsStored.value("review", Json::object())},
                       {"registered_at", stringField(jsStored, "registered_at")},
                       {"artifact", jsStored.value("artifact", Json())}};
        const Json jsRecord = objectField(jsStored, "record");
        const Json jsSelection = objectField(jsRecord, "selection_input");
        const Json jsEpisodes = jsSelection.value("episodes", Json::array());
        jsItem["plannable"] = jsonBoolField(jsStored, "plannable",
                                            jsonBoolField(jsRecord, "plannable"));
        jsItem["plannable_reasons"] =
            jsRecord.value("plannable_reasons", Json::array());
        jsItem["episode_count"] =
            jsEpisodes.is_array() ? static_cast<uint64_t>(jsEpisodes.size()) : uint64_t{0};
        bool bInvGapsTruncated = false;
        jsItem["gaps"] = boundedArray(jsRecord.value("gaps", Json::array()), 32,
                                      bInvGapsTruncated);
        jsItem["gaps_truncated"] = bInvGapsTruncated;
        jsItems.push_back(std::move(jsItem));
        jsNext = record.m_strKey;
    }
    if (!bMore) jsNext = nullptr;
    return AlOutcome::success({{"items", jsItems}, {"next_cursor", jsNext}});
}

AlOutcome readPlanList(MetaState &meta, const std::string &strProject, const Json &jsInput,
                       bool bCanManage) {
    int nLimit = kAlDefaultListLimit;
    if (const auto optStatus = listLimit(jsInput, nLimit); optStatus.has_value()) {
        return AlOutcome::failure("invalid_request", "limit 应为 1 到 200",
                                  {{"max_limit", kAlMaxListLimit}});
    }
    const std::string strStatusFilter = stringField(jsInput, "status");
    const std::vector<JsonRecord> vRecords =
        scanRecords(meta, planStatePrefix(strProject), "active learning plan state");
    Json jsItems = Json::array();
    Json jsNext = nullptr;
    bool bMore = false;
    const std::string strCursor = stringField(jsInput, "cursor");
    for (const JsonRecord &record : vRecords) {
        if (!strCursor.empty() && record.m_strKey <= strCursor) continue;
        const Json &jsState = record.m_jsRecord;
        const std::string strPlanId = stringField(jsState, "plan_id");
        const uint64_t u64Current = jsonUnsignedField(jsState, "current_revision");
        const uint64_t u64ConfirmedRevision =
            jsonUnsignedField(jsState, "confirmed_revision");
        const uint64_t u64LatestConfirmed =
            latestConfirmedRevision(meta, strProject, strPlanId, jsState);
        // 非管理读只看到最新的已确认版本，不泄漏任何草稿版本号/元数据。
        uint64_t u64Revision = 0;
        if (bCanManage) {
            u64Revision = u64Current;
        } else {
            if (u64LatestConfirmed == 0) continue;
            u64Revision = u64LatestConfirmed;
        }
        const bool bConfirmed = u64Revision == u64ConfirmedRevision ||
            planRevisionConfirmed(meta, strProject, strPlanId, u64Revision);
        const std::string strStatus =
            (bCanManage && stringField(jsState, "status") == "draft" &&
             u64Revision == u64Current)
                ? std::string("draft")
                : planRevisionStatus(jsState, u64Revision, bConfirmed, u64LatestConfirmed);
        if (!strStatusFilter.empty() && strStatus != strStatusFilter) continue;
        if (jsItems.size() >= static_cast<std::size_t>(nLimit)) {
            bMore = true;
            break;
        }
        const auto optPlan = readPlanRevision(meta, strProject, strPlanId, u64Revision);
        Json jsItem = {{"plan_id", strPlanId},
                       {"revision", u64Revision},
                       {"status", strStatus},
                       {"revision_confirmed", bConfirmed},
                       {"confirmed_revision", u64LatestConfirmed},
                       {"created_at", stringField(jsState, "created_at")},
                       {"updated_at", stringField(jsState, "updated_at")}};
        if (optPlan.has_value()) {
            jsItem["inventory_id"] = stringField(*optPlan, "inventory_id");
            jsItem["selection_digest"] = stringField(*optPlan, "selection_digest");
            jsItem["context_mapping_ref"] = optPlan->value("context_mapping_ref", Json());
        }
        jsItems.push_back(std::move(jsItem));
        jsNext = record.m_strKey;
    }
    if (!bMore) jsNext = nullptr;
    return AlOutcome::success({{"items", jsItems}, {"next_cursor", jsNext}});
}

Json readPlanEvents(MetaState &meta, const std::string &strProject,
                    const std::string &strPlanId, bool bCanManage) {
    Json jsEvents = Json::array();
    for (const JsonRecord &record :
         scanRecords(meta, planEventPrefix(strProject, strPlanId),
                     "active learning plan event")) {
        const Json jsEvent = record.m_jsRecord.value("event", Json::object());
        if (!jsEvent.is_object() || jsEvent.empty()) continue;
        // 非管理读只暴露确认/取消这类已公开事件，不泄漏内部草稿事件。
        if (!bCanManage) {
            const std::string strType = stringField(jsEvent, "type");
            if (strType != "confirmed" && strType != "cancelled") continue;
        }
        jsEvents.push_back(jsEvent);
    }
    return jsEvents;
}

Json readPlanRecords(MetaState &meta, const std::string &strProject,
                     const std::string &strPlanId, uint64_t u64Revision) {
    Json jsRecords = Json::array();
    for (const JsonRecord &record :
         scanRecords(meta, planRecordPrefix(strProject, strPlanId, u64Revision),
                     "active learning plan record")) {
        jsRecords.push_back(record.m_jsRecord);
    }
    return jsRecords;
}

// 读侧当前有效性评估只读已提交状态：不追加复核记录、不启动新复核、不改历史计数。
// 每条原交付先用自身 guard 快照；存在复核记录时改用最新一条复核的 guard 快照。任一
// 快照已陈旧、缺失或复核未覆盖该集，都归入 unknown，绝不把历史入账直接当成当前有效。
// 同一响应只消费一次 records 数组与一次计数扫描，按分组汇总。
Json readRecollectionProgress(MetaState &meta, const std::string &strProject,
                              const std::string &strPlanId, uint64_t u64Revision,
                              const Json &jsPlan, const Json &jsRecords,
                              const AlGuardFn &fnGuard) {
    struct CounterView {
        bool m_bPresent = false;
        bool m_bHasRemaining = false;
        uint64_t m_u64Qualified = 0;
        uint64_t m_u64Remaining = 0;
    };
    struct CreditedDelivery {
        std::string m_strEpisodeId;
        std::string m_strSourceGroupId;
        std::string m_strTaskId;
        std::string m_strSceneId;
        uint64_t m_u64RecordSeq = 0;
        bool m_bHasHistoricalEvidence = false;
        bool m_bHasGuards = false;
        Json m_jsGuards = Json::object();
    };
    struct RecheckView {
        uint64_t m_u64RecordSeq = 0;
        bool m_bHasGuards = false;
        Json m_jsGuards = Json::object();
        std::map<std::string, std::pair<std::string, std::string>> m_mapChecks;
    };
    std::map<std::pair<std::string, std::string>, CounterView> mapCounters;
    for (const JsonRecord &counter :
         scanRecords(meta, creditCounterPrefix(strProject, strPlanId, u64Revision),
                     "active learning credit counter")) {
        const std::string strTask = stringField(counter.m_jsRecord, "task_id");
        const std::string strScene = stringField(counter.m_jsRecord, "scene_id");
        if (strTask.empty() || strScene.empty()) continue;
        CounterView view;
        view.m_bPresent = true;
        view.m_u64Qualified =
            jsonUnsignedField(counter.m_jsRecord, "qualified_count");
        view.m_bHasRemaining = counter.m_jsRecord.contains("remaining_target");
        if (view.m_bHasRemaining) {
            view.m_u64Remaining =
                jsonUnsignedField(counter.m_jsRecord, "remaining_target");
        }
        mapCounters[{strTask, strScene}] = view;
    }

    std::vector<CreditedDelivery> vDeliveries;
    std::map<uint64_t, RecheckView> mapRechecks;
    const Json jsRecordList = jsRecords.is_array() ? jsRecords : Json::array();
    for (const Json &jsRecord : jsRecordList) {
        if (!jsRecord.is_object()) continue;
        const std::string strKind = stringField(jsRecord, "kind");
        const uint64_t u64Seq = jsonUnsignedField(jsRecord, "seq");
        if (strKind == "recollection") {
            std::map<std::string, Json> mapOriginalQualified;
            std::set<std::string> setOriginalDuplicates;
            indexQualifiedEvidence(objectField(jsRecord, "record"),
                                   mapOriginalQualified, setOriginalDuplicates);
            const Json jsGuards = objectField(jsRecord, "guards");
            const bool bHasGuards = !jsGuards.empty() && jsonBoolField(jsGuards, "complete");
            const Json jsCredit = objectField(jsRecord, "credit");
            const Json jsCredited = jsCredit.value("credited", Json::array());
            if (!jsCredited.is_array()) continue;
            for (const Json &jsCreditEntry : jsCredited) {
                CreditedDelivery delivery;
                delivery.m_strEpisodeId = stringField(jsCreditEntry, "episode_id");
                delivery.m_strSourceGroupId =
                    stringField(jsCreditEntry, "source_group_id");
                delivery.m_strTaskId = stringField(jsCreditEntry, "task_id");
                delivery.m_strSceneId = stringField(jsCreditEntry, "scene_id");
                delivery.m_u64RecordSeq = u64Seq;
                delivery.m_bHasGuards = bHasGuards;
                delivery.m_jsGuards = jsGuards;
                const auto iterOriginal =
                    mapOriginalQualified.find(delivery.m_strEpisodeId);
                delivery.m_bHasHistoricalEvidence =
                    !delivery.m_strEpisodeId.empty() &&
                    iterOriginal != mapOriginalQualified.end() &&
                    !setOriginalDuplicates.contains(delivery.m_strEpisodeId) &&
                    sameQualifiedEvidenceIdentity(iterOriginal->second, jsCreditEntry);
                vDeliveries.push_back(std::move(delivery));
            }
            continue;
        }
        if (strKind != kAlRecollectionRecheckKind || u64Seq == 0) continue;
        const uint64_t u64TargetSeq = jsonUnsignedField(jsRecord, "target_record_seq");
        if (u64TargetSeq == 0) continue;
        const auto iterExisting = mapRechecks.find(u64TargetSeq);
        if (iterExisting != mapRechecks.end() &&
            iterExisting->second.m_u64RecordSeq > u64Seq) {
            continue;
        }
        RecheckView view;
        view.m_u64RecordSeq = u64Seq;
        const Json jsGuards = objectField(jsRecord, "guards");
        view.m_bHasGuards = !jsGuards.empty() && jsonBoolField(jsGuards, "complete");
        view.m_jsGuards = jsGuards;
        const Json jsChecks = jsRecord.value("checks", Json::array());
        if (jsChecks.is_array()) {
            for (const Json &jsCheck : jsChecks) {
                const std::string strEpisodeId = stringField(jsCheck, "episode_id");
                const std::string strSourceId = stringField(jsCheck, "source_group_id");
                if (strEpisodeId.empty()) continue;
                std::string strStatus = stringField(jsCheck, "status");
                if (strStatus != "valid" && strStatus != "invalid") strStatus = "unknown";
                const auto iterCheck = view.m_mapChecks.find(strEpisodeId);
                if (iterCheck != view.m_mapChecks.end()) {
                    // 同一集的冲突检查不任选其一：缺少唯一结论时按 unknown 处理。
                    iterCheck->second.second = "unknown";
                } else {
                    view.m_mapChecks[strEpisodeId] = {strSourceId, strStatus};
                }
            }
        }
        mapRechecks[u64TargetSeq] = std::move(view);
    }

    std::map<std::pair<std::string, std::string>, std::array<uint64_t, 3>> mapCounts;
    std::map<uint64_t, bool> mapDeliveryGuardCurrent;
    std::map<uint64_t, bool> mapRecheckGuardCurrent;
    const auto fnGuardsCurrent = [&](const Json &jsGuards) {
        if (!fnGuard || jsGuards.empty()) return false;
        try {
            return fnGuard(strProject, jsGuards);
        } catch (const std::exception &) {
            return false;
        } catch (...) {
            return false;
        }
    };
    for (const CreditedDelivery &delivery : vDeliveries) {
        const std::pair<std::string, std::string> pairGroup{delivery.m_strTaskId,
                                                            delivery.m_strSceneId};
        std::array<uint64_t, 3> &counts = mapCounts[pairGroup];  // valid/invalid/unknown
        if (!delivery.m_bHasHistoricalEvidence || !delivery.m_bHasGuards) {
            ++counts[2];
            continue;
        }
        const auto iterRecheck = mapRechecks.find(delivery.m_u64RecordSeq);
        if (iterRecheck == mapRechecks.end()) {
            auto iterGuard = mapDeliveryGuardCurrent.find(delivery.m_u64RecordSeq);
            if (iterGuard == mapDeliveryGuardCurrent.end()) {
                const bool bCurrent = fnGuardsCurrent(delivery.m_jsGuards);
                iterGuard =
                    mapDeliveryGuardCurrent.emplace(delivery.m_u64RecordSeq, bCurrent).first;
            }
            if (!iterGuard->second) {
                ++counts[2];
            } else {
                ++counts[0];
            }
            continue;
        }
        const RecheckView &view = iterRecheck->second;
        if (!view.m_bHasGuards) {
            ++counts[2];
            continue;
        }
        auto iterGuard = mapRecheckGuardCurrent.find(delivery.m_u64RecordSeq);
        if (iterGuard == mapRecheckGuardCurrent.end()) {
            const bool bCurrent = fnGuardsCurrent(view.m_jsGuards);
            iterGuard =
                mapRecheckGuardCurrent.emplace(delivery.m_u64RecordSeq, bCurrent).first;
        }
        if (!iterGuard->second) {
            ++counts[2];
            continue;
        }
        const auto iterCheck = view.m_mapChecks.find(delivery.m_strEpisodeId);
        if (iterCheck == view.m_mapChecks.end() ||
            iterCheck->second.first != delivery.m_strSourceGroupId) {
            ++counts[2];
        } else if (iterCheck->second.second == "valid") {
            ++counts[0];
        } else if (iterCheck->second.second == "invalid") {
            ++counts[1];
        } else {
            ++counts[2];
        }
    }

    Json jsProgress = Json::array();
    const Json jsGroups = jsPlan.value("groups", Json::array());
    if (!jsGroups.is_array()) return jsProgress;
    for (const Json &jsGroup : jsGroups) {
        const std::string strTask = stringField(jsGroup, "task_id");
        const std::string strScene = stringField(jsGroup, "scene_id");
        const uint64_t u64Target = jsonUnsignedField(jsGroup, "recollection_target");
        const auto iterCounter = mapCounters.find({strTask, strScene});
        const bool bHasCounter = iterCounter != mapCounters.end() &&
                                 iterCounter->second.m_bPresent;
        const uint64_t u64HistoricalQualified =
            bHasCounter ? iterCounter->second.m_u64Qualified : 0;
        uint64_t u64HistoricalRemaining = u64Target;
        if (bHasCounter) {
            if (iterCounter->second.m_bHasRemaining) {
                u64HistoricalRemaining = iterCounter->second.m_u64Remaining;
            } else {
                u64HistoricalRemaining = u64Target > u64HistoricalQualified
                                             ? u64Target - u64HistoricalQualified
                                             : 0;
            }
        }
        std::array<uint64_t, 3> counts{};
        if (const auto iterCounts = mapCounts.find({strTask, strScene});
            iterCounts != mapCounts.end()) {
            counts = iterCounts->second;
        }
        // 计数器声称的历史入账若缺少对应原交付记录或原合格证据，缺口一律计入 unknown；
        // 读接口不补写、不推断有效。
        const uint64_t u64Observed = counts[0] + counts[1] + counts[2];
        if (u64HistoricalQualified > u64Observed) {
            counts[2] += u64HistoricalQualified - u64Observed;
        }
        const uint64_t u64CurrentRemaining =
            u64Target > counts[0] ? u64Target - counts[0] : 0;
        // 文档约定：只要有未知，当前剩余目标不给出数字；历史差额另见
        // historical_remaining_target。两个当前字段同口径，避免一个数字一个 null。
        Json jsCurrentRemainingTarget =
            counts[2] == 0 ? Json(u64CurrentRemaining) : Json(nullptr);
        Json jsEffectiveRemaining = jsCurrentRemainingTarget;
        jsProgress.push_back(
            {{"task_id", strTask},
             {"scene_id", strScene},
             {"recollection_target", u64Target},
             // 旧字段保持历史入账含义，作为 historical_qualified_count 的别名。
             {"qualified_count", u64HistoricalQualified},
             {"historical_qualified_count", u64HistoricalQualified},
             {"current_valid_count", counts[0]},
             {"current_invalid_count", counts[1]},
             {"current_unknown_count", counts[2]},
             {"current_remaining_target", std::move(jsCurrentRemainingTarget)},
             {"remaining_target", std::move(jsEffectiveRemaining)},
             {"historical_remaining_target", u64HistoricalRemaining}});
    }
    return jsProgress;
}

bool readExistingRecollectionScopes(
    MetaState &meta, const std::string &strProject, const AlGuardFn &fnGuard,
    std::set<std::pair<std::string, std::string>> &setScopes) {
    constexpr std::size_t kPlanScanPageSize = 128;
    const std::string strPrefix = planStatePrefix(strProject);
    std::string strCursor;
    while (true) {
        const MetaState::ScanPage page = meta.scanGenericWithKeysFrom(
            MetaState::cfMeta(), strPrefix, strCursor, kPlanScanPageSize);
        if (page.m_bError) return false;
        for (const MetaState::RawEntry &entry : page.m_vEntries) {
            Json jsState;
            try {
                jsState = parseJsonStrict(entry.m_strValue, "主动学习计划状态");
            } catch (const std::exception &) {
                return false;
            }
            if (!jsState.is_object() || stringField(jsState, "project_id") != strProject) {
                return false;
            }
            const std::string strPlanId = stringField(jsState, "plan_id");
            if (!validOpaqueId(strPlanId)) return false;
            std::set<uint64_t> setConfirmedRevisions;
            const uint64_t u64Confirmed = jsonUnsignedField(jsState, "confirmed_revision");
            if (u64Confirmed > 0) setConfirmedRevisions.insert(u64Confirmed);
            for (const Json &jsEvent : readPlanEvents(meta, strProject, strPlanId, false)) {
                if (stringField(jsEvent, "type") == "confirmed") {
                    setConfirmedRevisions.insert(jsonUnsignedField(jsEvent, "revision"));
                }
            }
            for (const uint64_t u64Revision : setConfirmedRevisions) {
                const auto optPlan = readPlanRevision(meta, strProject, strPlanId, u64Revision);
                if (!optPlan) return false;
                const Json jsRecords = readPlanRecords(meta, strProject, strPlanId, u64Revision);
                if (stringField(jsState, "status") == "cancelled" &&
                    std::none_of(jsRecords.begin(), jsRecords.end(), [](const Json &jsRecord) {
                        return stringField(jsRecord, "kind") == "handover";
                    })) {
                    continue;
                }
                for (const Json &jsGroup : readRecollectionProgress(
                         meta, strProject, strPlanId, u64Revision, *optPlan, jsRecords, fnGuard)) {
                    if (jsonUnsignedField(jsGroup, "recollection_target") > 0 &&
                        jsGroup.value("remaining_target", Json()) != Json(uint64_t{0})) {
                        setScopes.emplace(stringField(jsGroup, "task_id"),
                                          stringField(jsGroup, "scene_id"));
                    }
                }
            }
            strCursor = entry.m_strKey;
        }
        if (!page.m_bTruncated) break;
        if (page.m_vEntries.empty()) return false;
    }
    return readOpenCollectionScopes(meta, strProject, setScopes);
}

Json previewInventoryGroups(MetaState &meta, const std::string &strProject,
                            const Json &jsEvidence, const Json &jsSelection,
                            const AlGuardFn &fnGuard) {
    ActiveLearningSelectionInput selectionInput;
    std::string strError;
    if (!parseSelectionInput(jsSelection, selectionInput, strError)) {
        throw err::invalidRequest("固定库存选择证据不可读取");
    }
    const auto setUsedEpisodes = jsEvidence.value("consumed_episode_ids", Json::array())
                                     .get<std::set<std::string>>();
    const auto setUsedSources = jsEvidence.value("consumed_source_group_ids", Json::array())
                                    .get<std::set<std::string>>();
    const auto setProtectedBatches = jsEvidence.value("protected_batches", Json::array())
                                         .get<std::set<std::string>>();
    const auto setProtectedSources = jsEvidence.value("protected_sources", Json::array())
                                         .get<std::set<std::string>>();
    auto &use = selectionInput.m_useEvidence;
    for (const EpisodeRecord &record : selectionInput.m_vecInventory) {
        const bool bUsed = setUsedEpisodes.contains(record.m_strEpisodeId) ||
                           setUsedSources.contains(record.m_strSourceGroupId);
        const bool bInventoryUsed = use.m_setConsumedEpisodeIds.contains(record.m_strEpisodeId) ||
                                    use.m_setConsumedSourceGroupIds.contains(record.m_strSourceGroupId);
        if (bInventoryUsed != bUsed) {
            selectionInput.m_scope.m_bActualTrainUseScopeComplete = false;
        }
        if (setProtectedBatches.contains(record.m_strCollectionBatchId) ||
            setProtectedSources.contains(record.m_strSourceGroupId)) {
            selectionInput.m_protected.m_vecProtectedEpisodes.push_back(
                {record.m_strEpisodeId, record.m_strCollectionBatchId, record.m_strSourceGroupId});
        }
    }
    use.m_setConsumedEpisodeIds.insert(setUsedEpisodes.begin(), setUsedEpisodes.end());
    use.m_setConsumedSourceGroupIds.insert(setUsedSources.begin(), setUsedSources.end());
    if (!loadReservations(meta, strProject, selectionInput.m_vecInventory,
                          selectionInput.m_reservations)) {
        throw err::invalidRequest("库存候选的工作预留记录不可读取");
    }

    std::vector<GroupRequest> vGroups;
    for (const Json &jsGroup : jsEvidence.value("groups", Json::array())) {
        GroupRequest group;
        group.m_strTaskId = stringField(jsGroup, "task_id");
        group.m_strSceneId = stringField(jsGroup, "scene_id");
        // One available pending annotation is enough to prioritize existing inventory.
        group.m_u64AnnotationQuota = 1;
        selectionInput.m_vecGroups.push_back({group.m_strTaskId, group.m_strSceneId,
                                              group.m_u64AnnotationQuota});
        vGroups.push_back(std::move(group));
    }
    const ActiveLearningSelectionPlan selection = selectBatchRoundRobinV1(selectionInput);
    std::string strDigestInput;
    Json jsGroups = buildPlanGroups(vGroups, selection, selectionInput.m_vecInventory,
                                   strDigestInput);
    std::set<std::pair<std::string, std::string>> setScopes;
    const bool bOpenWorkReadable = readExistingRecollectionScopes(meta, strProject, fnGuard,
                                                                setScopes);
    for (Json &jsGroup : jsGroups) {
        jsGroup["active_recollection"] = setScopes.contains(
            {stringField(jsGroup, "task_id"), stringField(jsGroup, "scene_id")});
        if (!bOpenWorkReadable) jsGroup["status"] = "recollection_work_unavailable";
    }
    return jsGroups;
}

// 读期间无法取得稳定 apply 边界时的保守投影：不保留任何“当前有效/当前无效”结论，
// 把历史入账全部记为未知，并让两个当前剩余目标都为 null。历史计数仍原样保留。
void forceRecollectionProgressUnknown(Json &jsProgress) {
    if (!jsProgress.is_array()) return;
    for (Json &jsGroup : jsProgress) {
        if (!jsGroup.is_object()) continue;
        const uint64_t u64Historical =
            jsGroup.contains("historical_qualified_count")
                ? jsonUnsignedField(jsGroup, "historical_qualified_count")
                : jsonUnsignedField(jsGroup, "qualified_count");
        jsGroup["qualified_count"] = u64Historical;
        jsGroup["historical_qualified_count"] = u64Historical;
        jsGroup["current_valid_count"] = uint64_t{0};
        jsGroup["current_invalid_count"] = uint64_t{0};
        jsGroup["current_unknown_count"] = u64Historical;
        jsGroup["current_remaining_target"] = nullptr;
        jsGroup["remaining_target"] = nullptr;
    }
}

AlOutcome readPlanGet(MetaState &meta, const std::string &strProject, const Json &jsInput,
                      bool bCanManage, const AlGuardFn &fnGuard) {
    const std::string strPlanId = stringField(jsInput, "plan_id");
    const auto optState = readPlanState(meta, strProject, strPlanId);
    if (!optState.has_value()) {
        return AlOutcome::failure("not_found", "计划不存在", {{"plan_id", strPlanId}});
    }
    const uint64_t u64Current = jsonUnsignedField(*optState, "current_revision");
    const uint64_t u64ConfirmedRevision =
        jsonUnsignedField(*optState, "confirmed_revision");
    const uint64_t u64LatestConfirmed =
        latestConfirmedRevision(meta, strProject, strPlanId, *optState);
    uint64_t u64Revision = 0;
    if (jsInput.contains("revision")) {
        if (!jsonUnsigned(jsInput["revision"], u64Revision) || u64Revision == 0) {
            return AlOutcome::failure("invalid_request", "revision 必须是正整数");
        }
    } else if (bCanManage) {
        u64Revision = u64Current;
    } else {
        // 非管理读的默认版本是最新已确认版本；没有确认版本即不可见。
        u64Revision = u64LatestConfirmed;
    }
    if (u64Revision == 0) {
        return AlOutcome::failure("not_found", "计划不存在", {{"plan_id", strPlanId}});
    }
    const bool bConfirmed = u64Revision == u64ConfirmedRevision ||
        planRevisionConfirmed(meta, strProject, strPlanId, u64Revision);
    if (!bCanManage && !bConfirmed) {
        return AlOutcome::failure("not_found", "计划不存在", {{"plan_id", strPlanId}});
    }
    const std::string strStatus =
        planRevisionStatus(*optState, u64Revision, bConfirmed, u64LatestConfirmed);
    if (strStatus == "draft" && !bCanManage) {
        return AlOutcome::failure("not_found", "计划不存在", {{"plan_id", strPlanId}});
    }
    const auto optPlan = readPlanRevision(meta, strProject, strPlanId, u64Revision);
    if (!optPlan.has_value()) {
        return AlOutcome::failure("not_found", "计划版本不存在",
                                  {{"plan_id", strPlanId}, {"revision", u64Revision}});
    }
    Json jsResponse = *optPlan;
    jsResponse["status"] = strStatus;
    jsResponse["revision_confirmed"] = bConfirmed;
    jsResponse["confirmed_revision"] = u64LatestConfirmed;
    // 只读详情可为已确认修订暴露权威固定 plan_ref，供 Web 选择为采集任务来源。
    // 以实际确认事件（含 confirmed_at）为准，不因状态字段自述而伪造；草稿、写入响应
    // 与历史字节导出都不添加此字段。
    if (bConfirmed && !planConfirmedAt(meta, strProject, strPlanId, u64Revision).empty()) {
        jsResponse["plan_ref"] = {{"plan_id", strPlanId},
                                  {"revision", u64Revision},
                                  {"sha256", planRevisionSha256(*optPlan)}};
    }
    jsResponse["events"] = readPlanEvents(meta, strProject, strPlanId, bCanManage);
    const Json jsRecords =
        readPlanRecords(meta, strProject, strPlanId, u64Revision);
    jsResponse["records"] = jsRecords;
    jsResponse["recollection_progress"] = readRecollectionProgress(
        meta, strProject, strPlanId, u64Revision, jsResponse, jsRecords, fnGuard);
    if (bConfirmed && jsResponse.contains("proposal_ref")) {
        const Json jsPlanRef = jsResponse.value("plan_ref", Json::object());
        Json jsWorkItems;
        jsResponse["recollection_work_items"] =
            readRecollectionTaskSummary(meta, strProject, jsPlanRef, jsWorkItems)
                ? std::move(jsWorkItems)
                : Json{{"status", "unavailable"}, {"items", Json::array()}};
    }
    return AlOutcome::success(std::move(jsResponse));
}

AlOutcome readPlanExport(MetaState &meta, const std::string &strProject,
                         const Json &jsInput, bool bCanManage,
                         const AlGuardFn &fnGuard) {
    const std::string strPlanId = stringField(jsInput, "plan_id");
    uint64_t u64Revision = 0;
    if (!jsonUnsigned(jsInput.value("revision", Json()), u64Revision) ||
        u64Revision == 0) {
        return AlOutcome::failure("invalid_request", "导出要求固定 revision");
    }
    const auto optState = readPlanState(meta, strProject, strPlanId);
    if (!optState.has_value()) {
        return AlOutcome::failure("not_found", "计划不存在", {{"plan_id", strPlanId}});
    }
    const uint64_t u64Confirmed = jsonUnsignedField(*optState, "confirmed_revision");
    const bool bConfirmed = u64Revision == u64Confirmed ||
        planRevisionConfirmed(meta, strProject, strPlanId, u64Revision);
    if (!bConfirmed) {
        // 非管理读不得通过 409/404 差异探测草稿版本是否存在。
        if (!bCanManage) {
            return AlOutcome::failure("not_found", "计划不存在", {{"plan_id", strPlanId}});
        }
        return AlOutcome::failure("invalid_state", "只能导出已确认的计划版本",
                                  {{"confirmed_revision", u64Confirmed},
                                   {"requested_revision", u64Revision}});
    }
    const uint64_t u64LatestConfirmed =
        latestConfirmedRevision(meta, strProject, strPlanId, *optState);
    const std::string strStatus =
        planRevisionStatus(*optState, u64Revision, bConfirmed, u64LatestConfirmed);
    const auto optPlan = readPlanRevision(meta, strProject, strPlanId, u64Revision);
    if (!optPlan.has_value()) {
        return AlOutcome::failure("not_found", "计划版本不存在",
                                  {{"plan_id", strPlanId}, {"revision", u64Revision}});
    }
    const Json jsRecords = readPlanRecords(meta, strProject, strPlanId, u64Revision);
    Json jsResponse = {{"export_version", 1},
                       {"plan_id", strPlanId},
                       {"revision", u64Revision},
                       {"status", strStatus},
                       {"revision_confirmed", true},
                       {"exported_at", nowRfc3339()},
                       {"plan", *optPlan},
                       {"recollection_progress",
                        readRecollectionProgress(meta, strProject, strPlanId, u64Revision,
                                                 *optPlan, jsRecords, fnGuard)},
                        {"events", readPlanEvents(meta, strProject, strPlanId, bCanManage)},
                        {"records", jsRecords}};
    if (optPlan->contains("proposal_ref")) {
        const Json jsPlanRef = {{"plan_id", strPlanId},
                                {"revision", u64Revision},
                                {"sha256", planRevisionSha256(*optPlan)}};
        Json jsWorkItems;
        jsResponse["recollection_work_items"] =
            readRecollectionTaskSummary(meta, strProject, jsPlanRef, jsWorkItems)
                ? std::move(jsWorkItems)
                : Json{{"status", "unavailable"}, {"items", Json::array()}};
    }
    return AlOutcome::success(std::move(jsResponse));
}

EngineResult toEngineResult(const AlOutcome &outcome, int nSuccessStatus) {
    if (outcome.m_bOk) {
        EngineResult result{nSuccessStatus, outcome.m_jsResponse};
        result.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
        return result;
    }
    return activeLearningError(httpStatusForAlCode(outcome.m_strCode), outcome.m_strCode,
                               outcome.m_strMessage, outcome.m_jsDetails);
}

}  // namespace

bool readRecollectionCommitmentOpen(
    MetaState &meta, const Json &jsCommitment,
    const std::function<bool(const std::string &, const Json &)> &fnGuard, bool &bOpen,
    bool bStrictOrderScope) {
    bOpen = false;
    if (!jsCommitment.is_object()) return false;
    const std::string strProject = stringField(jsCommitment, "project_id");
    const std::string strTask = stringField(jsCommitment, "task_id");
    const std::string strScene = stringField(jsCommitment, "scene_id");
    const Json jsPlanRef = objectField(jsCommitment, "plan_ref");
    const std::string strPlanId = stringField(jsPlanRef, "plan_id");
    const std::string strProposalDigest = stringField(jsCommitment, "proposal_digest");
    const std::string strInstruction = stringField(jsCommitment, "instruction");
    uint64_t u64Revision = 0;
    uint64_t u64TargetCount = 0;
    uint64_t u64Allocated = 0;
    const std::string strSha = stringField(jsPlanRef, "sha256");
    if (jsonUnsignedField(jsCommitment, "schema_version") != 1 ||
        !validOpaqueId(strProject) || !validOpaqueId(strTask) ||
        !validOpaqueId(strScene) || !validOpaqueId(strPlanId) ||
        !jsonUnsigned(jsPlanRef.value("revision", Json()), u64Revision) ||
        u64Revision == 0 || !isHex64(strSha) || !isHex64(strProposalDigest) ||
        !jsonUnsigned(jsCommitment.value("target_count", Json()), u64TargetCount) ||
        u64TargetCount == 0 || u64TargetCount > 512 ||
        !jsonUnsigned(jsCommitment.value("allocated_count", Json()), u64Allocated) ||
        u64Allocated > u64TargetCount || strInstruction.empty() ||
        strInstruction.size() > kAlMaxReasonBytes) {
        return false;
    }
    const auto optState = readPlanState(meta, strProject, strPlanId);
    if (!optState.has_value()) return false;
    if (stringField(*optState, "project_id") != strProject ||
        stringField(*optState, "plan_id") != strPlanId) {
        return false;
    }
    const auto optPlan = readPlanRevision(meta, strProject, strPlanId, u64Revision);
    if (!optPlan.has_value()) return false;
    if (stringField(*optPlan, "project_id") != strProject ||
        stringField(*optPlan, "plan_id") != strPlanId ||
        jsonUnsignedField(*optPlan, "revision") != u64Revision ||
        planRevisionSha256(*optPlan) != strSha) {
        return false;
    }
    // 只有实际被确认过的固定计划正文才能成为活承诺；草稿或伪造 sha 一律不可读。
    if (!planRevisionConfirmed(meta, strProject, strPlanId, u64Revision)) return false;
    const std::string strStatus = stringField(*optState, "status");
    if (strStatus != "confirmed" && strStatus != "cancelled") return false;

    const Json jsBinding = objectField(*optPlan, "proposal_binding");
    if (jsBinding.empty() ||
        stringField(jsBinding, "proposal_digest") != strProposalDigest ||
        stringField(jsBinding, "instruction") != strInstruction) {
        return false;
    }
    Json jsGroup = Json::object();
    for (const Json &jsCandidate : optPlan->value("groups", Json::array())) {
        if (stringField(jsCandidate, "task_id") == strTask &&
            stringField(jsCandidate, "scene_id") == strScene) {
            jsGroup = jsCandidate;
            break;
        }
    }
    if (jsGroup.empty() ||
        jsonUnsignedField(jsGroup, "recollection_target") != u64TargetCount) {
        return false;
    }
    const Json jsRecords = readPlanRecords(meta, strProject, strPlanId, u64Revision);
    if (strStatus == "confirmed") {
        bool bFoundProgress = false;
        for (const Json &jsProgress :
             readRecollectionProgress(meta, strProject, strPlanId, u64Revision, *optPlan,
                                      jsRecords, fnGuard)) {
            if (stringField(jsProgress, "task_id") != strTask ||
                stringField(jsProgress, "scene_id") != strScene) {
                continue;
            }
            bFoundProgress = true;
            const Json jsRemaining = jsProgress.value("remaining_target", Json());
            if (jsRemaining.is_null()) {
                // 当前有效性无法核对时保守保留承诺，不能用未知冒充已结清。
                bOpen = true;
            } else {
                uint64_t u64Remaining = 0;
                if (!jsonUnsigned(jsRemaining, u64Remaining)) return false;
                bOpen = u64Remaining > 0;
            }
            break;
        }
        if (!bFoundProgress) return false;
        if (bOpen) return true;
    }
    // 同范围仍有未处置采集任务/执行单时继续占用；已取消但留有物理交接记录的计划
    // 也保守保留范围，直到采集侧显式处置。
    std::set<std::pair<std::string, std::string>> setScopes;
    if (!readOpenCollectionScopes(meta, strProject, setScopes, &jsPlanRef,
                                  bStrictOrderScope)) {
        return false;
    }
    if (setScopes.contains({strTask, strScene})) bOpen = true;
    if (strStatus == "cancelled") {
        const bool bHasHandover =
            std::any_of(jsRecords.begin(), jsRecords.end(), [](const Json &jsRecord) {
                return stringField(jsRecord, "kind") == "handover";
            });
        if (bHasHandover) bOpen = true;
    }
    return true;
}

CollectionPlanSource resolveCollectionPlanSource(MetaState &meta,
                                                 const std::string &strProject,
                                                 const Json &jsPlanRef,
                                                 const std::string &strTaskId,
                                                 const std::string &strSceneId) {
    const auto fnFail = [](const std::string &strCode, const std::string &strMessage,
                           Json jsDetails = Json::object()) {
        CollectionPlanSource source;
        source.m_strCode = strCode;
        source.m_strMessage = strMessage;
        source.m_jsDetails = std::move(jsDetails);
        return source;
    };

    if (strProject.empty()) {
        return fnFail("invalid_reference", "缺少项目");
    }
    if (!validOpaqueId(strTaskId) || !validOpaqueId(strSceneId)) {
        return fnFail("invalid_reference", "task_id/scene_id 无效",
                      {{"task_id", strTaskId}, {"scene_id", strSceneId}});
    }
    if (!jsPlanRef.is_object()) {
        return fnFail("invalid_reference", "plan_ref 必须是对象");
    }
    for (auto iterField = jsPlanRef.begin(); iterField != jsPlanRef.end(); ++iterField) {
        if (iterField.key() != "plan_id" && iterField.key() != "revision" &&
            iterField.key() != "sha256") {
            return fnFail("invalid_reference", "plan_ref 包含未知字段",
                          {{"field", iterField.key()}});
        }
    }
    const std::string strPlanId = stringField(jsPlanRef, "plan_id");
    uint64_t u64Revision = 0;
    if (!validOpaqueId(strPlanId) ||
        !jsonUnsigned(jsPlanRef.value("revision", Json()), u64Revision) ||
        u64Revision == 0) {
        return fnFail("invalid_reference", "plan_ref 缺少有效的 plan_id/revision");
    }
    bool bHasSha = false;
    std::string strExpectedSha;
    if (jsPlanRef.contains("sha256")) {
        if (!jsPlanRef["sha256"].is_string()) {
            return fnFail("invalid_reference", "plan_ref.sha256 必须是字符串");
        }
        strExpectedSha = jsPlanRef["sha256"].get<std::string>();
        if (!isHex64(strExpectedSha)) {
            return fnFail("invalid_reference", "plan_ref.sha256 必须是 64 位小写十六进制");
        }
        bHasSha = true;
    }

    const auto optPlan = readPlanRevision(meta, strProject, strPlanId, u64Revision);
    if (!optPlan.has_value()) {
        return fnFail("plan_not_found", "计划修订不存在",
                      {{"plan_id", strPlanId}, {"revision", u64Revision}});
    }
    const Json &jsPlan = *optPlan;
    // 同一项目是硬边界：项目作用域键只保证查找范围，正文也必须自述同一项目，
    // 防止损坏或跨项目复制记录被当成有效来源。
    if (stringField(jsPlan, "project_id") != strProject) {
        return fnFail("project_mismatch", "计划修订不属于当前项目",
                      {{"plan_id", strPlanId}, {"revision", u64Revision}});
    }
    if (stringField(jsPlan, "plan_id") != strPlanId ||
        jsonUnsignedField(jsPlan, "revision") != u64Revision) {
        return fnFail("invalid_plan_record", "计划修订身份与固定引用不一致",
                      {{"plan_id", strPlanId}, {"revision", u64Revision}});
    }

    // 草稿与未确认修订失败关闭；历史已确认修订保持可读，由调用方决定是否用于新任务。
    if (!planRevisionConfirmed(meta, strProject, strPlanId, u64Revision)) {
        return fnFail("revision_not_confirmed", "计划修订尚未确认",
                      {{"plan_id", strPlanId}, {"revision", u64Revision}});
    }
    const std::string strConfirmedAt = planConfirmedAt(meta, strProject, strPlanId, u64Revision);
    if (strConfirmedAt.empty()) {
        return fnFail("invalid_plan_record", "计划确认事件缺少确认时刻",
                      {{"plan_id", strPlanId}, {"revision", u64Revision}});
    }
    const auto optState = readPlanState(meta, strProject, strPlanId);
    if (!optState.has_value()) {
        return fnFail("invalid_plan_record", "计划状态不可读",
                      {{"plan_id", strPlanId}, {"revision", u64Revision}});
    }
    const uint64_t u64LatestConfirmed =
        latestConfirmedRevision(meta, strProject, strPlanId, *optState);
    const std::string strRevisionStatus =
        planRevisionStatus(*optState, u64Revision, true, u64LatestConfirmed);

    // 摘要在确认校验之后计算并先行强制：未确认修订不会经错误详情泄漏正文规范摘要；
    // 持久化引用一旦带 sha256，任何正文差异都在读取分组前失败关闭。
    const std::string strPlanSha256 = planRevisionSha256(jsPlan);
    if (bHasSha && strExpectedSha != strPlanSha256) {
        return fnFail("plan_digest_mismatch", "plan_ref.sha256 与已确认计划正文不一致",
                      {{"plan_id", strPlanId},
                       {"revision", u64Revision},
                       {"expected_sha256", strExpectedSha},
                       {"actual_sha256", strPlanSha256}});
    }

    const Json jsGroups = jsPlan.value("groups", Json::array());
    if (!jsGroups.is_array()) {
        return fnFail("invalid_plan_record", "计划分组不可读",
                      {{"plan_id", strPlanId}, {"revision", u64Revision}});
    }
    const Json *pGroup = nullptr;
    std::size_t nMatches = 0;
    for (const Json &jsGroup : jsGroups) {
        if (!jsGroup.is_object()) continue;
        if (stringField(jsGroup, "task_id") != strTaskId ||
            stringField(jsGroup, "scene_id") != strSceneId) {
            continue;
        }
        ++nMatches;
        pGroup = &jsGroup;
    }
    if (nMatches == 0 || pGroup == nullptr) {
        return fnFail("group_not_found", "计划中不存在该任务/场景分组",
                      {{"plan_id", strPlanId},
                       {"revision", u64Revision},
                       {"task_id", strTaskId},
                       {"scene_id", strSceneId}});
    }
    if (nMatches > 1) {
        return fnFail("invalid_plan_record", "计划中同一任务/场景分组重复",
                      {{"plan_id", strPlanId},
                       {"revision", u64Revision},
                       {"task_id", strTaskId},
                       {"scene_id", strSceneId}});
    }
    if (jsonUnsignedField(*pGroup, "recollection_target") == 0) {
        return fnFail("recollection_target_missing", "该分组没有正复采目标",
                      {{"plan_id", strPlanId},
                       {"revision", u64Revision},
                       {"task_id", strTaskId},
                       {"scene_id", strSceneId}});
    }
    CollectionPlanSource source;
    source.m_bOk = true;
    source.m_strCode = "ok";
    source.m_strPlanId = strPlanId;
    source.m_u64Revision = u64Revision;
    source.m_jsPlanRef = {{"plan_id", strPlanId},
                          {"revision", u64Revision},
                          {"sha256", strPlanSha256}};
    source.m_strPlanSha256 = strPlanSha256;
    source.m_strRevisionStatus = strRevisionStatus;
    source.m_bCurrentConfirmed = strRevisionStatus == "confirmed";
    source.m_bProposalBound = jsPlan.contains("proposal_ref");
    source.m_strConfirmedAt = strConfirmedAt;
    source.m_strTaskId = strTaskId;
    source.m_strSceneId = strSceneId;
    source.m_jsGroup = *pGroup;
    return source;
}

bool CollectionFeedbackOrigin::valid() const {
    return validOpaqueId(m_strCollectionTaskId) && m_u64CollectionTaskRevision > 0 &&
           validOpaqueId(m_strClosureId) && validOpaqueId(m_strCollectionBatchId);
}

Json CollectionFeedbackOrigin::toJson() const {
    return {{"collection_task_id", m_strCollectionTaskId},
            {"collection_task_revision", m_u64CollectionTaskRevision},
            {"closure_id", m_strClosureId},
            {"collection_batch_id", m_strCollectionBatchId}};
}

std::string CollectionFeedbackOrigin::fingerprint() const {
    return collectionFeedbackOriginFingerprint(toJson());
}

CollectionPlanFeedbackResult stageCollectionPlanFeedback(
    MetaState &meta, const std::string &strProject, const std::string &strActor,
    const std::string &strAuditKey, const std::string &strCreatedAt, int64_t i64NowMs,
    const Json &jsPlanRef, const CollectionFeedbackOrigin &origin,
    const std::string &strReason, const Json &jsArtifact, const Json &jsPrepared,
    const std::function<bool(const std::string &, const Json &)> &fnGuard,
    std::vector<MetaState::RawWrite> &vParentWrites) {
    const auto fnFail = [](const std::string &strCode, const std::string &strMessage,
                           Json jsDetails = Json::object()) {
        CollectionPlanFeedbackResult result;
        result.m_strCode = strCode;
        result.m_strMessage = strMessage;
        result.m_jsDetails = std::move(jsDetails);
        return result;
    };

    if (strProject.empty() || strActor.empty() || strAuditKey.empty() ||
        strCreatedAt.empty() || i64NowMs <= 0) {
        return fnFail("invalid_request", "缺少项目/操作者/审计键/确定性时间");
    }
    if (strReason.empty() || strReason.size() > kAlMaxReasonBytes) {
        return fnFail("invalid_request", "reason 必填或超限");
    }
    if (!fnGuard) {
        return fnFail("invalid_request", "缺少证据守卫函数");
    }
    if (!jsArtifact.is_object() || jsArtifact.empty() ||
        !validArtifactShape(jsArtifact)) {
        return fnFail("invalid_artifact", "artifact 固定引用不完整");
    }
    if (!jsPrepared.is_object()) {
        return fnFail("invalid_evidence", "prepared 必须是对象");
    }
    const Json jsRecord = objectField(jsPrepared, "record");
    if (jsRecord.empty()) {
        return fnFail("invalid_evidence", "缺少已准备的结果证据");
    }
    // 保留来源只能走内部参数；结果正文不得自带同名标记覆盖来源。
    if (jsRecord.contains(kAlCollectionFeedbackOriginField)) {
        return fnFail("invalid_evidence", "结果正文不能携带内部来源标记");
    }
    if (!origin.valid()) {
        return fnFail("invalid_reference", "内部来源标识无效");
    }
    Json jsOrigin;
    if (const auto optError =
            normalizeCollectionFeedbackOrigin(origin.toJson(), jsOrigin)) {
        return fnFail(optError->m_strCode, optError->m_strMessage, optError->m_jsDetails);
    }
    // CT 来源必须携带精确正文 SHA；解析器允许缺省 SHA 的模式只供 Web 只读投影使用。
    if (!jsPlanRef.is_object() || !jsPlanRef.contains("sha256")) {
        return fnFail("invalid_reference", "采集反馈要求精确 plan_ref.sha256");
    }

    const std::string strRecordPlanId = stringField(jsRecord, "plan_id");
    uint64_t u64RecordPlanRevision = 0;
    if (strRecordPlanId.empty() ||
        !jsonUnsigned(jsRecord.value("plan_revision", Json()), u64RecordPlanRevision) ||
        u64RecordPlanRevision == 0) {
        return fnFail("invalid_evidence", "结果记录缺少固定 plan_id/plan_revision");
    }
    const std::string strResultId = stringField(jsRecord, "result_id");
    uint64_t u64ResultRevision = 0;
    if (strResultId.empty() || strResultId.size() > 256 ||
        !jsonUnsigned(jsRecord.value("revision", Json()), u64ResultRevision) ||
        u64ResultRevision == 0) {
        return fnFail("invalid_evidence", "结果记录缺少稳定 result_id/revision");
    }
    if (jsRecord.contains("project_id")) {
        if (!jsRecord["project_id"].is_string() ||
            jsRecord["project_id"].get<std::string>() != strProject) {
            return fnFail("project_mismatch", "结果记录不属于当前项目");
        }
    }
    const auto iterEpisodes = jsRecord.find("episodes");
    if (iterEpisodes == jsRecord.end() || !iterEpisodes->is_array() ||
        iterEpisodes->empty()) {
        return fnFail("invalid_evidence", "结果记录缺少 episodes");
    }
    const Json &jsEpisodes = *iterEpisodes;
    if (jsEpisodes.size() > kAlMaxCreditEpisodes) {
        return fnFail("invalid_evidence", "结果 episode 数超过上限");
    }
    if (jsRecord.contains("task_id") && !jsRecord["task_id"].is_string()) {
        return fnFail("invalid_evidence", "结果记录 task_id 类型非法");
    }
    if (jsRecord.contains("scene_id") && !jsRecord["scene_id"].is_string()) {
        return fnFail("invalid_evidence", "结果记录 scene_id 类型非法");
    }
    std::string strTask = stringField(jsRecord, "task_id");
    std::string strScene = stringField(jsRecord, "scene_id");
    if (strTask.empty() != strScene.empty()) {
        return fnFail("invalid_evidence", "结果记录的 task_id/scene_id 不完整");
    }
    const std::string strOriginBatch = origin.m_strCollectionBatchId;
    if (jsRecord.contains("collection_batch_id")) {
        if (!jsRecord["collection_batch_id"].is_string() ||
            jsRecord["collection_batch_id"].get<std::string>() != strOriginBatch) {
            return fnFail("invalid_evidence", "结果记录批次与内部来源不一致",
                          {{"reason", "batch_mismatch"}});
        }
    }
    bool bHaveGroup = !strTask.empty();
    for (const Json &jsEpisode : jsEpisodes) {
        if (!jsEpisode.is_object()) {
            return fnFail("invalid_evidence", "episode 形状非法");
        }
        const Json jsQualified = objectField(jsEpisode, "qualified_evidence");
        if (jsQualified.empty()) {
            return fnFail("invalid_evidence", "episode 缺少 qualified_evidence");
        }
        const std::string strQEpisode = stringField(jsQualified, "episode_id");
        const std::string strQSource = stringField(jsQualified, "source_group_id");
        const std::string strQBatch = stringField(jsQualified, "collection_batch_id");
        const std::string strQTask = stringField(jsQualified, "task_id");
        const std::string strQScene = stringField(jsQualified, "scene_id");
        const std::string strQStarted = stringField(jsQualified, "started_at");
        if (strQEpisode.empty() || strQSource.empty() || strQBatch.empty() ||
            strQTask.empty() || strQScene.empty() || strQStarted.empty()) {
            return fnFail("invalid_evidence", "qualified_evidence 身份不完整");
        }
        if (strQBatch != strOriginBatch) {
            return fnFail("invalid_evidence", "实际批次与内部来源不一致",
                          {{"reason", "batch_mismatch"},
                           {"collection_batch_id", strQBatch}});
        }
        if (bHaveGroup) {
            if (strQTask != strTask || strQScene != strScene) {
                return fnFail("invalid_evidence", "episode 任务/场景与分组不一致",
                              {{"task_id", strQTask}, {"scene_id", strQScene}});
            }
        } else {
            strTask = strQTask;
            strScene = strQScene;
            bHaveGroup = true;
        }
    }
    if (!validOpaqueId(strTask) || !validOpaqueId(strScene)) {
        return fnFail("invalid_evidence", "结果任务/场景无效");
    }

    const CollectionPlanSource source =
        resolveCollectionPlanSource(meta, strProject, jsPlanRef, strTask, strScene);
    if (!source.m_bOk) {
        return fnFail(source.m_strCode, source.m_strMessage, source.m_jsDetails);
    }
    // 计划身份只能由 trusted plan_ref 决定；prepared 正文必须精确匹配，不能覆盖。
    if (source.m_strPlanId != strRecordPlanId ||
        source.m_u64Revision != u64RecordPlanRevision) {
        return fnFail("invalid_evidence",
                      "结果记录的 plan_id/plan_revision 与可信 plan_ref 不一致",
                      {{"plan_id", strRecordPlanId},
                       {"plan_revision", u64RecordPlanRevision},
                       {"plan_ref_id", source.m_strPlanId},
                       {"plan_ref_revision", source.m_u64Revision}});
    }

    Json jsInput = {{"plan_id", source.m_strPlanId},
                    {"expected_revision", source.m_u64Revision},
                    {"kind", "recollection"},
                    {"reason", strReason},
                    {"artifact", jsArtifact},
                    {"prepared", jsPrepared},
                    {"evidence_digest", evidenceDigest(jsRecord)},
                    {kAlCollectionFeedbackOriginField, jsOrigin}};
    // 审计键按内部来源、计划版本与结果身份再命名空间化，避免与公开 plan-record 或
    // 同一来源下其他结果的审计键互相覆盖。
    const std::string strScopedAuditKey =
        std::string("collection-feedback|") + source.m_strPlanId + "|" +
        std::to_string(source.m_u64Revision) + "|" +
        collectionFeedbackOriginFingerprint(jsOrigin) + "|" + strResultId + "|" +
        std::to_string(u64ResultRevision) + "|" + strAuditKey;
    AlContext ctx{meta,
                  strProject,
                  strActor,
                  "plan-record",
                  strScopedAuditKey,
                  strCreatedAt,
                  i64NowMs,
                  fnGuard};
    std::vector<MetaState::RawWrite> vAlWrites;
    const AlOutcome outcome =
        handlePlanRecord(ctx, jsInput, vAlWrites, false, jsOrigin);
    if (!outcome.m_bOk) {
        return fnFail(outcome.m_strCode, outcome.m_strMessage, outcome.m_jsDetails);
    }
    // 成功后才把 AL 写并入父集合；调用方与 CT 结项写同批提交，失败不留下部分写。
    vParentWrites.insert(vParentWrites.end(), vAlWrites.begin(), vAlWrites.end());

    CollectionPlanFeedbackResult result;
    result.m_bOk = true;
    result.m_strCode = "ok";
    result.m_jsResponse = outcome.m_jsResponse;
    result.m_strPlanId = source.m_strPlanId;
    result.m_u64Revision = source.m_u64Revision;
    result.m_strRevisionStatus = source.m_strRevisionStatus;
    result.m_bCurrentConfirmed = source.m_bCurrentConfirmed;
    result.m_strResultId = strResultId;
    result.m_u64ResultRevision = u64ResultRevision;
    result.m_u64RecordSeq =
        jsonUnsignedField(outcome.m_jsResponse, "record_seq");
    return result;
}

// 测试缝：只在确定性单测里替换证据准备/守卫实现；生产为空并走证据实现单元。
void setActiveLearningEvidenceHooksForTest(
    DistributedEngine &engine,
    std::function<EngineResult(const std::string &, const std::string &, const Json &)> fnPrepare,
    std::function<bool(const std::string &, const Json &)> fnGuard) {
    std::lock_guard<std::mutex> lkGuard(g_mtxAlEvidenceHooks);
    g_mapAlEvidenceHooks[&engine] = AlEvidenceHooks{std::move(fnPrepare), std::move(fnGuard)};
}

// ---- 能力 ----

bool DistributedEngine::activeLearningWorkflowEnabled() {
    if (m_meta == nullptr || m_raft == nullptr) return false;
    if (!m_raft->isVoter()) return false;
    if (onCommandVersion() < cmd::kActiveLearningCommandVersion) return false;
    // 在途成员配置可能引入尚未上报能力的新成员：在配置提交并收敛前不得声称已就绪。
    const RaftNode::LineageAppendContext context = m_raft->lineageAppendContext();
    if (context.m_u64ConfPendingIndex != 0) return false;
    // 已应用水位 >= 14 是可证明的历史能力：cv14 命令只可能在全体已提交成员确认后提交，
    // 且后续成员准入必须不低于该水位。Follower 的 peer 能力表恒为空，因此先认这个证明。
    if (m_meta->maxCommandVersion() >= cmd::kActiveLearningCommandVersion) return true;
    return commandVersionAcceptedByPeers(cmd::kActiveLearningCommandVersion);
}

// ---- 提交后的 apply ----

std::string DistributedEngine::applyActiveLearningCommand(const Json &jsCmd) {
    if (m_meta == nullptr) return applyStorageFailureResult("状态机不可用");
    const std::string strOpName = stringOrEmpty(jsCmd, "op");
    const bool bTypedResultOp = strOpName == cmd::kActiveLearningTypedResultV1;
    const bool bRecheckOp = strOpName == cmd::kActiveLearningRecollectionRecheckV1;
    const bool bRecollectionProposalOp =
        strOpName == cmd::kActiveLearningProposalV1;
    const bool bAnnotationProposalOp =
        strOpName == cmd::kActiveLearningAnnotationProposalV1;
    const bool bProposalOp = bRecollectionProposalOp || bAnnotationProposalOp;
    const bool bRecollectionCancel = strOpName == cmd::kActiveLearningRecollectionCancelV1;
    const std::string strProject = stringOrEmpty(jsCmd, "project_id");
    const std::string strActor = stringOrEmpty(jsCmd, "actor_id");
    const std::string strSession = stringOrEmpty(jsCmd, "session_digest");
    const std::string strOperation = stringOrEmpty(jsCmd, "operation");
    const int64_t i64Now = jsonIntField(jsCmd, "now_ms");
    if (strProject.empty() || strActor.empty() || strOperation.empty() ||
        !knownOperations().contains(strOperation) ||
        !writeOperations().contains(strOperation) ||
        (bRecollectionCancel && strOperation != "plan-cancel")) {
        return applyResult(false, "invalid_request", "命令缺少项目/操作者/操作", Json::object());
    }
    // apply 时的强制项目权限：Leader 初判不能替代状态机复核；时间取命令携带值，重放确定。
    if (!workflowActorAllowed(strProject, strActor, strSession, "data.manage", i64Now)) {
        return applyResult(false, "forbidden", "权限或登录状态已改变", Json::object());
    }
    // cv15：在幂等重放前先确认 op 形状、类型化 kind 与独立幂等键族。旧 cv14 键不得
    // 命中类型化重放；cv14 分支不进入此判据，保持原顺序与语义。
    if (bTypedResultOp) {
        if (strOperation != "plan-record") {
            return applyResult(false, "invalid_request",
                               "类型化结果命令只允许 plan-record", Json::object());
        }
        const Json jsTypedInput = jsCmd.value("input", Json::object());
        if (!jsTypedInput.is_object()) {
            return applyResult(false, "invalid_request", "input 必须是对象", Json::object());
        }
        if (!typedResultKinds().contains(stringField(jsTypedInput, "kind"))) {
            return applyResult(false, "invalid_request",
                               "类型化结果命令只接受 annotation/quality/training/validation",
                               Json::object());
        }
        // scopeIdempotencyKey 的形状为 op|resource|client_key；cv15 使用独立 op 家族
        // 并以 plan_id 作资源，必须在重放前确认命令确实携带该规范化族前缀。
        const std::string strTypedFamily =
            std::string("active-learning-typed:") + strOperation;
        const std::string strTypedScopePrefix =
            strTypedFamily + "|" + stringField(jsTypedInput, "plan_id") + "|";
        const std::string strTypedCommandKey = stringOrEmpty(jsCmd, "idempotency_key");
        if (strTypedCommandKey.size() <= strTypedScopePrefix.size() ||
            strTypedCommandKey.compare(0, strTypedScopePrefix.size(),
                                       strTypedScopePrefix) != 0) {
            return applyResult(false, "invalid_request",
                               "类型化结果命令缺少独立幂等键作用域", Json::object());
        }
    }
    // cv16：复采复核使用独立 op 与独立幂等键族，旧 cv14/15 命令不得执行本操作，本 op
    // 也不得执行旧操作。形状与作用域在重放前确认，避免旧键命中新语义。
    if (bRecheckOp) {
        if (strOperation != "recollection-recheck") {
            return applyResult(false, "invalid_request",
                               "复采复核命令只允许 recollection-recheck",
                               Json::object());
        }
        const Json jsRecheckInput = jsCmd.value("input", Json::object());
        if (!jsRecheckInput.is_object()) {
            return applyResult(false, "invalid_request", "input 必须是对象",
                               Json::object());
        }
        const std::string strInputKind = stringField(jsRecheckInput, "kind");
        if (!strInputKind.empty() && strInputKind != kAlRecollectionRecheckKind) {
            return applyResult(false, "invalid_request",
                               "复核命令 kind 必须是 recollection_recheck",
                               Json::object());
        }
        const std::string strRecheckFamily =
            std::string("active-learning-recheck:") + strOperation;
        const std::string strRecheckScopePrefix =
            strRecheckFamily + "|" + stringField(jsRecheckInput, "plan_id") + "|";
        const std::string strRecheckCommandKey =
            stringOrEmpty(jsCmd, "idempotency_key");
        if (strRecheckCommandKey.size() <= strRecheckScopePrefix.size() ||
            strRecheckCommandKey.compare(0, strRecheckScopePrefix.size(),
                                         strRecheckScopePrefix) != 0) {
            return applyResult(false, "invalid_request",
                               "复采复核命令缺少独立幂等键作用域", Json::object());
        }
    } else if (strOperation == "recollection-recheck") {
        return applyResult(false, "invalid_request",
                           "该操作只允许走复采复核命令", Json::object());
    }
    // cv41：固定提案承接使用独立 op 与独立幂等键族；形状、操作与作用域在重放前确认，
    // 旧键不会命中新语义，重放仍先于提案依据和权限变化返回首结果。
    if (bProposalOp) {
        if (strOperation != "plan-create" && strOperation != "plan-revise" &&
            strOperation != "plan-confirm") {
            return applyResult(false, "invalid_request",
                               "固定提案命令只允许 plan-create/plan-revise/plan-confirm",
                               Json::object());
        }
        const Json jsProposalInput = jsCmd.value("input", Json::object());
        if (!jsProposalInput.is_object()) {
            return applyResult(false, "invalid_request", "input 必须是对象", Json::object());
        }
        uint64_t u64Basis = 0;
        const Json jsProposalBinding =
            objectField(jsProposalInput, "proposal_binding");
        if (!jsonUnsigned(jsProposalInput.value("proposal_basis_index", Json()), u64Basis) ||
            !jsProposalBinding.is_object() || jsProposalBinding.empty()) {
            return applyResult(false, "invalid_request", "固定提案命令缺少预览依据或绑定",
                               Json::object());
        }
        // 旧 cv41 复采绑定在 recommendation_kind 引入前缺省该字段；缺省仍按复采解释。
        // cv43 只接受待标注绑定，两种 op 不得互相借用。
        const std::string strBindingKind =
            stringField(jsProposalBinding, "recommendation_kind").empty()
                ? std::string("recollection")
                : stringField(jsProposalBinding, "recommendation_kind");
        const std::string strExpectedKind =
            bAnnotationProposalOp ? std::string("annotation")
                                  : std::string("recollection");
        if (strBindingKind != strExpectedKind) {
            return applyResult(false, "invalid_request",
                               bAnnotationProposalOp
                                   ? "待标注提案命令只接受 annotation 绑定"
                                   : "复采提案命令只接受 recollection 绑定",
                               Json::object());
        }
        // cv41 保持历史幂等族逐字不变；cv43 使用独立族，避免两类提案互相重放。
        const std::string strProposalFamily =
            (bAnnotationProposalOp
                 ? std::string("active-learning-annotation-proposal:")
                 : std::string("active-learning-proposal:")) +
            strOperation;
        const std::string strProposalScopePrefix =
            strProposalFamily + "|" + stringField(jsProposalInput, "plan_id") + "|";
        const std::string strProposalCommandKey = stringOrEmpty(jsCmd, "idempotency_key");
        if (strProposalCommandKey.size() <= strProposalScopePrefix.size() ||
            strProposalCommandKey.compare(0, strProposalScopePrefix.size(),
                                          strProposalScopePrefix) != 0) {
            return applyResult(false, "invalid_request",
                               "固定提案命令缺少独立幂等键作用域", Json::object());
        }
    } else {
        const Json jsProbeInput = jsCmd.value("input", Json::object());
        if (jsProbeInput.is_object() &&
            (jsProbeInput.contains("proposal_ref") ||
             jsProbeInput.contains("proposal_binding") ||
             jsProbeInput.contains("proposal_basis_index"))) {
            return applyResult(false, "invalid_request",
                               "固定提案字段只允许经提案命令提交", Json::object());
        }
    }
    if (idempotencyConflict(*m_meta, jsCmd)) {
        return applyResult(false, "idempotency_conflict", "同一编号的请求内容不同",
                           Json::object());
    }
    if (const auto optReplay = idempotentReplay(*m_meta, jsCmd); optReplay.has_value()) {
        return applyResult(true, "ok", "", *optReplay);
    }
    // 提案预览依据必须在 apply 时仍对应紧接着的下一条日志：Leader 在预览前后观察到
    // 同一 applied==commit，提交只会在 basis+1 施加；中间插入任何命令都视为证据变化。
    if (bProposalOp) {
        const Json jsProposalInput = jsCmd.value("input", Json::object());
        uint64_t u64Basis = 0;
        jsonUnsigned(jsProposalInput.value("proposal_basis_index", Json()), u64Basis);
        const uint64_t u64ApplyIndex = jsonUnsignedField(jsCmd, "apply_index");
        if (u64ApplyIndex == 0 ||
            u64Basis == std::numeric_limits<uint64_t>::max() ||
            u64ApplyIndex != u64Basis + 1) {
            return applyResult(false, "evidence_changed",
                               "固定提案预览依据已过期，请重新预览", Json::object());
        }
        // 重放已返回；首次施加仍需训练交付权限，避免数据管理权限单独承接训练侧提案。
        if (!workflowActorAllowed(strProject, strActor, strSession, "training.deliver",
                                  i64Now)) {
            return applyResult(false, "forbidden", "权限或登录状态已改变", Json::object());
        }
    }
    const Json jsInput = jsCmd.value("input", Json::object());
    if (!jsInput.is_object()) {
        return applyResult(false, "invalid_request", "input 必须是对象", Json::object());
    }
    const std::string strCreatedAt = stringOrEmpty(jsCmd, "created_at");
    const std::string strIdempotencyKey = stringOrEmpty(jsCmd, "idempotency_key");
    if (strCreatedAt.empty() || strCreatedAt.size() > 64 || strIdempotencyKey.empty()) {
        return applyResult(false, "invalid_request", "命令缺少时间或幂等标识", Json::object());
    }
    AlContext ctx{*m_meta,
                  strProject,
                  strActor,
                  strOperation,
                  strIdempotencyKey,
                  strCreatedAt,
                  i64Now,
                  [this](const std::string &strGuardProject, const Json &jsGuards) {
                      const AlEvidenceHooks hooks = alEvidenceHooksFor(this);
                      if (hooks.m_fnGuard) return hooks.m_fnGuard(strGuardProject, jsGuards);
                      return activeLearningEvidenceGuardsCurrent(strGuardProject, jsGuards);
                  }};
    ctx.m_bStrictOrderScope =
        commandVersionOf(jsCmd) >= cmd::kRecollectionStrictCloseCommandVersion;
    std::vector<MetaState::RawWrite> vWrites;
    AlOutcome outcome;
    if (strOperation == "feedback-register") {
        outcome = handleFeedbackRegister(ctx, jsInput, vWrites);
    } else if (strOperation == "inventory-freeze") {
        outcome = handleInventoryFreeze(ctx, jsInput, vWrites);
    } else if (strOperation == "plan-create") {
        outcome = handlePlanCreate(ctx, jsInput, vWrites, bAnnotationProposalOp);
    } else if (strOperation == "plan-revise") {
        outcome = handlePlanRevise(ctx, jsInput, vWrites, bAnnotationProposalOp);
    } else if (strOperation == "plan-confirm") {
        outcome = handlePlanConfirm(ctx, jsInput, vWrites, bAnnotationProposalOp);
    } else if (strOperation == "plan-cancel") {
        outcome = handlePlanCancel(ctx, jsInput, vWrites, bRecollectionCancel);
    } else if (strOperation == "plan-record") {
        outcome = handlePlanRecord(ctx, jsInput, vWrites, bTypedResultOp);
    } else if (strOperation == "recollection-recheck") {
        outcome = handleRecollectionRecheck(ctx, jsInput, vWrites);
    } else {
        return applyResult(false, "invalid_request", "未知主动学习操作", Json::object());
    }
    if (!outcome.m_bOk) {
        return applyResult(false, outcome.m_strCode, outcome.m_strMessage, outcome.m_jsDetails);
    }
    appendIdempotencyWrite(vWrites, jsCmd, dumpJson(outcome.m_jsResponse));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("主动学习状态保存失败");
    }
    return applyResult(true, "ok", "", outcome.m_jsResponse);
}

// ---- 唯一入口 ----

EngineResult DistributedEngine::activeLearningRequest(
    const std::string &strProjectId, const std::string &strUserId,
    const std::string &strSessionDigest, const std::string &strOperation,
    const Json &jsInput, const std::string &strIdempotencyKey) {
    if (strProjectId.empty()) {
        return activeLearningError(403, "project_required", "需要当前项目");
    }
    if (!knownOperations().contains(strOperation)) {
        return activeLearningError(404, "not_found", "未知主动学习操作");
    }
    if (!jsInput.is_object()) {
        return activeLearningError(400, "invalid_request", "请求正文必须是 JSON 对象");
    }
    // 所有读、写与幂等重放都必须先取得新鲜读视图（ReadIndex），再判断当前权限/状态。
    if (!ensureFreshRead()) {
        return activeLearningError(503, "database_unavailable",
                                   "元数据尚未跟上主节点，请重试");
    }
    const int64_t i64Now = epochMsNow();
    const bool bWrite = writeOperations().contains(strOperation);
    const bool bCanManage =
        workflowActorAllowed(strProjectId, strUserId, strSessionDigest, "data.manage", i64Now);
    if (bWrite) {
        if (!bCanManage) {
            return activeLearningError(403, "forbidden", "没有执行此操作的项目写权限");
        }
        if (strIdempotencyKey.empty()) {
            return activeLearningError(400, "invalid_request", "缺少 Idempotency-Key");
        }
        try {
            validateIdempotencyKey(strIdempotencyKey);
        } catch (const Error &errorKey) {
            return activeLearningError(400, "invalid_request", errorKey.what());
        }
    } else if (!bCanManage &&
               !workflowActorAllowed(strProjectId, strUserId, strSessionDigest, "data.read",
                                     i64Now)) {
        return activeLearningError(403, "forbidden", "没有读取此项目数据的权限");
    }

    // 读侧复核评估使用与 apply 相同的证据守卫实现（生产为证据实现单元，测试可注入），
    // 但只读当前元数据，绝不追加复核记录。
    const AlGuardFn fnReadGuard = [this](const std::string &strGuardProject,
                                         const Json &jsGuards) {
        const AlEvidenceHooks hooks = alEvidenceHooksFor(this);
        if (hooks.m_fnGuard) return hooks.m_fnGuard(strGuardProject, jsGuards);
        return activeLearningEvidenceGuardsCurrent(strGuardProject, jsGuards);
    };

    if (strOperation == "recollection-preview") {
        if (!bCanManage ||
            !workflowActorAllowed(strProjectId, strUserId, strSessionDigest, "training.deliver",
                                  i64Now)) {
            return activeLearningError(403, "forbidden", "复采预览需要数据管理与训练交付权限");
        }
        const Json jsFeedbackRef = objectField(jsInput, "feedback_ref");
        const Json jsInputArtifact = objectField(jsInput, "input_artifact");
        const Json jsPolicyRef = objectField(jsInput, "policy_ref");
        const std::string strInventoryId = stringField(jsInput, "inventory_id");
        std::vector<FeedbackRef> vRefs;
        if (jsInput.size() != 4 || jsFeedbackRef.size() != 2 ||
            jsInputArtifact.size() != 5 || jsPolicyRef.size() != 5 ||
            !validArtifactShape(jsInputArtifact) || !validArtifactShape(jsPolicyRef) ||
            !validOpaqueId(strInventoryId) ||
            parseFeedbackRefs(Json::array({jsFeedbackRef}), vRefs).has_value()) {
            return activeLearningError(400, "invalid_request", "复采预览需要固定反馈、输入、库存与策略引用");
        }
        if (m_raft == nullptr || m_meta == nullptr) {
            return activeLearningError(503, "database_unavailable", "元数据不可读取");
        }
        const uint64_t u64PreviewApplied = m_raft->appliedIndex();
        if (u64PreviewApplied != m_raft->commitIndex()) {
            return activeLearningError(409, "evidence_changed", "预览证据正在变更，请重试");
        }
        const FeedbackRef &ref = vRefs.front();
        const auto optFeedback = loadFeedback(*m_meta, strProjectId, ref.m_strFeedbackId,
                                              ref.m_u64Revision);
        const auto optInventory = loadInventory(*m_meta, strProjectId, strInventoryId);
        if (!optFeedback || !optInventory) {
            return activeLearningError(404, "not_found", "反馈或库存不存在");
        }
        if (!fnReadGuard(strProjectId, optFeedback->m_jsRecord.value("guards", Json())) ||
            !fnReadGuard(strProjectId, optInventory->m_jsRecord.value("guards", Json()))) {
            return activeLearningError(409, "evidence_unavailable", "反馈或库存证据已变更");
        }
        constexpr std::size_t kMaxPreviewArtifactBytes = 64U * 1024U * 1024U;
        std::size_t nReadArtifacts = 0;
        std::size_t nReadArtifactBytes = 0;
        bool bEvidenceBudgetExceeded = false;
        const auto fnReadArtifact = [&](const Json &jsRef, std::string &strBytes) {
            if (nReadArtifacts < kRecollectionRulesMaxEvidenceRefs &&
                !bEvidenceBudgetExceeded) {
                ++nReadArtifacts;
                EngineResult result = readActiveLearningArtifact(strProjectId, jsRef, strBytes);
                nReadArtifactBytes += strBytes.size();
                if (nReadArtifactBytes <= kMaxPreviewArtifactBytes) return result;
                strBytes.clear();
            }
            bEvidenceBudgetExceeded = true;
            return activeLearningError(413, "preview_evidence_limit", "复采预览证据超过读取上限");
        };
        const auto fnReadSnapshot = [&](const std::string &strSnapshotId) {
            return workflowRequest(strProjectId, strUserId, strSessionDigest, "snapshot-export",
                                   {{"snapshot_id", strSnapshotId}}, "");
        };
        std::string strPolicyBytes;
        EngineResult policyArtifact = fnReadArtifact(jsPolicyRef, strPolicyBytes);
        if (policyArtifact.m_nStatus != 200) return policyArtifact;
        Json jsPolicy;
        try {
            jsPolicy = parseJsonStrict(strPolicyBytes, "复采分析策略");
        } catch (const std::exception &) {
            return activeLearningError(422, "invalid_policy", "复采分析策略不是有效的 JSON");
        }
        EngineResult evidence = normalizeRecollectionEvidence(
            optFeedback->m_jsRecord, jsInputArtifact, fnReadArtifact, fnReadSnapshot);
        if (bEvidenceBudgetExceeded) {
            return activeLearningError(413, "preview_evidence_limit", "复采预览证据超过读取上限");
        }
        if (evidence.m_nStatus != 200) return evidence;
        Json &jsEvidence = evidence.m_jsBody;
        const auto fnAddGap = [&jsEvidence](const std::string &strReason) {
            jsEvidence["complete"] = false;
            jsEvidence["reasons"].push_back(strReason);
        };
        if (!optFeedback->m_bPlannable) fnAddGap("feedback_not_plannable");
        if (!jsonBoolField(optInventory->m_jsRecord, "plannable")) {
            fnAddGap("inventory_not_plannable");
        }
        if (optFeedback->m_strModelRef != optInventory->m_strReferenceModel ||
            optFeedback->m_strContextMapping != optInventory->m_strContextMapping) {
            fnAddGap("feedback_inventory_reference_mismatch");
        }
        const Json jsInventoryGroups = previewInventoryGroups(
            *m_meta, strProjectId, jsEvidence,
            objectField(optInventory->m_jsRecord, "selection_input"), fnReadGuard);
        const Json jsBasis = {{"project_id", strProjectId},
                              {"feedback_ref", jsFeedbackRef},
                              {"input_artifact", jsInputArtifact},
                              {"policy_ref", jsPolicyRef},
                              {"inventory_id", strInventoryId},
                              {"inventory_digest", optInventory->m_strEvidenceDigest},
                              {"feedback_digest", optFeedback->m_strEvidenceDigest}};
        if (u64PreviewApplied != m_raft->appliedIndex() ||
            u64PreviewApplied != m_raft->commitIndex()) {
            return activeLearningError(409, "evidence_changed", "预览证据已变更，请重试");
        }
        return buildRecollectionPreview(jsEvidence, jsPolicy, jsInventoryGroups, jsBasis);
    }

    if (!bWrite) {
        if (strOperation == "feedback-list") {
            return toEngineResult(readFeedbackList(*m_meta, strProjectId, jsInput), 200);
        }
        if (strOperation == "inventory-list") {
            return toEngineResult(readInventoryList(*m_meta, strProjectId, jsInput), 200);
        }
        if (strOperation == "plan-list") {
            return toEngineResult(readPlanList(*m_meta, strProjectId, jsInput, bCanManage), 200);
        }
        // 计划详情/导出的分组计数同时依赖计数记录与原交付记录。ReadIndex 只保证读取
        // 起点不旧；扫描期间仍可能有 apply 落盘。用 Raft 已应用/已提交索引做最小原子
        // 观察：扫描前后都要求 applied==commit 且 applied 未变，否则有界重试；仍不稳定
        // 时把当前有效性投影整体降为 unknown，绝不混合两个 apply 边界来宣称有效。
        // 注意：不使用 max_command_version——业务写入的 cv 通常低于已持久化水位，水位
        // 可能在业务写之后仍不前进，不能充当 apply 代次。
        const auto fnObserveReadBoundary = [&](uint64_t &u64Applied, uint64_t &u64Commit) {
            if (m_raft == nullptr) {
                u64Applied = 0;
                u64Commit = 0;
                return true;
            }
            u64Applied = m_raft->appliedIndex();
            u64Commit = m_raft->commitIndex();
            return u64Applied == u64Commit;
        };
        const auto fnReadPlan = [&]() -> AlOutcome {
            if (strOperation == "plan-get") {
                return readPlanGet(*m_meta, strProjectId, jsInput, bCanManage, fnReadGuard);
            }
            return readPlanExport(*m_meta, strProjectId, jsInput, bCanManage, fnReadGuard);
        };
        AlOutcome outcome;
        bool bStable = false;
        constexpr int kReadStableAttempts = 3;
        for (int nAttempt = 0; nAttempt < kReadStableAttempts; ++nAttempt) {
            uint64_t u64AppliedBefore = 0;
            uint64_t u64CommitBefore = 0;
            uint64_t u64AppliedAfter = 0;
            uint64_t u64CommitAfter = 0;
            const bool bStableBefore =
                fnObserveReadBoundary(u64AppliedBefore, u64CommitBefore);
            outcome = fnReadPlan();
            const bool bStableAfter =
                fnObserveReadBoundary(u64AppliedAfter, u64CommitAfter);
            bStable = bStableBefore && bStableAfter &&
                      u64AppliedBefore == u64AppliedAfter &&
                      u64CommitBefore == u64CommitAfter;
            if (!outcome.m_bOk || bStable) break;
            if (nAttempt + 1 < kReadStableAttempts) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        }
        if (outcome.m_bOk && !bStable) {
            forceRecollectionProgressUnknown(
                outcome.m_jsResponse["recollection_progress"]);
        }
        return toEngineResult(outcome, 200);
    }

    Json jsCommandInput = jsInput;
    // 类型化结果必须在幂等探测之前确定：pre-upgrade 的 cv14 plan-record 幂等键属于旧
    // 作用域，绝不能重放一个类型化结果请求。kind 只取请求正文；真正的类型/分组绑定
    // 仍由 apply 的 cv15 路径复核。
    const bool bTypedResultWrite =
        strOperation == "plan-record" &&
        typedResultKinds().contains(stringField(jsInput, "kind"));
    const bool bRecheckWrite = strOperation == "recollection-recheck";
    // cv41 复用既有 create/revise/confirm 操作名，但只在新提案/已绑定提案的路径上启用。
    // 先只看客户端是否带 proposal_ref；确认则按目标计划修订是否已有不可变绑定判定。
    bool bProposalConfirm = false;
    bool bRecollectionConfirmCv49 = false;
    if (strOperation == "plan-confirm") {
        const std::string strPlanId = stringField(jsInput, "plan_id");
        uint64_t u64Expected = 0;
        if (validOpaqueId(strPlanId) &&
            jsonUnsigned(jsInput.value("expected_revision", Json()), u64Expected) &&
            u64Expected > 0) {
            if (const auto optPlan =
                    readPlanRevision(*m_meta, strProjectId, strPlanId, u64Expected);
                optPlan.has_value()) {
                bProposalConfirm = !objectField(*optPlan, "proposal_ref").empty() ||
                                   !objectField(*optPlan, "proposal_binding").empty();
            }
        }
    }
    const bool bClientProposal =
        (strOperation == "plan-create" || strOperation == "plan-revise") &&
        jsInput.contains("proposal_ref");
    const bool bProposalWrite = bClientProposal || bProposalConfirm;
    // 提案写操作在提交前就要选择独立幂等族与命令 op。复采保持历史 cv41 族，
    // 待标注使用 cv43 族；这里只做确定性的“预期类别”推导，真正类别仍由服务端
    // 重跑预览后的 decision 复核，客户端正文不能自报类别。
    std::string strProposalAction;
    if (bClientProposal) {
        uint64_t u64Quota = 0;
        uint64_t u64Target = 0;
        const Json jsGroups = jsInput.value("groups", Json::array());
        if (jsGroups.is_array() && jsGroups.size() == 1 &&
            jsGroups[0].is_object() &&
            jsonUnsigned(jsGroups[0].value("annotation_quota", Json()), u64Quota) &&
            jsonUnsigned(jsGroups[0].value("recollection_target", Json()), u64Target)) {
            strProposalAction =
                (u64Target == 0 && u64Quota > 0) ? "annotation" : "recollection";
        } else if (strOperation == "plan-revise") {
            // 仅修订绑定、不重传 groups 时，类别由既有不可变绑定决定；否则待标注
            // 草稿会被误落到 cv41 幂等族。
            const std::string strPlanId = stringField(jsInput, "plan_id");
            uint64_t u64Expected = 0;
            Json jsBinding;
            if (validOpaqueId(strPlanId) &&
                jsonUnsigned(jsInput.value("expected_revision", Json()), u64Expected) &&
                u64Expected > 0) {
                if (const auto optPlan =
                        readPlanRevision(*m_meta, strProjectId, strPlanId, u64Expected);
                    optPlan.has_value()) {
                    jsBinding = objectField(*optPlan, "proposal_binding");
                }
            }
            strProposalAction =
                stringField(jsBinding, "recommendation_kind") == "annotation"
                    ? "annotation"
                    : "recollection";
        } else {
            strProposalAction = "recollection";
        }
    } else if (bProposalConfirm) {
        const std::string strPlanId = stringField(jsInput, "plan_id");
        uint64_t u64Expected = 0;
        Json jsBinding;
        if (validOpaqueId(strPlanId) &&
            jsonUnsigned(jsInput.value("expected_revision", Json()), u64Expected) &&
            u64Expected > 0) {
            if (const auto optPlan =
                    readPlanRevision(*m_meta, strProjectId, strPlanId, u64Expected);
                optPlan.has_value()) {
                jsBinding = objectField(*optPlan, "proposal_binding");
            }
        }
        const std::string strKind = stringField(jsBinding, "recommendation_kind");
        strProposalAction = strKind == "annotation" ? "annotation" : "recollection";
    }
    bool bRecollectionCancel = false;
    if (strOperation == "plan-cancel") {
        const std::string strPlanId = stringField(jsInput, "plan_id");
        const auto optState = readPlanState(*m_meta, strProjectId, strPlanId);
        if (optState) {
            const uint64_t u64Current = jsonUnsignedField(*optState, "current_revision");
            const auto optPlan = readPlanRevision(*m_meta, strProjectId, strPlanId, u64Current);
            bRecollectionCancel = optPlan && optPlan->contains("proposal_ref");
        }
    }
    const int nSuccessStatus = (strOperation == "feedback-register" ||
                                strOperation == "inventory-freeze" ||
                                strOperation == "plan-create")
                                   ? 201
                                   : 200;
    // 幂等重放必须早于“当前状态/预期版本”预检：确认成功后的同键重试应返回首次结果，
    // 而不是因为状态已从 draft 变为 confirmed 而拿到失效的 409。同键不同正文仍 409。
    std::string strResource;
    if (strOperation == "plan-create" || strOperation == "plan-revise" ||
        strOperation == "plan-confirm" || strOperation == "plan-cancel") {
        // 同一资源的续写/确认/取消共用资源作用域：同键但不同 expected_revision 或正文
        // 会命中指纹冲突，而不是被当成新请求。
        strResource = stringField(jsInput, "plan_id");
    }
    // 非类型化请求保持既有作用域键完全不变（含 plan-record 不带资源的旧键）；类型化
    // 结果使用独立键族，并以 plan_id 作为资源作用域，避免旧 cv14 键命中新 op 的重放。
    std::string strScopedKey;
    if (bProposalWrite) {
        // 固定提案有独立键族；既有 cv14 人工计划键、cv41 复采提案键与 cv43 待标注
        // 提案键互不命中。复采族字符串保持历史逐字不变。
        strScopedKey = scopeIdempotencyKey(
            (strProposalAction == "annotation"
                 ? std::string("active-learning-annotation-proposal:")
                 : std::string("active-learning-proposal:")) +
                strOperation,
            strResource, strIdempotencyKey);
    } else if (bRecheckWrite) {
        // 独立复核键族：旧 cv14/15 键绝不能命中新操作，反之亦然；以计划作为资源作用域。
        strScopedKey = scopeIdempotencyKey("active-learning-recheck:" + strOperation,
                                           stringField(jsInput, "plan_id"),
                                           strIdempotencyKey);
    } else if (bTypedResultWrite) {
        strScopedKey = scopeIdempotencyKey("active-learning-typed:" + strOperation,
                                           stringField(jsInput, "plan_id"),
                                           strIdempotencyKey);
    } else {
        strScopedKey = scopeIdempotencyKey("active-learning:" + strOperation, strResource,
                                           strIdempotencyKey);
    }
    const std::string strFingerprint = idempotencyFingerprint(
        Json{{"project_id", strProjectId},
             {"actor_id", strUserId},
             {"operation", strOperation},
             {"input", jsInput}});
    {
        const Json jsReplayProbe = {{"idempotency_tenant", strProjectId},
                                    {"idempotency_key", strScopedKey},
                                    {"idempotency_fingerprint", strFingerprint}};
        if (idempotencyConflict(*m_meta, jsReplayProbe)) {
            return activeLearningError(409, "idempotency_conflict",
                                       "同一编号的请求内容不同");
        }
        if (const auto optReplay = idempotentReplay(*m_meta, jsReplayProbe);
            optReplay.has_value()) {
            EngineResult result{nSuccessStatus, *optReplay};
            result.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
            return result;
        }
    }
    // 固定提案的 Leader 预检：严格重跑只读预览，捕获同一边界，验证提交分组摘要，
    // 再把服务端派生绑定放进内部命令正文。重放已在上方返回，绝不会被新证据状态改写。
    const auto fnMapProposalPreviewFailure = [](const EngineResult &preview) -> EngineResult {
        if (preview.m_nStatus == 403) {
            return activeLearningError(403, "forbidden", "固定提案预览需要训练交付权限");
        }
        if (preview.m_nStatus == 413) return preview;
        if (preview.m_nStatus == 503) {
            return activeLearningError(503, "database_unavailable",
                                       "固定提案预览暂时不可用");
        }
        if (preview.m_nStatus == 404) {
            return activeLearningError(404, "not_found", "固定提案引用的证据不存在");
        }
        if (preview.m_nStatus == 400 || preview.m_nStatus == 422) {
            return activeLearningError(422, "invalid_evidence", "固定提案预览证据不合法");
        }
        return activeLearningError(409, "evidence_changed",
                                   "固定提案预览已变化，请重新生成提案");
    };
    const auto fnProposalPreview = [&](const Json &jsProposalRef,
                                       const std::string &strTask,
                                       const std::string &strScene, uint64_t &u64Basis,
                                       Json &jsPreviewBody,
                                       Json &jsGroupOut) -> std::optional<EngineResult> {
        Json jsPreviewRequest;
        std::string strDigest;
        if (!parseProposalRef(jsProposalRef, jsPreviewRequest, strDigest)) {
            return activeLearningError(422, "invalid_evidence",
                                       "固定提案引用不完整或格式无效");
        }
        if (m_raft == nullptr) {
            return activeLearningError(503, "database_unavailable", "元数据不可读取");
        }
        const uint64_t u64Before = m_raft->appliedIndex();
        if (u64Before != m_raft->commitIndex()) {
            return activeLearningError(409, "evidence_changed",
                                       "预览证据正在变更，请重试");
        }
        EngineResult preview =
            activeLearningRequest(strProjectId, strUserId, strSessionDigest,
                                  "recollection-preview", jsPreviewRequest, "");
        if (preview.m_nStatus != 200) return fnMapProposalPreviewFailure(preview);
        const uint64_t u64After = m_raft->appliedIndex();
        if (u64Before != u64After || u64After != m_raft->commitIndex()) {
            return activeLearningError(409, "evidence_changed",
                                       "预览证据已变更，请重试");
        }
        const Json *pGroup = proposalPreviewGroup(preview.m_jsBody, strTask, strScene);
        if (pGroup == nullptr) {
            return activeLearningError(422, "invalid_evidence",
                                       "固定提案摘要未命中计划任务×场景分组");
        }
        if (const auto optError =
                validatePreviewProposalGroup(*pGroup, strDigest)) {
            if (strOperation == "plan-confirm") {
                return activeLearningError(409, "evidence_changed",
                                           "固定提案已变化，请重新预览");
            }
            return toEngineResult(*optError, 200);
        }
        u64Basis = u64Before;
        jsPreviewBody = preview.m_jsBody;
        jsGroupOut = *pGroup;
        return std::nullopt;
    };
    const auto fnResolveProposalGroup =
        [&](std::string &strTask, std::string &strScene, uint64_t &u64Target,
            uint64_t &u64Quota) -> std::optional<EngineResult> {
        std::vector<GroupRequest> vGroups;
        if (jsInput.contains("groups")) {
            if (const auto optError = parseGroupRequests(jsInput["groups"], vGroups)) {
                return toEngineResult(*optError, 200);
            }
        } else if (strOperation == "plan-revise") {
            const std::string strPlanId = stringField(jsInput, "plan_id");
            uint64_t u64Expected = 0;
            if (!validOpaqueId(strPlanId) ||
                !jsonUnsigned(jsInput.value("expected_revision", Json()), u64Expected) ||
                u64Expected == 0) {
                return activeLearningError(400, "invalid_request",
                                           "plan_id/expected_revision 无效");
            }
            const auto optState = readPlanState(*m_meta, strProjectId, strPlanId);
            if (!optState.has_value()) {
                return activeLearningError(404, "not_found", "计划不存在");
            }
            uint64_t u64Base = 0;
            const std::string strStatus = stringField(*optState, "status");
            if (strStatus == "draft") {
                u64Base = jsonUnsignedField(*optState, "current_revision");
            } else if (strStatus == "confirmed") {
                u64Base = jsonUnsignedField(*optState, "confirmed_revision");
            }
            if (u64Base == 0) {
                return activeLearningError(409, "invalid_state",
                                           "计划状态不允许承接固定提案");
            }
            const auto optPrior =
                readPlanRevision(*m_meta, strProjectId, strPlanId, u64Base);
            if (!optPrior.has_value()) {
                return activeLearningError(404, "not_found", "当前计划版本不可读");
            }
            vGroups = groupRequestsFromPlan(*optPrior);
        } else {
            return activeLearningError(400, "invalid_request",
                                       "固定提案计划必须提供 groups");
        }
        if (vGroups.size() != 1) {
            return activeLearningError(422, "invalid_evidence",
                                       "一个固定提案只能承接一个任务×场景分组");
        }
        strTask = vGroups.front().m_strTaskId;
        strScene = vGroups.front().m_strSceneId;
        u64Target = vGroups.front().m_u64RecollectionTarget;
        u64Quota = vGroups.front().m_u64AnnotationQuota;
        return std::nullopt;
    };

    if (bClientProposal) {
        if (!workflowActorAllowed(strProjectId, strUserId, strSessionDigest,
                                  "training.deliver", i64Now)) {
            return activeLearningError(403, "forbidden",
                                       "承接固定提案需要训练交付权限");
        }
        std::string strTask;
        std::string strScene;
        uint64_t u64Target = 0;
        uint64_t u64Quota = 0;
        if (const auto optFailure =
                fnResolveProposalGroup(strTask, strScene, u64Target, u64Quota)) {
            return *optFailure;
        }
        uint64_t u64Basis = 0;
        Json jsPreviewBody;
        Json jsGroup;
        if (const auto optFailure = fnProposalPreview(
                jsInput["proposal_ref"], strTask, strScene, u64Basis, jsPreviewBody,
                jsGroup)) {
            return *optFailure;
        }
        const Json jsCounts = objectField(jsGroup, "counts");
        const uint64_t u64Suggested =
            jsonUnsignedField(jsCounts, "suggested_new_qualified_count");
        const uint64_t u64Pending =
            jsonUnsignedField(jsCounts, "pending_annotation_sources");
        const std::string strDecision = stringField(jsGroup, "decision");
        // 服务端重跑预览决定的类别才是唯一依据；客户端分组只用于选择初始幂等族，
        // 两者不一致时失败关闭，绝不让待标注请求落到复采 op（或反向）。
        const std::string strResolvedAction =
            strDecision == "annotate_existing" ? "annotation" : "recollection";
        if (strResolvedAction != strProposalAction) {
            return activeLearningError(422, "invalid_evidence",
                                       "固定提案类别与请求额度不一致");
        }
        if (!commandVersionAcceptedForSubmission(
                strResolvedAction == "annotation"
                    ? cmd::kActiveLearningAnnotationProposalCommandVersion
                    : cmd::kActiveLearningProposalCommandVersion)) {
            return activeLearningError(
                503, "cluster_version_too_old",
                strResolvedAction == "annotation"
                    ? "待标注提案承接要求全部成员支持命令版本 43"
                    : "复采提案承接要求全部成员支持命令版本 41");
        }
        if (strDecision == "recollect_demo") {
            if (u64Quota != 0 || u64Target == 0 || u64Target > u64Suggested) {
                return activeLearningError(422, "invalid_evidence",
                                           "复采目标不得超过固定提案建议数量",
                                           {{"suggested_new_qualified_count",
                                             u64Suggested},
                                            {"recollection_target", u64Target},
                                            {"annotation_quota", u64Quota}});
            }
        } else if (strDecision == "annotate_existing") {
            if (u64Target != 0 || u64Quota == 0 || u64Quota > u64Pending) {
                return activeLearningError(422, "invalid_evidence",
                                           "待标注额度不得超过固定提案候选数量",
                                           {{"pending_annotation_sources", u64Pending},
                                            {"recollection_target", u64Target},
                                            {"annotation_quota", u64Quota}});
            }
        } else {
            return activeLearningError(422, "invalid_evidence",
                                       "固定提案已不是可承接的建议");
        }
        jsCommandInput["proposal_binding"] =
            proposalBindingFromGroup(jsPreviewBody, jsGroup, u64Target, u64Quota);
        jsCommandInput["proposal_basis_index"] = u64Basis;
    }

    if (strOperation == "recollection-recheck") {
        // Leader 预检：只按目标记录定位原交付，再从它保存的不可变固定 artifact 重新
        // 归一化证据。缺失、不可读、形状不符或守卫在当前元数据上已陈旧都返回 409，
        // 不构造“看起来有效”的复核输入。
        const std::string strPlanId = stringField(jsInput, "plan_id");
        uint64_t u64Expected = 0;
        uint64_t u64RecordSeq = 0;
        if (!validOpaqueId(strPlanId) ||
            !jsonUnsigned(jsInput.value("expected_revision", Json()), u64Expected) ||
            u64Expected == 0 ||
            !jsonUnsigned(jsInput.value("record_seq", Json()), u64RecordSeq) ||
            u64RecordSeq == 0) {
            return activeLearningError(
                400, "invalid_request",
                "plan_id/expected_revision/record_seq 无效");
        }
        const std::string strReason = stringField(jsInput, "reason");
        if (strReason.empty() || strReason.size() > kAlMaxReasonBytes) {
            return activeLearningError(400, "invalid_request", "reason 必填");
        }
        const std::string strInputKind = stringField(jsInput, "kind");
        if (!strInputKind.empty() && strInputKind != kAlRecollectionRecheckKind) {
            return activeLearningError(400, "invalid_request",
                                       "kind 必须是 recollection_recheck");
        }
        const auto optState = readPlanState(*m_meta, strProjectId, strPlanId);
        if (!optState.has_value()) {
            return activeLearningError(404, "not_found", "计划不存在");
        }
        const uint64_t u64Confirmed =
            jsonUnsignedField(*optState, "confirmed_revision");
        if (u64Expected != u64Confirmed &&
            !planRevisionConfirmed(*m_meta, strProjectId, strPlanId, u64Expected)) {
            return activeLearningError(409, "invalid_state",
                                       "复核只能绑定精确的已确认版本");
        }
        if (!readPlanRevision(*m_meta, strProjectId, strPlanId, u64Expected).has_value()) {
            return activeLearningError(404, "not_found", "计划版本不存在");
        }
        const auto optOriginal = readRecord(
            *m_meta,
            planRecordKey(strProjectId, strPlanId, u64Expected, u64RecordSeq),
            "active learning plan record");
        if (!optOriginal.has_value()) {
            return activeLearningError(409, "invalid_state", "目标结果记录不存在");
        }
        const Json &jsOriginal = *optOriginal;
        if (stringField(jsOriginal, "kind") != "recollection" ||
            stringField(jsOriginal, "plan_id") != strPlanId ||
            stringField(jsOriginal, "project_id") != strProjectId ||
            jsonUnsignedField(jsOriginal, "revision") != u64Expected) {
            return activeLearningError(409, "invalid_state",
                                       "目标记录不是同一计划版本的复采交付");
        }
        const Json jsOriginalRecord = objectField(jsOriginal, "record");
        const Json jsCredit = objectField(jsOriginal, "credit");
        const Json jsCredited = jsCredit.value("credited", Json::array());
        if (jsOriginalRecord.empty() || !jsCredited.is_array() || jsCredited.empty()) {
            return activeLearningError(409, "invalid_state",
                                       "目标记录没有可复核的已入账复采证据");
        }
        if (jsCredited.size() > kAlMaxCreditEpisodes) {
            return activeLearningError(409, "invalid_evidence",
                                       "原复采入账 episode 数超过上限");
        }
        const Json jsArtifact = jsOriginal.value("artifact", Json());
        if (!validArtifactShape(jsArtifact)) {
            return activeLearningError(409, "evidence_unavailable",
                                       "原复采固定 artifact 不可用");
        }
        EngineResult prepared;
        try {
            const AlEvidenceHooks hooks = alEvidenceHooksFor(this);
            if (hooks.m_fnPrepare) {
                prepared =
                    hooks.m_fnPrepare(strProjectId, kAlRecheckPrepareKind, jsArtifact);
            } else {
                prepared = prepareActiveLearningEvidence(strProjectId, kAlRecheckPrepareKind,
                                                         jsArtifact);
            }
        } catch (const std::exception &) {
            return activeLearningError(409, "evidence_unavailable",
                                       "复核证据暂时不可用");
        }
        if (prepared.m_nStatus != 200) {
            return activeLearningError(409, "evidence_unavailable",
                                       "复核证据暂时不可用");
        }
        const Json jsRecord = objectField(prepared.m_jsBody, "record");
        const Json jsGuards = objectField(prepared.m_jsBody, "guards");
        if (jsRecord.empty() || jsGuards.empty()) {
            return activeLearningError(409, "evidence_unavailable",
                                       "复核证据暂时不可用");
        }
        if (stringField(jsRecord, "plan_id") != strPlanId ||
            jsonUnsignedField(jsRecord, "plan_revision") != u64Expected) {
            return activeLearningError(
                409, "evidence_changed", "复核证据的 plan_id/plan_revision 与目标不一致");
        }
        if (!sameFixedPin(objectField(jsRecord, "artifact"), jsArtifact)) {
            return activeLearningError(
                409, "evidence_changed", "复核证据 artifact 与原交付固定引用不一致");
        }
        if (!jsonBoolField(jsGuards, "complete")) {
            return activeLearningError(409, "evidence_unavailable",
                                       "复核证据守卫不完整");
        }
        if (!jsonBoolField(jsGuards, "strict_fixed_pins")) {
            return activeLearningError(409, "evidence_unavailable",
                                       "复核证据缺少严格固定 pin 标记");
        }
        bool bGuardCurrent = false;
        try {
            const AlEvidenceHooks hooks = alEvidenceHooksFor(this);
            bGuardCurrent = hooks.m_fnGuard
                                ? hooks.m_fnGuard(strProjectId, jsGuards)
                                : activeLearningEvidenceGuardsCurrent(strProjectId, jsGuards);
        } catch (const std::exception &) {
            bGuardCurrent = false;
        }
        if (!bGuardCurrent) {
            return activeLearningError(409, "evidence_changed",
                                       "复核证据引用已变化，请稍后重试");
        }
        jsCommandInput["prepared"] = {{"record", jsRecord}, {"guards", jsGuards}};
        jsCommandInput["prepared_digest"] = evidenceDigest(jsRecord);
        jsCommandInput["original_record_digest"] = evidenceDigest(jsOriginalRecord);
    }
    if (strOperation == "feedback-register" || strOperation == "inventory-freeze" ||
        strOperation == "plan-record") {
        // 证据准备接受 feedback/inventory/record 以及类型化结果的 record:<kind> 通道。
        // 结果记录的业务 kind 留在请求正文，由 apply 校验；不能绕过解析器直接登记。
        std::string strPrepareKind =
            strOperation == "feedback-register"
                ? kAlFeedbackKind
                : (strOperation == "inventory-freeze" ? kAlInventoryKind : kAlRecordKind);
        bool bPrepareArtifact = true;
        if (strOperation == "plan-record") {
            const std::string strRecordKind = stringField(jsInput, "kind");
            // 类型化结果（annotation/quality/training/validation）走专用解析通道；
            // 复采、回执/交接附件与历史 issue 继续使用通用 record 通道。
            if (typedResultKinds().contains(strRecordKind)) {
                strPrepareKind = std::string(kAlRecordKind) + ":" + strRecordKind;
                // 类型化结果写入使用独立 cv=15 op；提交侧版本/在途成员门控与 cv=14
                // 相同，未达到时 commit 返回 cluster_version_too_old（对外 503），
                // 因此不再额外暴露独立能力字段。
            }
            const Json jsArtifact = jsInput.value("artifact", Json());
            const bool bHasArtifact = jsArtifact.is_object() && !jsArtifact.empty();
            if (!bHasArtifact) {
                // 人工交接/回执：无外部固定文件时只接受规范 handover 正文；apply 会再把
                // manifest_sha256 绑定到精确确认版本的冻结名单摘要。
                if (strRecordKind != "handover" && strRecordKind != "receipt") {
                    return activeLearningError(422, "invalid_artifact",
                                               "该 kind 必须提供固定 artifact");
                }
                Json jsHandover;
                if (const auto optError =
                        normalizeHandover(jsInput.value("handover", Json()), jsHandover)) {
                    return activeLearningError(400, optError->m_strCode,
                                               optError->m_strMessage,
                                               optError->m_jsDetails);
                }
                bPrepareArtifact = false;
            }
        }
        if (bPrepareArtifact) {
            const Json jsArtifact = jsInput.value("artifact", Json());
            if (!validArtifactShape(jsArtifact)) {
                return activeLearningError(422, "invalid_artifact",
                                           "artifact 固定引用不完整");
            }
            EngineResult prepared;
            try {
                const AlEvidenceHooks hooks = alEvidenceHooksFor(this);
                if (hooks.m_fnPrepare) {
                    prepared = hooks.m_fnPrepare(strProjectId, strPrepareKind, jsArtifact);
                } else {
                    prepared =
                        prepareActiveLearningEvidence(strProjectId, strPrepareKind, jsArtifact);
                }
            } catch (const std::exception &) {
                return activeLearningError(503, "evidence_unavailable",
                                           "证据解析暂时不可用");
            }
            if (prepared.m_nStatus != 200) {
                return prepared;
            }
            const Json jsRecord = objectField(prepared.m_jsBody, "record");
            if (jsRecord.empty()) {
                return activeLearningError(422, "invalid_evidence",
                                           "证据准备结果缺少 record");
            }
            const Json jsGuards = objectField(prepared.m_jsBody, "guards");
            if (jsGuards.empty()) {
                return activeLearningError(422, "invalid_evidence",
                                           "证据准备结果缺少 guards");
            }
            // 结果文件必须声明实际目标：不接受别的计划或别的版本的结果记录。
            if (strOperation == "plan-record" &&
                (stringField(jsRecord, "plan_id") != stringField(jsInput, "plan_id") ||
                 jsonUnsignedField(jsRecord, "plan_revision") !=
                     jsonUnsignedField(jsInput, "expected_revision"))) {
                return activeLearningError(
                    422, "invalid_evidence", "结果记录的 plan_id/plan_revision 与目标不一致",
                    {{"plan_id", stringField(jsInput, "plan_id")},
                     {"revision", jsonUnsignedField(jsInput, "expected_revision")}});
            }
            jsCommandInput["prepared"] = {{"record", jsRecord}, {"guards", jsGuards}};
            jsCommandInput["evidence_digest"] = evidenceDigest(jsRecord);
        }
    } else if (strOperation == "plan-confirm") {
        const std::string strPlanId = stringField(jsInput, "plan_id");
        uint64_t u64Expected = 0;
        if (!jsonUnsigned(jsInput.value("expected_revision", Json()), u64Expected) ||
            u64Expected == 0) {
            return activeLearningError(400, "invalid_request", "plan_id/expected_revision 无效");
        }
        const auto optState = readPlanState(*m_meta, strProjectId, strPlanId);
        if (!optState.has_value()) {
            return activeLearningError(404, "not_found", "计划不存在");
        }
        if (stringField(*optState, "status") != "draft" ||
            jsonUnsignedField(*optState, "current_revision") != u64Expected) {
            return activeLearningError(409, "version_conflict", "计划已变更，请重新读取");
        }
        const auto optPlan =
            readPlanRevision(*m_meta, strProjectId, strPlanId, u64Expected);
        if (!optPlan.has_value()) {
            return activeLearningError(404, "not_found", "计划版本不存在");
        }
        for (const Json &jsGroup : optPlan->value("groups", Json::array())) {
            if (jsonUnsignedField(jsGroup, "recollection_target") > 0) {
                bRecollectionConfirmCv49 = true;
                break;
            }
        }
        // 固定提案确认：先按不可变 plan 中的原预览请求在同一个 apply 边界重跑，
        // 摘要/绑定必须逐字段不变；之后才继续既有反馈/库存复核。
        if (bProposalConfirm) {
            const Json jsPlanProposalRef = objectField(*optPlan, "proposal_ref");
            const Json jsPlanProposalBinding = objectField(*optPlan, "proposal_binding");
            if (jsPlanProposalRef.empty() || jsPlanProposalBinding.empty()) {
                return activeLearningError(409, "invalid_state",
                                           "固定提案计划绑定不完整");
            }
            if (!workflowActorAllowed(strProjectId, strUserId, strSessionDigest,
                                      "training.deliver", i64Now)) {
                return activeLearningError(403, "forbidden",
                                           "确认固定提案需要训练交付权限");
            }
            const std::string strTask = stringField(jsPlanProposalBinding, "task_id");
            const std::string strScene = stringField(jsPlanProposalBinding, "scene_id");
            const std::string strRecommendationKind =
                stringField(jsPlanProposalBinding, "recommendation_kind").empty()
                    ? std::string("recollection")
                    : stringField(jsPlanProposalBinding, "recommendation_kind");
            uint64_t u64Target = jsonUnsignedField(jsPlanProposalBinding,
                                                   "recollection_target");
            uint64_t u64Quota = jsonUnsignedField(jsPlanProposalBinding,
                                                  "annotation_quota");
            if (!validOpaqueId(strTask) || !validOpaqueId(strScene) ||
                (strRecommendationKind != "recollection" &&
                 strRecommendationKind != "annotation") ||
                (strRecommendationKind == "recollection" && u64Target == 0) ||
                (strRecommendationKind == "annotation" &&
                 (u64Target != 0 || u64Quota == 0))) {
                return activeLearningError(409, "invalid_state",
                                           "固定提案计划缺少有效任务×场景目标");
            }
            if (!commandVersionAcceptedForSubmission(
                    strRecommendationKind == "annotation"
                        ? cmd::kActiveLearningAnnotationProposalCommandVersion
                        : cmd::kActiveLearningProposalCommandVersion)) {
                return activeLearningError(
                    503, "cluster_version_too_old",
                    strRecommendationKind == "annotation"
                        ? "待标注提案确认要求全部成员支持命令版本 43"
                        : "固定提案确认要求全部成员支持命令版本 41");
            }
            uint64_t u64Basis = 0;
            Json jsPreviewBody;
            Json jsGroup;
            if (const auto optFailure =
                    fnProposalPreview(jsPlanProposalRef, strTask, strScene, u64Basis,
                                      jsPreviewBody, jsGroup)) {
                return *optFailure;
            }
            const Json jsRecomputedBinding =
                proposalBindingFromGroup(jsPreviewBody, jsGroup, u64Target, u64Quota);
            if (canonicalJson(jsRecomputedBinding) !=
                canonicalJson(jsPlanProposalBinding)) {
                return activeLearningError(409, "evidence_changed",
                                           "固定提案在草稿生成后已变化，请重新预览");
            }
            jsCommandInput["proposal_binding"] = jsPlanProposalBinding;
            jsCommandInput["proposal_basis_index"] = u64Basis;
        }
        Json jsRechecks = Json::array();
        const std::string strInventoryId = stringField(*optPlan, "inventory_id");
        const auto optInventory = loadInventory(*m_meta, strProjectId, strInventoryId);
        const auto fnPrepareRecheck = [&](const std::string &strKind,
                                          const std::string &strIdentity,
                                          const Json &jsArtifact,
                                          const std::string &strExpectedDigest)
            -> std::optional<EngineResult> {
            EngineResult rechecked;
            try {
                const AlEvidenceHooks hooks = alEvidenceHooksFor(this);
                if (hooks.m_fnPrepare) {
                    rechecked = hooks.m_fnPrepare(strProjectId, strKind, jsArtifact);
                } else {
                    rechecked = prepareActiveLearningEvidence(strProjectId, strKind, jsArtifact);
                }
            } catch (const std::exception &) {
                return activeLearningError(409, "evidence_unavailable",
                                           "证据在确认前不可读取");
            }
            if (rechecked.m_nStatus != 200) {
                return activeLearningError(409, "evidence_unavailable",
                                           "证据在确认前不可读取");
            }
            const Json jsRecord = objectField(rechecked.m_jsBody, "record");
            if (jsRecord.empty()) {
                return activeLearningError(409, "evidence_unavailable",
                                           "证据在确认前不可读取");
            }
            const std::string strDigest = evidenceDigest(jsRecord);
            if (strDigest != strExpectedDigest) {
                return activeLearningError(409, "evidence_changed",
                                           "证据在草稿生成后已变化",
                                           {{"kind", strKind}, {"identity", strIdentity}});
            }
            jsRechecks.push_back({{"kind", strKind},
                                  {"identity", strIdentity},
                                  {"evidence_digest", strDigest}});
            return std::nullopt;
        };
        if (!optInventory.has_value()) {
            return activeLearningError(409, "evidence_unavailable", "库存不可读");
        }
        if (const auto optFailure =
                fnPrepareRecheck(kAlInventoryKind, strInventoryId,
                                 optInventory->m_jsRecord.value("artifact", Json()),
                                 optInventory->m_strEvidenceDigest)) {
            return *optFailure;
        }
        std::vector<FeedbackRef> vAllRefs;
        std::set<std::pair<std::string, uint64_t>> setRefs;
        const auto fnAddRef = [&](const FeedbackRef &ref) {
            if (setRefs.emplace(ref.m_strFeedbackId, ref.m_u64Revision).second) {
                vAllRefs.push_back(ref);
            }
        };
        for (const FeedbackRef &ref : feedbackRefsFromPlan(*optPlan)) fnAddRef(ref);
        for (const FeedbackRef &ref : compareRefsFromPlan(*optPlan)) fnAddRef(ref);
        for (const FeedbackRef &ref : vAllRefs) {
            const std::string strIdentity =
                ref.m_strFeedbackId + "|" + std::to_string(ref.m_u64Revision);
            const auto optFeedback = loadFeedback(*m_meta, strProjectId, ref.m_strFeedbackId,
                                                  ref.m_u64Revision);
            if (!optFeedback.has_value()) {
                return activeLearningError(409, "evidence_unavailable", "反馈报告不可读");
            }
            if (const auto optFailure =
                    fnPrepareRecheck(kAlFeedbackKind, strIdentity,
                                     optFeedback->m_jsRecord.value("artifact", Json()),
                                     optFeedback->m_strEvidenceDigest)) {
                return *optFailure;
            }
        }
        jsCommandInput["evidence_rechecks"] = std::move(jsRechecks);
    }
    const std::string strCreatedAt = nowRfc3339();
    std::string strCommandOp = cmd::kActiveLearningV1;
    uint64_t u64CommandVersion = cmd::kActiveLearningCommandVersion;
    if (bRecollectionCancel) {
        strCommandOp = cmd::kActiveLearningRecollectionCancelV1;
        u64CommandVersion = cmd::kRecollectionSettlementCommandVersion;
    } else if (bProposalWrite) {
        strCommandOp = strProposalAction == "annotation"
                           ? cmd::kActiveLearningAnnotationProposalV1
                           : cmd::kActiveLearningProposalV1;
        u64CommandVersion =
            strProposalAction == "annotation"
                ? cmd::kActiveLearningAnnotationProposalCommandVersion
                : cmd::kActiveLearningProposalCommandVersion;
    } else if (bRecheckWrite) {
        strCommandOp = cmd::kActiveLearningRecollectionRecheckV1;
        u64CommandVersion = cmd::kActiveLearningRecollectionRecheckCommandVersion;
    } else if (bTypedResultWrite) {
        strCommandOp = cmd::kActiveLearningTypedResultV1;
        u64CommandVersion = cmd::kActiveLearningTypedResultCommandVersion;
    }
    if (strOperation == "plan-confirm" && bRecollectionConfirmCv49 &&
        commandVersionAcceptedForSubmission(cmd::kRecollectionStrictCloseCommandVersion)) {
        u64CommandVersion = cmd::kRecollectionStrictCloseCommandVersion;
    }
    Json jsCmd = {{"op", strCommandOp},
                  {"cv", u64CommandVersion},
                  {"operation", strOperation},
                  {"project_id", strProjectId},
                  {"actor_id", strUserId},
                  {"session_digest", strSessionDigest},
                  {"permission", "data.manage"},
                  {"now_ms", i64Now},
                  {"created_at", strCreatedAt},
                  {"idempotency_tenant", strProjectId},
                  {"idempotency_key", strScopedKey},
                  {"idempotency_fingerprint", strFingerprint},
                  {"idempotency_status", nSuccessStatus},
                  {"idempotency_created_at_ms", i64Now},
                  {"input", jsCommandInput}};
    std::optional<std::string> optResult;
    try {
        optResult = commit(dumpJson(jsCmd));
    } catch (const std::exception &) {
        return activeLearningError(503, "database_unavailable",
                                   "操作尚未确认，请使用相同请求编号重试");
    }
    if (!optResult.has_value()) {
        return activeLearningError(503, "database_unavailable",
                                   "操作尚未确认，请使用相同请求编号重试");
    }
    try {
        const Json jsApplied = parseJsonStrict(*optResult, "active learning result");
        if (!jsonBoolField(jsApplied, "ok")) {
            const std::string strCode = stringField(jsApplied, "code").empty()
                ? std::string("invalid_state")
                : stringField(jsApplied, "code");
            Json jsDetails = jsApplied.value("response", Json::object());
            return activeLearningError(httpStatusForAlCode(strCode), strCode,
                                       stringField(jsApplied, "message").empty()
                                           ? std::string("操作失败")
                                           : stringField(jsApplied, "message"),
                                       std::move(jsDetails));
        }
        EngineResult result{nSuccessStatus, jsApplied.value("response", Json::object())};
        result.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
        return result;
    } catch (const std::exception &) {
        return activeLearningError(503, "database_unavailable", "操作结果不可确认，请重试");
    }
}

}  // namespace sp::engine
