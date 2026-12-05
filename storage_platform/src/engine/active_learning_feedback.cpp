/**
 * @file active_learning_feedback.cpp
 * @brief 主动学习验证反馈的纯内存只读观察实现。
 *
 * 约束：
 *   - 不访问文件/包/StorageEngine/Raft；只处理传入字节。
 *   - 解析前检查输入上限、UTF-8；解析回调在深度/节点超限时立即中止。
 *   - 重复键、非法 JSON、非法必需字段返回 malformed；可读但版本/角色不支持返回
 *     unsupported；独立测试保持 audit_only；显式缺证/空分组返回 pending。
 *   - 输出只投影允许字段；不复制 raw_metrics 中的任意未知字段，不聚合指标。
 */

#include "engine/active_learning_feedback.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "common/error.h"
#include "common/pathcheck.h"
#include "common/timeutil.h"

namespace sp::engine {
namespace {

using Json = nlohmann::json;

struct LimitExceeded final {};

struct ValidationFailure {
    const char *m_szStatus;
    const char *m_szReason;
};

[[noreturn]] void failMalformed(const char *szReason) {
    throw ValidationFailure{"malformed", szReason};
}

[[noreturn]] void failUnsupported(const char *szReason) {
    throw ValidationFailure{"unsupported", szReason};
}

[[noreturn]] void failLimit() { throw LimitExceeded{}; }

Json makeResult(std::string_view svStatus, std::string_view svReason, bool bAuditOnly) {
    Json jsResult;
    jsResult["inspection"] = {
        {"status", std::string(svStatus)},
        {"status_reason", svReason.empty() ? Json(nullptr) : Json(std::string(svReason))},
        {"plannable", false},
        {"plannable_reason", "inspection_only_no_registration"},
        {"audit_only", bAuditOnly},
    };
    jsResult["feedback"] = nullptr;
    jsResult["groups"] = Json::array();
    jsResult["gaps"] = Json::array();
    jsResult["exclusions"] = Json::array();
    jsResult["evidence"] = nullptr;
    jsResult["comparability"] = "not_evaluated";
    jsResult["authority"] = "not_verified";
    return jsResult;
}

bool isLowerHex(std::string_view svText, std::size_t nLength) {
    if (svText.size() != nLength) {
        return false;
    }
    return std::all_of(svText.begin(), svText.end(), [](char cChar) {
        return (cChar >= '0' && cChar <= '9') || (cChar >= 'a' && cChar <= 'f');
    });
}

bool isSha256(const std::string &strText) { return isLowerHex(strText, 64); }

bool isInteger(const Json &jsValue) {
    return jsValue.is_number_integer() || jsValue.is_number_unsigned();
}

bool isNonNegativeInteger(const Json &jsValue) {
    if (jsValue.is_number_unsigned()) {
        return true;
    }
    return jsValue.is_number_integer() && jsValue.get<std::int64_t>() >= 0;
}

std::uint64_t asUnsigned(const Json &jsValue) {
    if (jsValue.is_number_unsigned()) {
        return jsValue.get<std::uint64_t>();
    }
    return static_cast<std::uint64_t>(jsValue.get<std::int64_t>());
}

void checkStringLimit(const std::string &strValue) {
    if (strValue.size() > kActiveLearningFeedbackMaxStringBytes) {
        failLimit();
    }
}

std::string requireStringValue(const Json &jsValue, const char *szReason) {
    if (!jsValue.is_string()) {
        failMalformed(szReason);
    }
    const std::string strValue = jsValue.get<std::string>();
    checkStringLimit(strValue);
    return strValue;
}

std::string requireNonEmptyString(const Json &jsObject, const char *szKey, const char *szReason) {
    const auto iterField = jsObject.find(szKey);
    if (iterField == jsObject.end()) {
        failMalformed(szReason);
    }
    const std::string strValue = requireStringValue(*iterField, szReason);
    if (strValue.empty()) {
        failMalformed(szReason);
    }
    return strValue;
}

void checkBoundedJson(const Json &jsValue, std::size_t nDepth) {
    if (nDepth > kActiveLearningFeedbackMaxDepth) {
        failLimit();
    }
    if (jsValue.is_string()) {
        checkStringLimit(jsValue.get_ref<const std::string &>());
        return;
    }
    if (jsValue.is_array()) {
        for (const Json &jsItem : jsValue) {
            checkBoundedJson(jsItem, nDepth + 1);
        }
        return;
    }
    if (jsValue.is_object()) {
        for (auto iterItem = jsValue.begin(); iterItem != jsValue.end(); ++iterItem) {
            checkStringLimit(iterItem.key());
            checkBoundedJson(iterItem.value(), nDepth + 1);
        }
    }
}

struct ParseGuard {
    std::vector<std::set<std::string>> m_vecObjectKeys;
    std::size_t m_nNodes = 0;
};

auto makeParseGuard(ParseGuard &guard) {
    return [&guard](int nDepth, Json::parse_event_t eEvent, Json &jsParsed) {
        if (nDepth < 0 || static_cast<std::size_t>(nDepth) > kActiveLearningFeedbackMaxDepth) {
            failLimit();
        }
        const auto countNode = [&guard]() {
            if (++guard.m_nNodes > kActiveLearningFeedbackMaxNodes) {
                failLimit();
            }
        };
        switch (eEvent) {
            case Json::parse_event_t::object_start:
                countNode();
                guard.m_vecObjectKeys.emplace_back();
                break;
            case Json::parse_event_t::object_end:
                if (!guard.m_vecObjectKeys.empty()) {
                    guard.m_vecObjectKeys.pop_back();
                }
                break;
            case Json::parse_event_t::array_start:
                countNode();
                break;
            case Json::parse_event_t::value:
                countNode();
                break;
            case Json::parse_event_t::key:
                if (!guard.m_vecObjectKeys.empty()) {
                    const std::string strName = jsParsed.get<std::string>();
                    checkStringLimit(strName);
                    if (!guard.m_vecObjectKeys.back().insert(strName).second) {
                        failMalformed("json_invalid");
                    }
                }
                break;
            default:
                break;
        }
        return true;
    };
}

// 返回 true 表示该固定文件引用含完整 path + sha256（以及若出现的完整包 pin）。
// 缺失身份/摘要返回 false（由调用方升级为 pending）；非法类型/格式/矛盾直接 malformed。
bool validateRefFields(const Json &jsRef) {
    if (!jsRef.is_object()) {
        failMalformed("invalid_refs");
    }
    bool bHasPath = false;
    bool bPathNonEmpty = false;
    bool bHasDigest = false;
    bool bDigestValid = false;
    bool bHasPackageId = false;
    bool bHasVersion = false;
    bool bHasManifestDigest = false;
    bool bNestedComplete = true;

    for (auto iterField = jsRef.begin(); iterField != jsRef.end(); ++iterField) {
        const std::string &strKey = iterField.key();
        checkStringLimit(strKey);
        const Json &jsValue = iterField.value();
        if (strKey == "latest") {
            failMalformed("latest_not_allowed");
        } else if (strKey == "path") {
            bHasPath = true;
            const std::string strPath = requireStringValue(jsValue, "invalid_refs");
            bPathNonEmpty = !strPath.empty();
            if (bPathNonEmpty) {
                try {
                    sp::validateManifestPath(strPath);
                } catch (const sp::Error &) {
                    failMalformed("invalid_refs");
                }
            }
        } else if (strKey == "sha256") {
            bHasDigest = true;
            const std::string strHash = requireStringValue(jsValue, "invalid_refs");
            if (!isSha256(strHash)) {
                failMalformed("invalid_refs");
            }
            bDigestValid = true;
        } else if (strKey == "package_id") {
            bHasPackageId = true;
            const std::string strPackageId = requireStringValue(jsValue, "invalid_refs");
            if (!isLowerHex(strPackageId, 32)) {
                failMalformed("invalid_refs");
            }
        } else if (strKey == "version") {
            bHasVersion = true;
            if (!isNonNegativeInteger(jsValue) || asUnsigned(jsValue) == 0) {
                failMalformed("invalid_refs");
            }
        } else if (strKey == "manifest_digest") {
            bHasManifestDigest = true;
            const std::string strDigest = requireStringValue(jsValue, "invalid_refs");
            if (!isSha256(strDigest)) {
                failMalformed("invalid_refs");
            }
        } else if (strKey == "members_ref" || strKey == "attempts_ref" ||
                   strKey == "session_evidence_ref") {
            if (!validateRefFields(jsValue)) {
                bNestedComplete = false;
            }
        } else if (strKey == "locator") {
            if (!jsValue.is_object()) {
                failMalformed("invalid_refs");
            }
            checkBoundedJson(jsValue, 0);
        } else if (jsValue.is_string()) {
            checkStringLimit(jsValue.get_ref<const std::string &>());
        }
    }

    if (!bHasPath || !bPathNonEmpty || !bHasDigest || !bDigestValid) {
        return false;
    }
    const int nPinFields = static_cast<int>(bHasPackageId) + static_cast<int>(bHasVersion) +
                           static_cast<int>(bHasManifestDigest);
    if (nPinFields != 0 && nPinFields != 3) {
        return false;
    }
    return bNestedComplete;
}

bool validateRefArray(const Json &jsValue, const char *szReason) {
    if (!jsValue.is_array()) {
        failMalformed(szReason);
    }
    if (jsValue.size() > kActiveLearningFeedbackMaxRefsPerField) {
        failLimit();
    }
    bool bComplete = true;
    for (const Json &jsRef : jsValue) {
        if (!validateRefFields(jsRef)) {
            bComplete = false;
        }
    }
    return bComplete;
}

Json validateModelRef(const Json &jsModelRef) {
    if (!jsModelRef.is_object()) {
        failMalformed("invalid_model_ref");
    }
    const auto iterKind = jsModelRef.find("kind");
    if (iterKind == jsModelRef.end() || !iterKind->is_string()) {
        failMalformed("invalid_model_ref");
    }
    const std::string strKind = iterKind->get<std::string>();
    checkStringLimit(strKind);
    Json jsSummary;
    if (strKind == "native_checkpoint") {
        const std::string strRunId =
            requireNonEmptyString(jsModelRef, "run_id", "invalid_model_ref");
        const std::string strAttemptId =
            requireNonEmptyString(jsModelRef, "attempt_id", "invalid_model_ref");
        const auto iterStep = jsModelRef.find("step");
        if (iterStep == jsModelRef.end() || !isNonNegativeInteger(*iterStep)) {
            failMalformed("invalid_model_ref");
        }
        const std::string strHash =
            requireNonEmptyString(jsModelRef, "checkpoint_inventory_sha256", "invalid_model_ref");
        if (!isSha256(strHash)) {
            failMalformed("invalid_model_ref");
        }
        jsSummary = {
            {"kind", "native_checkpoint"},
            {"run_id", strRunId},
            {"attempt_id", strAttemptId},
            {"step", *iterStep},
            {"checkpoint_inventory_sha256", strHash},
            {"resolution", "not_checked"},
        };
        return jsSummary;
    }
    if (strKind == "release") {
        const std::string strReleaseId =
            requireNonEmptyString(jsModelRef, "release_id", "invalid_model_ref");
        const std::string strRelease =
            requireNonEmptyString(jsModelRef, "release_sha256", "invalid_model_ref");
        const std::string strInventory =
            requireNonEmptyString(jsModelRef, "model_inventory_sha256", "invalid_model_ref");
        if (!isSha256(strRelease) || !isSha256(strInventory)) {
            failMalformed("invalid_model_ref");
        }
        jsSummary = {
            {"kind", "release"},
            {"release_id", strReleaseId},
            {"release_sha256", strRelease},
            {"model_inventory_sha256", strInventory},
            {"resolution", "not_checked"},
        };
        return jsSummary;
    }
    failUnsupported("model_ref_kind_unsupported");
}

struct RefObjectCheck {
    bool m_bDeclared = false;
    bool m_bComplete = false;
};

RefObjectCheck inspectRefObject(const Json &jsEnvelope, const char *szKey) {
    const auto iterField = jsEnvelope.find(szKey);
    if (iterField == jsEnvelope.end() || iterField->is_null()) {
        return {};
    }
    if (!iterField->is_object()) {
        failMalformed("invalid_refs");
    }
    RefObjectCheck check;
    check.m_bDeclared = true;
    check.m_bComplete = validateRefFields(*iterField);
    return check;
}

// §5.2–3 data_ref 只校验固定引用形状与显式 split；不检查文件是否存在/真实。
bool validateDataRefShape(const Json &jsDataRef, const std::string &strSourceKind,
                          const std::string &strDatasetRole) {
    if (!jsDataRef.is_object()) {
        failMalformed("invalid_refs");
    }
    if (jsDataRef.contains("latest")) {
        failMalformed("latest_not_allowed");
    }

    bool bHasSplit = false;
    const auto iterSplit = jsDataRef.find("split");
    if (iterSplit != jsDataRef.end() && !iterSplit->is_null()) {
        const std::string strSplit = requireStringValue(*iterSplit, "invalid_split");
        if (strSplit == "val_test" || strSplit == "mixed" || strSplit == "val+test") {
            failMalformed("mixed_split");
        }
        if (strSplit != "val" && strSplit != "test") {
            failMalformed("invalid_split");
        }
        bHasSplit = true;
        // 显式 test cohort 只能来自 independent_test；validation/diagnostic 都不得
        // 通过改名把 test 结果当作常规验证/诊断反馈。
        if (strSplit == "test" && strDatasetRole != "independent_test") {
            failMalformed("split_role_conflict");
        }
        if (strDatasetRole == "independent_test" && strSplit == "val") {
            failMalformed("split_role_conflict");
        }
    }

    const auto checkNonEmptyString = [&](const char *szKey, bool &bPresent) -> bool {
        const auto iterField = jsDataRef.find(szKey);
        if (iterField == jsDataRef.end() || iterField->is_null()) {
            bPresent = false;
            return false;
        }
        bPresent = true;
        const std::string strValue = requireStringValue(*iterField, "invalid_refs");
        return !strValue.empty();
    };
    const auto checkHash = [&](const char *szKey, bool &bPresent) -> bool {
        const auto iterField = jsDataRef.find(szKey);
        if (iterField == jsDataRef.end() || iterField->is_null()) {
            bPresent = false;
            return false;
        }
        bPresent = true;
        const std::string strHash = requireStringValue(*iterField, "invalid_refs");
        if (!isSha256(strHash)) {
            failMalformed("invalid_refs");
        }
        return true;
    };
    const auto checkRef = [&](const char *szKey, bool &bPresent) -> bool {
        const auto iterField = jsDataRef.find(szKey);
        if (iterField == jsDataRef.end()) {
            bPresent = false;
            return false;
        }
        bPresent = true;
        if (iterField->is_null()) {
            return false;
        }
        if (!iterField->is_object()) {
            failMalformed("invalid_refs");
        }
        return validateRefFields(*iterField);
    };

    bool bSnapshotIdPresent = false;
    bool bSnapshotShaPresent = false;
    bool bSplitsShaPresent = false;
    bool bMembersPresent = false;
    bool bAttemptsPresent = false;
    bool bSessionEvidencePresent = false;
    const bool bSnapshotIdValid = checkNonEmptyString("snapshot_id", bSnapshotIdPresent);
    const bool bSnapshotShaValid = checkHash("snapshot_sha256", bSnapshotShaPresent);
    const bool bSplitsShaValid = checkHash("splits_sha256", bSplitsShaPresent);
    const bool bMembersComplete = checkRef("members_ref", bMembersPresent);
    const bool bAttemptsComplete = checkRef("attempts_ref", bAttemptsPresent);
    const bool bSessionEvidenceComplete =
        checkRef("session_evidence_ref", bSessionEvidencePresent);

    if (strSourceKind == "offline_validation") {
        return bMembersPresent && bMembersComplete && bSnapshotIdValid && bSnapshotShaValid &&
               bSplitsShaValid && bHasSplit;
    }
    if (strSourceKind == "robot_validation") {
        return bAttemptsPresent && bAttemptsComplete && bSessionEvidencePresent &&
               bSessionEvidenceComplete;
    }
    // online 反馈的全量尝试范围候选必须同时具备固定 attempts_ref 与会话证据
    // counterpart；只给 session 或只给 attempts 都只能是 pending。
    return bAttemptsPresent && bAttemptsComplete && bSessionEvidencePresent &&
           bSessionEvidenceComplete;
}

struct PendingFlags {
    bool m_bDeclaredGaps = false;
    bool m_bEmptyGroups = false;
    bool m_bMissingTaskScene = false;
    bool m_bMissingModelEvidenceRefs = false;
    bool m_bMissingEvidenceRef = false;
    bool m_bMissingCaseRefs = false;
    bool m_bMissingSourceReportRefs = false;
    bool m_bMissingSampleCounts = false;

