/**
 * @file recollection_rules.cpp
 * @brief 复采预览纯规则核心：只消费已归一化的固定证据/策略/库存投影，不做 I/O。
 */

#include "engine/recollection_rules.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "common/crypto.h"

namespace sp::engine {
namespace {

constexpr std::uint64_t kBps = kRecollectionRulesMaxBps;

// ---- JSON 读取：输入已由证据归一化层校验，这里只做必要的结构保护。 ----

const Json *fieldOf(const Json &jsObject, const char *szKey) {
    const auto iter = jsObject.find(szKey);
    return iter == jsObject.end() ? nullptr : &(*iter);
}

std::string stringOf(const Json &jsObject, const char *szKey) {
    const Json *pValue = fieldOf(jsObject, szKey);
    if (pValue == nullptr || !pValue->is_string()) return {};
    return pValue->get<std::string>();
}

bool boolOf(const Json &jsObject, const char *szKey, bool bDefault = false) {
    const Json *pValue = fieldOf(jsObject, szKey);
    return pValue != nullptr && pValue->is_boolean() ? pValue->get<bool>() : bDefault;
}

bool uintOf(const Json &jsObject, const char *szKey, std::uint64_t &u64Out) {
    const Json *pValue = fieldOf(jsObject, szKey);
    if (pValue == nullptr) return false;
    if (pValue->is_number_unsigned()) {
        u64Out = pValue->get<std::uint64_t>();
        return true;
    }
    if (pValue->is_number_integer() && pValue->get<std::int64_t>() >= 0) {
        u64Out = static_cast<std::uint64_t>(pValue->get<std::int64_t>());
        return true;
    }
    return false;
}

Json arrayOf(const Json &jsObject, const char *szKey) {
    const Json *pValue = fieldOf(jsObject, szKey);
    return pValue != nullptr && pValue->is_array() ? *pValue : Json::array();
}

Json objectOf(const Json &jsObject, const char *szKey) {
    const Json *pValue = fieldOf(jsObject, szKey);
    return pValue != nullptr && pValue->is_object() ? *pValue : Json::object();
}

/// 读取规范化 ID 数组；缺省返回 true（空集），类型不符返回 false。
bool readIds(const Json &jsObject, const char *szKey, std::set<std::string> &setOut,
             bool bRequired) {
    const Json *pValue = fieldOf(jsObject, szKey);
    if (pValue == nullptr || pValue->is_null()) return !bRequired;
    if (!pValue->is_array()) return false;
    for (const Json &jsItem : *pValue) {
        if (!jsItem.is_string() || jsItem.get<std::string>().empty()) return false;
        setOut.insert(jsItem.get<std::string>());
    }
    return true;
}

/// 库存候选是 episode 对象数组；只按稳定的 source_group_id 去重，并保留精确记录。
bool readSourceObjects(const Json &jsObject, const char *szKey, std::set<std::string> &setOut,
                       std::map<std::string, Json> &mapOut) {
    const Json *pValue = fieldOf(jsObject, szKey);
    if (pValue == nullptr || pValue->is_null()) return true;
    if (!pValue->is_array()) return false;
    for (const Json &jsItem : *pValue) {
        if (!jsItem.is_object()) return false;
        const std::string strSource = stringOf(jsItem, "source_group_id");
        if (strSource.empty()) return false;
        if (setOut.insert(strSource).second) mapOut.emplace(strSource, jsItem);
    }
    return true;
}

bool readJsonArray(const Json &jsObject, const char *szKey, std::vector<Json> &vecOut) {
    const Json *pValue = fieldOf(jsObject, szKey);
    if (pValue == nullptr || pValue->is_null()) return true;
    if (!pValue->is_array()) return false;
    vecOut.assign(pValue->begin(), pValue->end());
    return true;
}

bool readStringList(const Json &jsObject, const char *szKey, std::vector<std::string> &vecOut) {
    std::set<std::string> setValues;
    if (!readIds(jsObject, szKey, setValues, false)) return false;
    vecOut.assign(setValues.begin(), setValues.end());
    return true;
}

Json toJson(const std::set<std::string> &setValues) {
    Json jsOut = Json::array();
    for (const std::string &strValue : setValues) jsOut.push_back(strValue);
    return jsOut;
}

Json toJson(const std::vector<std::string> &vValues) {
    Json jsOut = Json::array();
    for (const std::string &strValue : vValues) jsOut.push_back(strValue);
    return jsOut;
}

std::uint64_t bps(std::uint64_t u64Numerator, std::uint64_t u64Denominator) {
    return u64Denominator == 0 ? 0 : (u64Numerator * kBps) / u64Denominator;
}

std::uint64_t gapAfter(std::uint64_t u64Target, std::uint64_t u64Coverage) {
    return u64Target > u64Coverage ? u64Target - u64Coverage : 0;
}

void addReason(std::vector<std::string> &vReasons, const std::string &strReason) {
    vReasons.push_back(strReason);
}

std::vector<std::string> sortedUnique(std::vector<std::string> vReasons) {
    std::sort(vReasons.begin(), vReasons.end());
    vReasons.erase(std::unique(vReasons.begin(), vReasons.end()), vReasons.end());
    return vReasons;
}

std::string lowerAscii(std::string strValue) {
    for (char &ch : strValue) {
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    }
    return strValue;
}

bool isRepairReason(const std::string &strReason) {
    static const std::set<std::string> s_setRepair = {
        "label_conflict",     "quality_conflict", "data_version_conflict",
        "action_semantic_conflict", "pipeline_anomaly", "training_anomaly",
        "evaluation_anomaly", "protected_batch_leak", "protected_source_leak",
        "protected_episode_leak", "snapshot_member_mismatch"};
    return s_setRepair.contains(strReason);
}

bool anyRepairReason(const std::vector<std::string> &vReasons) {
    for (const std::string &strReason : vReasons) {
        if (isRepairReason(lowerAscii(strReason))) return true;
    }
    return false;
}

// ---- 错误 ----

EngineResult errorResult(int nStatus, const std::string &strCode,
                         const std::string &strMessage) {
    EngineResult result{
        nStatus, {{"error", {{"code", strCode}, {"message", strMessage}}}}};
    result.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
    return result;
}

// ---- 解析后的输入 ----

struct EvidenceGroup {
    std::string m_strTaskId;
    std::string m_strSceneId;
    std::set<std::string> m_setExpectedSources;
    std::set<std::string> m_setValidSources;
    std::set<std::string> m_setFailedSources;
    std::set<std::string> m_setValidBatches;
    std::vector<Json> m_vecCases;
    std::vector<Json> m_vecConsumed;
    std::set<std::string> m_setConsumedSources;
    bool m_bSamplingIssues = false;
};

struct EvidenceInput {
    bool m_bComplete = false;
    std::vector<std::string> m_vecReasons;
    Json m_jsCheckpointRef = nullptr;
    Json m_jsEvaluationConfigRef = nullptr;
    Json m_jsEvidenceRefs = Json::array();
    Json m_jsEvaluation = Json::object();
    Json m_jsTraining = Json::object();
    std::vector<EvidenceGroup> m_vecGroups;
    std::set<std::string> m_setAllConsumedSources;
};

struct PolicyGroup {
    std::string m_strTaskId;
    std::string m_strSceneId;
    Json m_jsEvaluationConfigRef = Json::object();
    std::uint64_t m_u64MinValidSources = 0;
    std::uint64_t m_u64MinValidBatches = 0;
    std::uint64_t m_u64MinCoverageBps = 0;
    std::uint64_t m_u64WeakFailureBps = 0;
    std::uint64_t m_u64CoverageTarget = 0;
    std::uint64_t m_u64MaxNewQualified = 0;
    std::string m_strInstruction;
};

struct PolicyInput {
    std::vector<PolicyGroup> m_vecGroups;
};

struct InventoryGroup {
    std::string m_strTaskId;
    std::string m_strSceneId;
    std::string m_strStatus;
    std::set<std::string> m_setSelectedSources;
    std::set<std::string> m_setReuseSources;
    std::map<std::string, Json> m_mapSelectedCandidates;
    std::map<std::string, Json> m_mapReuseCandidates;
    std::set<std::string> m_setExcludedSources;
    bool m_bActiveRecollection = false;
};

// ---- 解析 ----

bool parseEvidence(const Json &jsEvidence, EvidenceInput &evidence, std::string &strError) {
    if (!jsEvidence.is_object()) {
        strError = "evidence 必须是对象";
        return false;
    }
    evidence.m_bComplete = boolOf(jsEvidence, "complete");
    if (!readStringList(jsEvidence, "reasons", evidence.m_vecReasons)) {
        strError = "evidence.reasons 必须是字符串数组";
        return false;
    }
    evidence.m_jsCheckpointRef = fieldOf(jsEvidence, "checkpoint_ref") != nullptr
                                     ? *fieldOf(jsEvidence, "checkpoint_ref")
                                     : Json(nullptr);
    evidence.m_jsEvaluationConfigRef = objectOf(jsEvidence, "evaluation_config_ref");
    evidence.m_jsEvidenceRefs = arrayOf(jsEvidence, "evidence_refs");
    evidence.m_jsEvaluation = objectOf(jsEvidence, "evaluation");
    evidence.m_jsTraining = objectOf(jsEvidence, "training");
    if (evidence.m_jsEvidenceRefs.size() > kRecollectionRulesMaxEvidenceRefs) {
        strError = "evidence.evidence_refs 超过上限";
        return false;
    }

    const Json *pGroups = fieldOf(jsEvidence, "groups");
    if (pGroups == nullptr || !pGroups->is_array() ||
        pGroups->size() > kRecollectionRulesMaxGroups) {
        strError = "evidence.groups 必须是受上限约束的数组";
        return false;
    }
    std::set<std::pair<std::string, std::string>> setSeen;
    for (const Json &jsGroup : *pGroups) {
        if (!jsGroup.is_object()) {
            strError = "evidence.groups 项必须是对象";
            return false;
        }
        EvidenceGroup group;
        group.m_strTaskId = stringOf(jsGroup, "task_id");
        group.m_strSceneId = stringOf(jsGroup, "scene_id");
        if (group.m_strTaskId.empty() || group.m_strSceneId.empty() ||
            !setSeen.emplace(group.m_strTaskId, group.m_strSceneId).second) {
            strError = "evidence.groups 任务/场景缺失或重复";
            return false;
        }
        if (!readIds(jsGroup, "expected_sources", group.m_setExpectedSources, true) ||
            !readIds(jsGroup, "valid_sources", group.m_setValidSources, true) ||
            !readIds(jsGroup, "failed_sources", group.m_setFailedSources, true) ||
            !readIds(jsGroup, "valid_batches", group.m_setValidBatches, true)) {
            strError = "evidence.groups 来源/批次字段必须是规范化 ID 数组";
            return false;
        }
        if (!readJsonArray(jsGroup, "cases", group.m_vecCases) ||
            !readJsonArray(jsGroup, "consumed", group.m_vecConsumed) ||
            group.m_vecCases.size() > kRecollectionRulesMaxCaseIds ||
            group.m_vecConsumed.size() > kRecollectionRulesMaxConsumed) {
            strError = "evidence.groups.cases/consumed 必须是受上限约束的数组";
            return false;
        }
        group.m_bSamplingIssues = boolOf(jsGroup, "sampling_issues");
        for (const Json &jsConsumed : group.m_vecConsumed) {
            const std::string strSource = stringOf(jsConsumed, "source_group_id");
            std::uint64_t u64Exposures = 0;
            if (!strSource.empty() && uintOf(jsConsumed, "sampling_exposures", u64Exposures) &&
                u64Exposures > 0) {
                group.m_setConsumedSources.insert(strSource);
                evidence.m_setAllConsumedSources.insert(strSource);
            }
        }
        evidence.m_vecGroups.push_back(std::move(group));
    }

    // 证据层可额外给出全局已消费来源；它用于 R 的全局排除，避免跨分组漏算。
    std::set<std::string> setGlobalConsumed;
    if (!readIds(jsEvidence, "consumed_source_group_ids", setGlobalConsumed, false)) {
        strError = "evidence.consumed_source_group_ids 必须是 ID 数组";
        return false;
    }
    evidence.m_setAllConsumedSources.insert(setGlobalConsumed.begin(),
                                            setGlobalConsumed.end());
    std::sort(evidence.m_jsEvidenceRefs.begin(), evidence.m_jsEvidenceRefs.end(),
              [](const Json &jsLeft, const Json &jsRight) {
                  return canonicalJson(jsLeft) < canonicalJson(jsRight);
              });
    return true;
}

bool parsePolicy(const Json &jsPolicy, PolicyInput &policy, std::string &strError) {
    if (!jsPolicy.is_object()) {
        strError = "policy 必须是对象";
        return false;
    }
    std::uint64_t u64Schema = 0;
    if (!uintOf(jsPolicy, "schema_version", u64Schema) ||
        u64Schema != kRecollectionRulesSchemaVersion) {
        strError = "policy.schema_version 不受支持";
        return false;
    }
    const Json *pGroups = fieldOf(jsPolicy, "groups");
    if (pGroups == nullptr || !pGroups->is_array() ||
        pGroups->size() > kRecollectionRulesMaxGroups) {
        strError = "policy.groups 必须是受上限约束的数组";
        return false;
    }
    std::set<std::pair<std::string, std::string>> setSeen;
    for (const Json &jsGroup : *pGroups) {
        if (!jsGroup.is_object()) {
            strError = "policy.groups 项必须是对象";
            return false;
        }
        PolicyGroup group;
        group.m_strTaskId = stringOf(jsGroup, "task_id");
        group.m_strSceneId = stringOf(jsGroup, "scene_id");
        group.m_strInstruction = stringOf(jsGroup, "instruction");
        group.m_jsEvaluationConfigRef = objectOf(jsGroup, "evaluation_config_ref");
        const bool bOk =
            !group.m_strTaskId.empty() && !group.m_strSceneId.empty() &&
            !group.m_strInstruction.empty() &&
            group.m_strInstruction.size() <= kRecollectionRulesMaxStringBytes &&
            !group.m_jsEvaluationConfigRef.empty() &&
            uintOf(jsGroup, "min_valid_sources", group.m_u64MinValidSources) &&
            uintOf(jsGroup, "min_valid_batches", group.m_u64MinValidBatches) &&
            uintOf(jsGroup, "min_conclusion_coverage_bps", group.m_u64MinCoverageBps) &&
            uintOf(jsGroup, "weak_failure_rate_bps", group.m_u64WeakFailureBps) &&
            uintOf(jsGroup, "training_coverage_target", group.m_u64CoverageTarget) &&
            uintOf(jsGroup, "max_new_qualified", group.m_u64MaxNewQualified);
        if (!bOk || group.m_u64MinCoverageBps > kBps || group.m_u64WeakFailureBps > kBps ||
            group.m_u64CoverageTarget > kRecollectionRulesMaxSources ||
            group.m_u64MaxNewQualified > kRecollectionRulesMaxSources ||
            !setSeen.emplace(group.m_strTaskId, group.m_strSceneId).second) {
            strError = "policy.groups 字段缺失、越界或任务/场景重复";
            return false;
        }
        policy.m_vecGroups.push_back(std::move(group));
    }
    return true;
}

bool parseInventory(const Json &jsInventory, std::vector<InventoryGroup> &vecGroups,
                    std::string &strError) {
    const Json *pGroups = nullptr;
    if (jsInventory.is_null() || (jsInventory.is_object() && jsInventory.empty())) return true;
    if (jsInventory.is_array()) {
        pGroups = &jsInventory;
    } else if (jsInventory.is_object()) {
        pGroups = fieldOf(jsInventory, "groups");
    }
    if (pGroups == nullptr || !pGroups->is_array() ||
        pGroups->size() > kRecollectionRulesMaxGroups) {
        strError = "inventory 必须是受上限约束的分组数组";
        return false;
    }
    std::set<std::pair<std::string, std::string>> setSeen;
    for (const Json &jsGroup : *pGroups) {
        if (!jsGroup.is_object()) {
            strError = "inventory.groups 项必须是对象";
            return false;
        }
        InventoryGroup group;
        group.m_strTaskId = stringOf(jsGroup, "task_id");
        group.m_strSceneId = stringOf(jsGroup, "scene_id");
        group.m_strStatus = stringOf(jsGroup, "status");
        group.m_bActiveRecollection = boolOf(jsGroup, "active_recollection");
        if (group.m_strTaskId.empty() || group.m_strSceneId.empty() ||
            !setSeen.emplace(group.m_strTaskId, group.m_strSceneId).second) {
            strError = "inventory.groups 任务/场景缺失或重复";
            return false;
        }
        if (!readSourceObjects(jsGroup, "selected", group.m_setSelectedSources,
                               group.m_mapSelectedCandidates) ||
            !readSourceObjects(jsGroup, "reuse_recommendations",
                               group.m_setReuseSources, group.m_mapReuseCandidates)) {
            strError = "inventory 候选必须是带 source_group_id 的 episode 数组";
            return false;
        }
        // buildPlanGroups 的 exclusion 项也带 source_group_id；只取可用的排除依据。
        const Json jsExclusions = arrayOf(jsGroup, "exclusions");
        for (const Json &jsItem : jsExclusions) {
            const std::string strReason = stringOf(jsItem, "reason");
            if (strReason == "duplicate_record" || strReason == "reuse_source_preferred" ||
                strReason == "reuse_source_deduplicated" ||
                strReason == "same_source_already_selected" || strReason == "quota_exhausted") {
                continue;
            }
            const std::string strSource = stringOf(jsItem, "source_group_id");
            if (!strSource.empty()) group.m_setExcludedSources.insert(strSource);
        }
        vecGroups.push_back(std::move(group));
    }
    return true;
}

// ---- 单组规则 ----

struct Outcome {
    std::string m_strDecision;
    std::vector<std::string> m_vecReasons;
    std::uint64_t m_u64C = 0;
    std::uint64_t m_u64R = 0;
    std::uint64_t m_u64P = 0;
    std::uint64_t m_u64Expected = 0;
    std::uint64_t m_u64Valid = 0;
    std::uint64_t m_u64Failed = 0;
    std::uint64_t m_u64Batches = 0;
    std::uint64_t m_u64FailureBps = 0;
    std::uint64_t m_u64CoverageBps = 0;
    std::uint64_t m_u64Gap = 0;
    std::uint64_t m_u64GapAfterReuse = 0;
    std::uint64_t m_u64Suggested = 0;
    std::uint64_t m_u64Remaining = 0;
    bool m_bWeak = false;
    std::set<std::string> m_setReuseSources;
    std::set<std::string> m_setPendingSources;
    std::vector<Json> m_vecReuseCandidates;
    std::vector<Json> m_vecPendingCandidates;
    std::set<std::string> m_setUsedConflicts;
    std::set<std::string> m_setExcludedConflicts;
};

Outcome evaluateGroup(const EvidenceGroup *pEvidence, const PolicyGroup *pPolicy,
                      const InventoryGroup *pInventory, const EvidenceInput &evidence,
                      const std::set<std::string> &setGlobalConsumed) {
    Outcome outcome;
    if (pEvidence == nullptr) {
        outcome.m_strDecision = "request_evidence";
        addReason(outcome.m_vecReasons, "evidence_group_missing");
        return outcome;
    }
    outcome.m_u64C = pEvidence->m_setConsumedSources.size();
    outcome.m_u64Expected = pEvidence->m_setExpectedSources.size();
    outcome.m_u64Valid = pEvidence->m_setValidSources.size();
    outcome.m_u64Failed = pEvidence->m_setFailedSources.size();
    outcome.m_u64Batches = pEvidence->m_setValidBatches.size();
    outcome.m_u64FailureBps = bps(outcome.m_u64Failed, outcome.m_u64Valid);
    outcome.m_u64CoverageBps = bps(outcome.m_u64Valid, outcome.m_u64Expected);

    if (pPolicy == nullptr) {
        outcome.m_strDecision = "request_evidence";
        addReason(outcome.m_vecReasons, "policy_group_missing");
        return outcome;
    }
    outcome.m_u64Gap = gapAfter(pPolicy->m_u64CoverageTarget, outcome.m_u64C);
    outcome.m_u64GapAfterReuse = outcome.m_u64Gap;
    if (!evidence.m_bComplete) {
        if (anyRepairReason(evidence.m_vecReasons)) {
            outcome.m_strDecision = "repair_or_diagnose";
            outcome.m_vecReasons = evidence.m_vecReasons;
        } else {
            outcome.m_strDecision = "request_evidence";
            addReason(outcome.m_vecReasons, "evidence_incomplete");
            outcome.m_vecReasons.insert(outcome.m_vecReasons.end(),
                                        evidence.m_vecReasons.begin(),
                                        evidence.m_vecReasons.end());
        }
        return outcome;
    }
    if (!evidence.m_vecReasons.empty()) {
        outcome.m_strDecision =
            anyRepairReason(evidence.m_vecReasons) ? "repair_or_diagnose"
                                                   : "request_evidence";
        outcome.m_vecReasons = evidence.m_vecReasons;
        return outcome;
    }
    if (canonicalJson(pPolicy->m_jsEvaluationConfigRef) !=
        canonicalJson(evidence.m_jsEvaluationConfigRef)) {
        outcome.m_strDecision = "request_evidence";
        addReason(outcome.m_vecReasons, "evaluation_config_mismatch");
        return outcome;
    }
    if (pEvidence->m_bSamplingIssues) {
        outcome.m_strDecision = "review_sampling";
        addReason(outcome.m_vecReasons, "sampling_issue");
        return outcome;
    }
    if (outcome.m_u64Failed > outcome.m_u64Valid ||
        outcome.m_u64Valid > outcome.m_u64Expected ||
        outcome.m_u64Batches > outcome.m_u64Valid) {
        outcome.m_strDecision = "request_evidence";
        addReason(outcome.m_vecReasons, "evidence_inconsistent");
        return outcome;
    }
    if (outcome.m_u64Expected == 0 || outcome.m_u64Valid == 0) {
        outcome.m_strDecision = "request_evidence";
        addReason(outcome.m_vecReasons, "empty_denominator");
        return outcome;
    }
    if (outcome.m_u64Valid < pPolicy->m_u64MinValidSources) {
        outcome.m_strDecision = "request_evidence";
        addReason(outcome.m_vecReasons, "insufficient_valid_sources");
        return outcome;
    }
    if (outcome.m_u64Batches < pPolicy->m_u64MinValidBatches) {
        outcome.m_strDecision = "request_evidence";
        addReason(outcome.m_vecReasons, "insufficient_valid_batches");
        return outcome;
    }
    if (outcome.m_u64Valid * kBps <
        pPolicy->m_u64MinCoverageBps * outcome.m_u64Expected) {
        outcome.m_strDecision = "request_evidence";
        addReason(outcome.m_vecReasons, "insufficient_conclusion_coverage");
        return outcome;
    }

    outcome.m_bWeak = outcome.m_u64Failed > 0 &&
                      outcome.m_u64Failed * kBps >=
                          pPolicy->m_u64WeakFailureBps * outcome.m_u64Valid;
    if (!outcome.m_bWeak) {
        outcome.m_strDecision = "observe";
        addReason(outcome.m_vecReasons, "not_weak");
        return outcome;
    }
    if (outcome.m_u64C >= pPolicy->m_u64CoverageTarget) {
        outcome.m_strDecision = "investigate";
        addReason(outcome.m_vecReasons, "coverage_target_met");
        return outcome;
    }
    if (pInventory == nullptr) {
        outcome.m_strDecision = "request_evidence";
        addReason(outcome.m_vecReasons, "inventory_missing");
        return outcome;
    }
    if (pInventory->m_strStatus != "complete") {
        outcome.m_strDecision = "request_evidence";
        addReason(outcome.m_vecReasons, "inventory_scope_incomplete");
        return outcome;
    }

    for (const std::string &strSource : pInventory->m_setReuseSources) {
        if (setGlobalConsumed.contains(strSource)) {
            outcome.m_setUsedConflicts.insert(strSource);
        } else if (pInventory->m_setExcludedSources.contains(strSource)) {
            outcome.m_setExcludedConflicts.insert(strSource);
        } else {
            outcome.m_setReuseSources.insert(strSource);
            const auto iter = pInventory->m_mapReuseCandidates.find(strSource);
            if (iter != pInventory->m_mapReuseCandidates.end()) {
                outcome.m_vecReuseCandidates.push_back(iter->second);
            }
        }
    }
    for (const std::string &strSource : pInventory->m_setSelectedSources) {
        if (setGlobalConsumed.contains(strSource)) {
            outcome.m_setUsedConflicts.insert(strSource);
        } else if (pInventory->m_setExcludedSources.contains(strSource)) {
            outcome.m_setExcludedConflicts.insert(strSource);
        } else if (!outcome.m_setReuseSources.contains(strSource)) {
            outcome.m_setPendingSources.insert(strSource);
            const auto iter = pInventory->m_mapSelectedCandidates.find(strSource);
            if (iter != pInventory->m_mapSelectedCandidates.end()) {
                outcome.m_vecPendingCandidates.push_back(iter->second);
            }
        }
    }
    outcome.m_u64R = outcome.m_setReuseSources.size();
    outcome.m_u64P = outcome.m_setPendingSources.size();
    outcome.m_u64GapAfterReuse = gapAfter(pPolicy->m_u64CoverageTarget,
                                          outcome.m_u64C + outcome.m_u64R);

    if (!outcome.m_setExcludedConflicts.empty()) {
        outcome.m_strDecision = "request_evidence";
        addReason(outcome.m_vecReasons, "inventory_candidate_conflict");
        return outcome;
    }
    if (outcome.m_u64GapAfterReuse == 0) {
        outcome.m_strDecision = "reuse_existing";
        addReason(outcome.m_vecReasons, "reuse_inventory_sufficient");
        return outcome;
    }
    if (outcome.m_u64P > 0) {
        outcome.m_strDecision = "annotate_existing";
        addReason(outcome.m_vecReasons, "pending_annotation_inventory");
        outcome.m_u64Remaining = outcome.m_u64GapAfterReuse;
        return outcome;
    }
    if (pInventory->m_bActiveRecollection) {
        outcome.m_strDecision = "active_recollection_pending";
        addReason(outcome.m_vecReasons, "active_recollection_commitment");
        outcome.m_u64Remaining = outcome.m_u64GapAfterReuse;
        return outcome;
    }
    if (pPolicy->m_u64MaxNewQualified == 0) {
        outcome.m_strDecision = "investigate";
        addReason(outcome.m_vecReasons, "collection_limit_zero");
        outcome.m_u64Remaining = outcome.m_u64GapAfterReuse;
        return outcome;
    }
    outcome.m_strDecision = "recollect_demo";
    outcome.m_u64Suggested =
        std::min(pPolicy->m_u64MaxNewQualified, outcome.m_u64GapAfterReuse);
    outcome.m_u64Remaining = outcome.m_u64GapAfterReuse - outcome.m_u64Suggested;
    addReason(outcome.m_vecReasons, "coverage_gap");
    addReason(outcome.m_vecReasons, "new_collection_required");
    return outcome;
}

// ---- 输出 ----

int decisionRank(const std::string &strDecision) {
    static const std::map<std::string, int> s_mapRank = {
        {"observe", 0},
        {"investigate", 1},
        {"annotate_existing", 2},
        {"reuse_existing", 3},
        {"recollect_demo", 4},
        {"review_sampling", 5},
        {"repair_or_diagnose", 6},
        {"request_evidence", 7},
        {"active_recollection_pending", 8},
    };
    const auto iter = s_mapRank.find(strDecision);
    return iter == s_mapRank.end() ? 0 : iter->second;
}

Json groupResult(const std::string &strTaskId, const std::string &strSceneId,
                 const EvidenceGroup *pEvidence, const PolicyGroup *pPolicy,
                 const InventoryGroup *pInventory, const Outcome &outcome,
                 const Json &jsCheckpointRef, const Json &jsEvaluationConfigRef,
                 const std::string &strInputDigest) {
    const std::uint64_t u64Target =
        pPolicy != nullptr ? pPolicy->m_u64CoverageTarget : 0;
    const std::uint64_t u64MaxNew =
        pPolicy != nullptr ? pPolicy->m_u64MaxNewQualified : 0;
    Json jsCounts = {
        {"expected_sources", outcome.m_u64Expected},
        {"valid_sources", outcome.m_u64Valid},
        {"failed_sources", outcome.m_u64Failed},
        {"valid_batches", outcome.m_u64Batches},
        {"failure_rate_bps", outcome.m_u64FailureBps},
        {"conclusion_coverage_bps", outcome.m_u64CoverageBps},
        {"consumed_sources", outcome.m_u64C},
        {"reusable_sources", outcome.m_u64R},
        {"pending_annotation_sources", outcome.m_u64P},
        {"training_coverage_target", u64Target},
        {"coverage_gap", outcome.m_u64Gap},
        {"coverage_gap_after_reuse", outcome.m_u64GapAfterReuse},
        {"max_new_qualified", u64MaxNew},
        {"suggested_new_qualified_count", outcome.m_u64Suggested},
        {"remaining_gap", outcome.m_u64Remaining},
    };
    Json jsCases = Json::array();
    Json jsConsumed = Json::array();
    if (pEvidence != nullptr) {
        jsCases = pEvidence->m_vecCases;
        std::sort(jsCases.begin(), jsCases.end(), [](const Json &jsLeft, const Json &jsRight) {
            return stringOf(jsLeft, "case_id") < stringOf(jsRight, "case_id");
        });
        jsConsumed = Json::array();
        for (const Json &jsItem : pEvidence->m_vecConsumed) {
            jsConsumed.push_back(jsItem);
        }
        std::sort(jsConsumed.begin(), jsConsumed.end(),
                  [](const Json &jsLeft, const Json &jsRight) {
                      return stringOf(jsLeft, "episode_id") <
                                 stringOf(jsRight, "episode_id") ||
                             (stringOf(jsLeft, "episode_id") ==
                                  stringOf(jsRight, "episode_id") &&
                              canonicalJson(jsLeft) < canonicalJson(jsRight));
                  });
    }
    Json jsReuse = Json::array();
    for (const Json &jsCandidate : outcome.m_vecReuseCandidates) {
        jsReuse.push_back(jsCandidate);
    }
    Json jsPending = Json::array();
    for (const Json &jsCandidate : outcome.m_vecPendingCandidates) {
        jsPending.push_back(jsCandidate);
    }

    Json jsGroup = {
        {"task_id", strTaskId},
        {"scene_id", strSceneId},
        {"decision", outcome.m_strDecision},
        {"reason_codes", toJson(sortedUnique(outcome.m_vecReasons))},
        {"weak", outcome.m_bWeak},
        {"can_generate_request",
         outcome.m_strDecision == "recollect_demo" && outcome.m_u64Suggested > 0},
        {"counts", std::move(jsCounts)},
        {"inventory",
         {{"status", pInventory != nullptr ? pInventory->m_strStatus : "missing"},
          {"active_recollection",
           pInventory != nullptr && pInventory->m_bActiveRecollection},
          {"reuse_recommendations", std::move(jsReuse)},
          {"pending_annotation_candidates", std::move(jsPending)},
          {"used_source_conflicts", toJson(outcome.m_setUsedConflicts)},
          {"excluded_source_conflicts", toJson(outcome.m_setExcludedConflicts)}}},
        {"cases", std::move(jsCases)},
        {"consumed", std::move(jsConsumed)},
        {"input_digest", strInputDigest},
        {"revision", 1},
        {"acquisition_spec", nullptr},
        {"acceptance_spec", nullptr},
    };
    if (outcome.m_strDecision == "recollect_demo" && outcome.m_u64Suggested > 0) {
        jsGroup["acquisition_spec"] = {
            {"task_id", strTaskId},
            {"scene_id", strSceneId},
            {"instruction", pPolicy != nullptr ? pPolicy->m_strInstruction : std::string()},
            {"suggested_new_qualified_count", outcome.m_u64Suggested},
            {"counting_unit", "new_qualified_success_teleop_episode"}};
        jsGroup["acceptance_spec"] = {
            {"task_id", strTaskId},
            {"scene_id", strSceneId},
            {"new_collection_batch", true},
            {"complete_success", true},
            {"pure_teleoperation", true},
            {"formal_annotation", true},
            {"quality_control", true},
            {"review", true},
            {"training_admission", true},
            {"source_group_isolation", true},
            {"counting_unit", "new_qualified_success_teleop_episode"}};
    }
    jsGroup["followup_evaluation"] = {
        {"checkpoint_ref", jsCheckpointRef},
        {"evaluation_config_ref", jsEvaluationConfigRef},
        {"same_protocol", true}};
    const std::string strDigest = sha256Hex(canonicalJson(jsGroup));
    jsGroup["proposal_digest"] = strDigest;
    jsGroup["proposal_id"] = "recollection-" + strDigest.substr(0, 32);
    return jsGroup;
}

}  // namespace

EngineResult buildRecollectionPreview(const Json &jsEvidence, const Json &jsPolicy,
                                      const Json &jsInventoryGroups, const Json &jsBasis) {
    if (!jsBasis.is_object() || stringOf(jsBasis, "project_id").empty()) {
        return errorResult(400, "invalid_request", "basis.project_id 必填");
    }

    EvidenceInput evidence;
    std::string strError;
    if (!parseEvidence(jsEvidence, evidence, strError)) {
        return errorResult(422, "invalid_evidence", strError);
    }
    PolicyInput policy;
    if (!parsePolicy(jsPolicy, policy, strError)) {
        return errorResult(422, "invalid_policy", strError);
    }
    std::vector<InventoryGroup> vecInventory;
    if (!parseInventory(jsInventoryGroups, vecInventory, strError)) {
        return errorResult(422, "invalid_artifact", strError);
    }

    Json jsStableBasis = jsBasis;
    for (const char *szTransient : {"request_id", "request_time", "requested_at",
                                    "call_time", "observed_at"}) {
        jsStableBasis.erase(szTransient);
    }
    const std::string strInputDigest = sha256Hex(canonicalJson(
        {{"algorithm", kRecollectionRulesAlgorithm},
         {"evidence", jsEvidence},
         {"policy", jsPolicy},
         {"inventory_groups", jsInventoryGroups},
         {"basis", jsStableBasis}}));
    const std::string strObservedStateDigest = sha256Hex(canonicalJson(
        {{"basis", jsStableBasis}, {"inventory_groups", jsInventoryGroups}}));

    std::map<std::pair<std::string, std::string>, const EvidenceGroup *> mapEvidence;
    for (const EvidenceGroup &group : evidence.m_vecGroups) {
        mapEvidence.emplace(std::make_pair(group.m_strTaskId, group.m_strSceneId), &group);
    }
    std::map<std::pair<std::string, std::string>, const PolicyGroup *> mapPolicy;
    for (const PolicyGroup &group : policy.m_vecGroups) {
        mapPolicy.emplace(std::make_pair(group.m_strTaskId, group.m_strSceneId), &group);
    }
    std::map<std::pair<std::string, std::string>, const InventoryGroup *> mapInventory;
    for (const InventoryGroup &group : vecInventory) {
        mapInventory.emplace(std::make_pair(group.m_strTaskId, group.m_strSceneId), &group);
    }

    std::set<std::pair<std::string, std::string>> setKeys;
    for (const auto &entry : mapEvidence) setKeys.insert(entry.first);
    for (const auto &entry : mapPolicy) setKeys.insert(entry.first);

    Json jsGroups = Json::array();
    std::vector<std::string> vecOverallReasons;
    std::string strOverallDecision = "observe";
    for (const std::pair<std::string, std::string> &key : setKeys) {
        const auto iterEvidence = mapEvidence.find(key);
        const auto iterPolicy = mapPolicy.find(key);
        const auto iterInventory = mapInventory.find(key);
        const Outcome outcome = evaluateGroup(
            iterEvidence == mapEvidence.end() ? nullptr : iterEvidence->second,
            iterPolicy == mapPolicy.end() ? nullptr : iterPolicy->second,
            iterInventory == mapInventory.end() ? nullptr : iterInventory->second,
            evidence, evidence.m_setAllConsumedSources);
        Json jsGroup = groupResult(
            key.first, key.second,
            iterEvidence == mapEvidence.end() ? nullptr : iterEvidence->second,
            iterPolicy == mapPolicy.end() ? nullptr : iterPolicy->second,
            iterInventory == mapInventory.end() ? nullptr : iterInventory->second, outcome,
            evidence.m_jsCheckpointRef, evidence.m_jsEvaluationConfigRef, strInputDigest);
        if (decisionRank(outcome.m_strDecision) > decisionRank(strOverallDecision)) {
            strOverallDecision = outcome.m_strDecision;
        }
        vecOverallReasons.insert(vecOverallReasons.end(), outcome.m_vecReasons.begin(),
                                 outcome.m_vecReasons.end());
        jsGroups.push_back(std::move(jsGroup));
    }

    Json jsResult = {
        {"schema_version", 1},
        {"algorithm", kRecollectionRulesAlgorithm},
        {"project_id", stringOf(jsBasis, "project_id")},
        {"input_digest", strInputDigest},
        {"observed_state_digest", strObservedStateDigest},
        {"evidence_status",
         {{"complete", evidence.m_bComplete},
          {"reasons", toJson(evidence.m_vecReasons)}}},
        {"evaluation", evidence.m_jsEvaluation},
        {"training", evidence.m_jsTraining},
        {"basis", jsStableBasis},
        {"checkpoint_ref", evidence.m_jsCheckpointRef},
        {"evaluation_config_ref", evidence.m_jsEvaluationConfigRef},
        {"evidence_refs", evidence.m_jsEvidenceRefs},
        {"decision", strOverallDecision},
        {"reason_codes", toJson(sortedUnique(std::move(vecOverallReasons)))},
        {"revision", 1},
        {"groups", std::move(jsGroups)},
    };
    const std::string strProposalDigest = sha256Hex(canonicalJson(jsResult));
    jsResult["proposal_digest"] = strProposalDigest;
    jsResult["proposal_id"] = "recollection-" + strProposalDigest.substr(0, 32);
    return EngineResult{200, std::move(jsResult)};
}

}  // namespace sp::engine