    [[nodiscard]] bool any() const {
        return m_bDeclaredGaps || m_bEmptyGroups || m_bMissingTaskScene ||
               m_bMissingModelEvidenceRefs || m_bMissingEvidenceRef || m_bMissingCaseRefs ||
               m_bMissingSourceReportRefs || m_bMissingSampleCounts;
    }

    [[nodiscard]] const char *reason() const {
        if (m_bDeclaredGaps) {
            return "declared_gaps";
        }
        if (m_bEmptyGroups) {
            return "empty_groups";
        }
        if (m_bMissingTaskScene) {
            return "missing_task_or_scene";
        }
        if (m_bMissingModelEvidenceRefs) {
            return "missing_model_evidence_refs";
        }
        if (m_bMissingEvidenceRef) {
            return "missing_evidence_ref";
        }
        if (m_bMissingCaseRefs) {
            return "missing_case_refs";
        }
        if (m_bMissingSourceReportRefs) {
            return "missing_source_report_refs";
        }
        return "missing_sample_counts";
    }
};

Json projectMetric(const Json &jsMetric) {
    if (!jsMetric.is_object()) {
        failMalformed("invalid_metrics");
    }
    const std::string strName = requireNonEmptyString(jsMetric, "name", "invalid_metrics");
    const std::string strUnit = requireNonEmptyString(jsMetric, "unit", "invalid_metrics");
    const std::string strDirection =
        requireNonEmptyString(jsMetric, "direction", "invalid_metrics");
    const std::string strCountingUnit =
        requireNonEmptyString(jsMetric, "counting_unit", "invalid_metrics");
    if (strDirection != "lower_is_better" && strDirection != "higher_is_better") {
        failMalformed("invalid_metrics");
    }

    const auto iterValue = jsMetric.find("value");
    if (iterValue == jsMetric.end() ||
        !(iterValue->is_number_integer() || iterValue->is_number_unsigned() ||
          iterValue->is_number_float() || iterValue->is_null())) {
        failMalformed("invalid_metrics");
    }
    if (iterValue->is_number_float() &&
        !std::isfinite(iterValue->get<double>())) {
        failMalformed("invalid_metrics");
    }
    const bool bValueNull = iterValue->is_null();

    const auto readOperand = [&](const char *szKey, bool &bPresent) -> Json {
        const auto iterOperand = jsMetric.find(szKey);
        if (iterOperand == jsMetric.end()) {
            bPresent = false;
            return nullptr;
        }
        bPresent = true;
        if (iterOperand->is_null()) {
            return nullptr;
        }
        if (!isNonNegativeInteger(*iterOperand)) {
            failMalformed("invalid_metrics");
        }
        return *iterOperand;
    };
    bool bNumeratorPresent = false;
    bool bDenominatorPresent = false;
    const Json jsNumerator = readOperand("numerator", bNumeratorPresent);
    const Json jsDenominator = readOperand("denominator", bDenominatorPresent);
    const bool bRatio = strUnit == "ratio";
    if (bRatio && (!bNumeratorPresent || !bDenominatorPresent)) {
        failMalformed("invalid_metrics");
    }
    const bool bHasUnknownOperand = jsNumerator.is_null() || jsDenominator.is_null();
    if (bRatio) {
        if (!bValueNull && bHasUnknownOperand) {
            failMalformed("invalid_metrics");
        }
        if (!jsDenominator.is_null() && isNonNegativeInteger(jsDenominator) &&
            asUnsigned(jsDenominator) == 0 && !bValueNull) {
            failMalformed("invalid_metrics");
        }
    }

    Json jsProjected;
    jsProjected["name"] = strName;
    jsProjected["value"] = *iterValue;
    jsProjected["unit"] = strUnit;
    jsProjected["direction"] = strDirection;
    jsProjected["counting_unit"] = strCountingUnit;
    jsProjected["numerator"] = jsNumerator;
    jsProjected["denominator"] = jsDenominator;
    return jsProjected;
}

Json projectGroup(const Json &jsGroup, PendingFlags &pending, std::size_t &nCaseRefsTotal,
                  std::size_t &nSourceReportRefsTotal) {
    if (!jsGroup.is_object()) {
        failMalformed("invalid_envelope");
    }
    const auto iterTask = jsGroup.find("task_id");
    const auto iterScene = jsGroup.find("scene_id");
    Json jsTask = nullptr;
    Json jsScene = nullptr;
    if (iterTask == jsGroup.end() || iterTask->is_null()) {
        pending.m_bMissingTaskScene = true;
    } else {
        jsTask = requireStringValue(*iterTask, "invalid_envelope");
        if (jsTask.get<std::string>().empty()) {
            pending.m_bMissingTaskScene = true;
        }
    }
    if (iterScene == jsGroup.end() || iterScene->is_null()) {
        pending.m_bMissingTaskScene = true;
    } else {
        jsScene = requireStringValue(*iterScene, "invalid_envelope");
        if (jsScene.get<std::string>().empty()) {
            pending.m_bMissingTaskScene = true;
        }
    }

    const auto iterCounts = jsGroup.find("sample_counts");
    if (iterCounts == jsGroup.end() || iterCounts->is_null()) {
        failMalformed("invalid_counts");
    }
    if (!iterCounts->is_object()) {
        failMalformed("invalid_counts");
    }
    if (iterCounts->empty()) {
        pending.m_bMissingSampleCounts = true;
    }
    for (auto iterCount = iterCounts->begin(); iterCount != iterCounts->end(); ++iterCount) {
        checkStringLimit(iterCount.key());
        if (iterCount.value().is_null()) {
            continue;
        }
        if (!isNonNegativeInteger(iterCount.value())) {
            failMalformed("invalid_counts");
        }
    }

    const auto iterMetrics = jsGroup.find("metrics");
    if (iterMetrics == jsGroup.end() || !iterMetrics->is_array()) {
        failMalformed("invalid_metrics");
    }
    if (iterMetrics->size() > kActiveLearningFeedbackMaxMetricsPerGroup) {
        failLimit();
    }
    Json jsMetrics = Json::array();
    for (const Json &jsMetric : *iterMetrics) {
        jsMetrics.push_back(projectMetric(jsMetric));
    }

    Json jsSourceConclusion = nullptr;
    const auto iterConclusion = jsGroup.find("source_conclusion");
    if (iterConclusion != jsGroup.end() && !iterConclusion->is_null()) {
        jsSourceConclusion = requireStringValue(*iterConclusion, "invalid_envelope");
    }

    const auto iterCaseRefs = jsGroup.find("case_refs");
    if (iterCaseRefs == jsGroup.end() || !iterCaseRefs->is_array()) {
        failMalformed("invalid_refs");
    }
    const bool bCaseRefsComplete = validateRefArray(*iterCaseRefs, "invalid_refs");
    Json jsCaseGapReason = nullptr;
    const auto iterCaseGapReason = jsGroup.find("case_gap_reason");
    if (iterCaseGapReason != jsGroup.end() && !iterCaseGapReason->is_null()) {
        jsCaseGapReason = requireStringValue(*iterCaseGapReason, "invalid_refs");
    }
    if (iterCaseRefs->empty() &&
        (jsCaseGapReason.is_null() || jsCaseGapReason.get<std::string>().empty())) {
        pending.m_bMissingCaseRefs = true;
    } else if (!iterCaseRefs->empty() && !bCaseRefsComplete) {
        pending.m_bMissingEvidenceRef = true;
    }
    nCaseRefsTotal += iterCaseRefs->size();

    const auto iterSourceRefs = jsGroup.find("source_report_refs");
    if (iterSourceRefs == jsGroup.end() || !iterSourceRefs->is_array()) {
        failMalformed("invalid_refs");
    }
    const bool bSourceRefsComplete = validateRefArray(*iterSourceRefs, "invalid_refs");
    if (iterSourceRefs->empty()) {
        pending.m_bMissingSourceReportRefs = true;
    } else if (!bSourceRefsComplete) {
        pending.m_bMissingEvidenceRef = true;
    }
    nSourceReportRefsTotal += iterSourceRefs->size();

    Json jsProjected;
    jsProjected["task_id"] = jsTask;
    jsProjected["scene_id"] = jsScene;
    jsProjected["sample_counts"] = *iterCounts;
    jsProjected["raw_metrics"] = std::move(jsMetrics);
    jsProjected["source_conclusion"] = jsSourceConclusion;
    jsProjected["case_ref_count"] = iterCaseRefs->size();
    jsProjected["case_gap_reason"] = jsCaseGapReason;
    jsProjected["source_report_ref_count"] = iterSourceRefs->size();
    return jsProjected;
}

Json buildResult(const Json &jsEnvelope) {
    if (!jsEnvelope.is_object()) {
        failMalformed("invalid_envelope");
    }

    PendingFlags pending;

    const auto iterSchema = jsEnvelope.find("schema_version");
    if (iterSchema == jsEnvelope.end() || !isInteger(*iterSchema)) {
        failMalformed("invalid_envelope");
    }
    if (asUnsigned(*iterSchema) != 1) {
        failUnsupported("schema_version_unsupported");
    }

    const std::string strFeedbackId =
        requireNonEmptyString(jsEnvelope, "feedback_id", "invalid_envelope");
    const auto iterRevision = jsEnvelope.find("revision");
    if (iterRevision == jsEnvelope.end() || !isNonNegativeInteger(*iterRevision) ||
        asUnsigned(*iterRevision) == 0) {
        failMalformed("invalid_envelope");
    }
    const std::string strSourceKind =
        requireNonEmptyString(jsEnvelope, "source_kind", "invalid_envelope");
    const std::string strDatasetRole =
        requireNonEmptyString(jsEnvelope, "dataset_role", "invalid_envelope");
    if (strSourceKind != "offline_validation" && strSourceKind != "robot_validation" &&
        strSourceKind != "online_feedback") {
        failUnsupported("source_kind_unsupported");
    }
    if (strDatasetRole != "validation" && strDatasetRole != "diagnostic" &&
        strDatasetRole != "independent_test") {
        failUnsupported("dataset_role_unsupported");
    }

    const std::string strProducedBy =
        requireNonEmptyString(jsEnvelope, "produced_by", "invalid_envelope");
    const std::string strProducerVersion =
        requireNonEmptyString(jsEnvelope, "producer_version", "invalid_envelope");
    const std::string strProducedAt =
        requireNonEmptyString(jsEnvelope, "produced_at", "invalid_time");
    if (!sp::parseRfc3339(strProducedAt).has_value()) {
        failMalformed("invalid_time");
    }
    const std::string strEvaluationId =
        requireNonEmptyString(jsEnvelope, "evaluation_id", "invalid_envelope");

    const auto iterModelRef = jsEnvelope.find("model_ref");
    if (iterModelRef == jsEnvelope.end()) {
        failMalformed("invalid_envelope");
    }
    const Json jsModelRef = validateModelRef(*iterModelRef);

    const auto iterModelEvidenceRefs = jsEnvelope.find("model_evidence_refs");
    if (iterModelEvidenceRefs == jsEnvelope.end()) {
        failMalformed("invalid_refs");
    }
    const bool bModelEvidenceRefsComplete =
        validateRefArray(*iterModelEvidenceRefs, "invalid_refs");
    if (iterModelEvidenceRefs->empty()) {
        pending.m_bMissingModelEvidenceRefs = true;
    } else if (!bModelEvidenceRefsComplete) {
        pending.m_bMissingEvidenceRef = true;
    }

    bool bDataRefDeclared = false;
    bool bDataRefComplete = false;
    const auto iterDataRef = jsEnvelope.find("data_ref");
    if (iterDataRef != jsEnvelope.end() && !iterDataRef->is_null()) {
        if (!iterDataRef->is_object()) {
            failMalformed("invalid_refs");
        }
        bDataRefDeclared = true;
        bDataRefComplete = validateDataRefShape(*iterDataRef, strSourceKind, strDatasetRole);
    }
    const RefObjectCheck evaluationConfig =
        inspectRefObject(jsEnvelope, "evaluation_config_ref");
    const RefObjectCheck contextMapping = inspectRefObject(jsEnvelope, "context_mapping_ref");
    if (!bDataRefComplete || !evaluationConfig.m_bComplete || !contextMapping.m_bComplete) {
        pending.m_bMissingEvidenceRef = true;
    }

    const auto iterGroups = jsEnvelope.find("groups");
    if (iterGroups == jsEnvelope.end() || !iterGroups->is_array()) {
        failMalformed("invalid_envelope");
    }
    if (iterGroups->size() > kActiveLearningFeedbackMaxGroups) {
        failLimit();
    }
    if (iterGroups->empty()) {
        pending.m_bEmptyGroups = true;
    }

    const auto iterGaps = jsEnvelope.find("gaps");
    if (iterGaps == jsEnvelope.end() || !iterGaps->is_array()) {
        failMalformed("invalid_envelope");
    }
    if (iterGaps->size() > kActiveLearningFeedbackMaxRefsPerField) {
        failLimit();
    }
    checkBoundedJson(*iterGaps, 0);
    if (!iterGaps->empty()) {
        pending.m_bDeclaredGaps = true;
    }

    const auto iterExclusions = jsEnvelope.find("exclusions");
    if (iterExclusions == jsEnvelope.end() || !iterExclusions->is_array()) {
        failMalformed("invalid_envelope");
    }
    if (iterExclusions->size() > kActiveLearningFeedbackMaxRefsPerField) {
        failLimit();
    }
    checkBoundedJson(*iterExclusions, 0);

    std::size_t nCaseRefsTotal = 0;
    std::size_t nSourceReportRefsTotal = 0;
    Json jsGroups = Json::array();
    for (const Json &jsGroup : *iterGroups) {
        jsGroups.push_back(projectGroup(jsGroup, pending, nCaseRefsTotal, nSourceReportRefsTotal));
    }

    const bool bAuditOnly = strDatasetRole == "independent_test";
    Json jsResult;
    if (bAuditOnly) {
        jsResult = makeResult("audit_only", "dataset_role_independent_test", true);
    } else if (pending.any()) {
        jsResult = makeResult("pending", pending.reason(), false);
    } else {
        jsResult = makeResult("unverified", "", false);
    }

    jsResult["feedback"] = {
        {"schema_version", 1},
        {"feedback_id", strFeedbackId},
        {"revision", asUnsigned(*iterRevision)},
        {"source_kind", strSourceKind},
        {"dataset_role", strDatasetRole},
        {"produced_by", strProducedBy},
        {"producer_version", strProducerVersion},
        {"produced_at", strProducedAt},
        {"evaluation_id", strEvaluationId},
        {"model_ref", jsModelRef},
        {"group_count", iterGroups->size()},
        {"gap_count", iterGaps->size()},
        {"exclusion_count", iterExclusions->size()},
    };
    jsResult["groups"] = std::move(jsGroups);
    jsResult["gaps"] = *iterGaps;
    jsResult["exclusions"] = *iterExclusions;
    jsResult["evidence"] = {
        {"model_evidence_refs",
         {{"declared_count", iterModelEvidenceRefs->size()}, {"resolution", "not_checked"}}},
        {"data_ref", {{"declared", bDataRefDeclared}, {"resolution", "not_checked"}}},
        {"evaluation_config_ref",
         {{"declared", evaluationConfig.m_bDeclared}, {"resolution", "not_checked"}}},
        {"context_mapping_ref",
         {{"declared", contextMapping.m_bDeclared}, {"resolution", "not_checked"}}},
        {"case_refs", {{"declared_count", nCaseRefsTotal}, {"resolution", "not_checked"}}},
        {"source_report_refs",
         {{"declared_count", nSourceReportRefsTotal}, {"resolution", "not_checked"}}},
    };
    return jsResult;
}

}  // namespace

nlohmann::json inspectActiveLearningFeedback(std::string_view svBytes) {
    if (svBytes.size() > kActiveLearningFeedbackMaxBytes) {
        return makeResult("unsupported", "inspection_limit_exceeded", false);
    }
    // nlohmann 可能把尾部字面 NUL 当作 EOF；契约要求原文件中的字面 NUL 一律拒绝。
    // 合法的 JSON 转义 `\u0000` 不包含该字节，仍按正常 JSON 字符串处理。
    if (svBytes.find('\0') != std::string_view::npos) {
        return makeResult("malformed", "json_invalid", false);
    }
    if (!sp::isValidUtf8(svBytes)) {
        return makeResult("malformed", "json_invalid", false);
    }

    ParseGuard guard;
    Json jsEnvelope;
    try {
        jsEnvelope = Json::parse(svBytes.begin(), svBytes.end(), makeParseGuard(guard), false);
    } catch (const LimitExceeded &) {
        return makeResult("unsupported", "inspection_limit_exceeded", false);
    } catch (const ValidationFailure &failure) {
        return makeResult(failure.m_szStatus, failure.m_szReason, false);
    } catch (const std::exception &) {
        return makeResult("malformed", "json_invalid", false);
    }
    if (jsEnvelope.is_discarded()) {
        return makeResult("malformed", "json_invalid", false);
    }

    try {
        return buildResult(jsEnvelope);
    } catch (const LimitExceeded &) {
        return makeResult("unsupported", "inspection_limit_exceeded", false);
    } catch (const ValidationFailure &failure) {
        return makeResult(failure.m_szStatus, failure.m_szReason, false);
    }
}

}  // namespace sp::engine
