#pragma once

/**
 * @file collection_attribution.h
 * @brief 采集任务归属纠正的纯规则判定（header-only）。
 *
 * 边界（与 `docs/collection-task-management-design.md` §2.2/§3.3 对齐）：
 *   - 只做**确定性判定**：不读 MetaState/RocksDB/Blob，不校验当前证据守卫，
 *     不读写权限、幂等、审计或计数器，也不提交任何 Raft 写。
 *   - 输入是调用方（CT core）已归一化的固定事实与固定任务/执行单视图。
 *     "read-state/auth/Blob current guard/atomic allocation" 仍由 CT core 负责，
 *     本模块不重新读取、不重新授权、不分配额度。
 *   - 不采信客户端自填的 actual/qualification/credit 数量。人工评审入口只接受
 *     hold / resolve / no_credit 三种决定以及固定引用，不接受实际事实覆盖。
 *   - 输出是可持久化的 decision event：reported 与 original 的任务/执行单引用、
 *     实际 facts、resolved 引用和可选 credit_task_ref 分列；helper 本身不改变任何
 *     计数或合格结论。
 *   - `evaluateCollectionAttribution` 保持"reported 引用必须可用且匹配"的严格路径；
 *     receipt 引用错误/缺失的纠正走独立的 `evaluateVerifiedReceiptAttribution`，
 *     用已核验实际身份与 support pin 建立绑定，不把普通评估放宽为猜测。
 *
 * 同任务跨版本仅在以下条件**全部**成立时才可能等效：
 *   - 同一 `collection_task_id`、同一项目；
 *   - 不可变 `task_id`/`scene_id`/`instruction` 精确一致；
 *   - 显式上下文依据、验收依据与不可变范围摘要一致；
 *   - AL/source/group 固定 pin 一致；
 *   - 差异只落在 target/管理字段（`target_count`/`priority_order`/`owner_id`）；
 *   - 当前修订声明了已知的显式等效依据。
 * 任何字段缺失都不算自动等效；跨任务、来源不一致或未知依据一律失败关闭。
 *
 * 时间口径：
 *   - reported 任务确认时间与 reported 真实执行单创建时间是实际采集准入下界，
 *     实际开始不得早于它们；
 *   - resolved 真实执行单仍严格按自身创建时间准入，不能追溯签发/绑定新执行单；
 *   - resolved/credit 目标修订的 `confirmed_at` 是**后续归属资格时间**，不是实际
 *     开始下界。r1 实际采集可以发生在等价 r2 激活之前；只要求目标确认时间自身合法，
 *     且调用方提供的可信决定时间（`CollectionAttributionContext::m_strDecisionAt`）
 *     不早于该目标确认时间。若未提供决定时间，由 CT core 在 apply 前保证同一前置条件。
 *
 * 缺失 reported 引用的回执不在本 API 内：本 helper 要求 reported task/order ref 已存在
 * 且与不可变视图一致。CT core 必须把缺失/不可用/错误引用留在 pending_reference 或人工
 * 核对，不能由本 helper 虚构 original facts，也不能用 hold 绕过该前置条件。
 *
 * 本模块是独立纯契约，不接入 `engine_collection_tasks.cpp` 的写路径。
 */

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "common/jsonutil.h"
#include "common/timeutil.h"

namespace sp::engine {

/// 人工评审的三种稳定决定。
inline constexpr char kCollectionAttributionDecisionHold[] = "hold";
inline constexpr char kCollectionAttributionDecisionResolve[] = "resolve";
inline constexpr char kCollectionAttributionDecisionNoCredit[] = "no_credit";

/// 跨版本等效的已知显式依据。只接受该固定码，不接受自由文本猜测。
inline constexpr char kCollectionAttributionBasisManagementOnly[] =
    "management_only_scope_preserved";

/// 等效分类。
inline constexpr char kCollectionAttributionEquivalenceExact[] = "exact_ref";
inline constexpr char kCollectionAttributionEquivalenceTargetOnly[] =
    "target_only_management_change";

/// 结果稳定码。调用方可据此做持久化/日志，不依赖文案。
inline constexpr char kCollectionAttributionCodeAccepted[] = "accepted";
inline constexpr char kCollectionAttributionCodeInvalidReview[] = "invalid_review";
inline constexpr char kCollectionAttributionCodeInvalidReviewField[] =
    "invalid_review_field";
inline constexpr char kCollectionAttributionCodeClientSuppliedDerived[] =
    "client_supplied_derived_fields";
inline constexpr char kCollectionAttributionCodeInvalidTaskRef[] = "invalid_task_ref";
inline constexpr char kCollectionAttributionCodeInvalidOrderRef[] = "invalid_order_ref";
inline constexpr char kCollectionAttributionCodeInvalidArtifactRef[] =
    "invalid_artifact_ref";
inline constexpr char kCollectionAttributionCodeInvalidScope[] = "invalid_scope";
inline constexpr char kCollectionAttributionCodeInvalidOrder[] = "invalid_order";
inline constexpr char kCollectionAttributionCodeInvalidActual[] = "invalid_actual_facts";
inline constexpr char kCollectionAttributionCodeInvalidOriginal[] =
    "invalid_original_attribution";
inline constexpr char kCollectionAttributionCodeReportedTaskMismatch[] =
    "reported_task_mismatch";
inline constexpr char kCollectionAttributionCodeReportedOrderMismatch[] =
    "reported_order_mismatch";
inline constexpr char kCollectionAttributionCodeOrderTaskMismatch[] =
    "order_task_binding_mismatch";
inline constexpr char kCollectionAttributionCodeActualScopeMismatch[] =
    "actual_scope_mismatch";
inline constexpr char kCollectionAttributionCodeOperatorMismatch[] =
    "operator_identity_mismatch";
inline constexpr char kCollectionAttributionCodeRobotMismatch[] =
    "robot_identity_mismatch";
inline constexpr char kCollectionAttributionCodeInvalidTime[] = "invalid_time";
inline constexpr char kCollectionAttributionCodeStartBeforeTask[] =
    "actual_start_before_task_confirmation";
inline constexpr char kCollectionAttributionCodeStartBeforeOrder[] =
    "actual_start_before_order";
inline constexpr char kCollectionAttributionCodeDecisionBeforeTarget[] =
    "decision_before_target_confirmation";
inline constexpr char kCollectionAttributionCodeResolveMissingOrder[] =
    "resolve_missing_order_ref";
inline constexpr char kCollectionAttributionCodeVerifiedActualMissing[] =
    "verified_actual_missing";
inline constexpr char kCollectionAttributionCodeSupportPinMissing[] = "support_pin_missing";
inline constexpr char kCollectionAttributionCodeInvalidSupportPin[] = "invalid_support_pin";
inline constexpr char kCollectionAttributionCodeAuthenticatedScopeMismatch[] =
    "authenticated_scope_mismatch";
inline constexpr char kCollectionAttributionCodeNoCreditHasResolution[] =
    "no_credit_has_resolution";
inline constexpr char kCollectionAttributionCodeResolvedUnavailable[] =
    "resolved_ref_unavailable";
inline constexpr char kCollectionAttributionCodeCreditUnavailable[] =
    "credit_ref_unavailable";
inline constexpr char kCollectionAttributionCodeCrossTask[] =
    "cross_task_attribution_rejected";
inline constexpr char kCollectionAttributionCodeScopeNotEquivalent[] =
    "scope_not_equivalent";
inline constexpr char kCollectionAttributionCodeScopeTaskMismatch[] = "scope_task_mismatch";
inline constexpr char kCollectionAttributionCodeScopeSceneMismatch[] =
    "scope_scene_mismatch";
inline constexpr char kCollectionAttributionCodeScopeInstructionMismatch[] =
    "scope_instruction_mismatch";
inline constexpr char kCollectionAttributionCodeScopeContextMismatch[] =
    "scope_context_mismatch";
inline constexpr char kCollectionAttributionCodeScopeAcceptanceMismatch[] =
    "scope_acceptance_mismatch";
inline constexpr char kCollectionAttributionCodeScopeRequirementMismatch[] =
    "scope_requirement_mismatch";
inline constexpr char kCollectionAttributionCodeScopeProjectMismatch[] =
    "scope_project_mismatch";
inline constexpr char kCollectionAttributionCodeSourcePinMissing[] = "source_pin_missing";
inline constexpr char kCollectionAttributionCodeSourcePinMismatch[] = "source_pin_mismatch";
inline constexpr char kCollectionAttributionCodeBasisMissing[] = "equivalence_basis_missing";
inline constexpr char kCollectionAttributionCodeBasisUnknown[] = "equivalence_basis_unknown";
inline constexpr char kCollectionAttributionCodeCreditMismatch[] = "credit_task_mismatch";
inline constexpr char kCollectionAttributionCodeHoldHasResolution[] =
    "hold_has_resolution";
inline constexpr char kCollectionAttributionCodeNoCreditHasCredit[] =
    "no_credit_has_credit";
inline constexpr char kCollectionAttributionCodeResolveMissingRef[] = "resolve_missing_ref";
inline constexpr char kCollectionAttributionCodeResolvedOrderWithoutTask[] =
    "resolved_order_without_task";
inline constexpr char kCollectionAttributionCodeScopeRefConflict[] = "scope_ref_conflict";

/// 采集任务固定引用 `{collection_task_id, revision, sha256}`。
struct CollectionTaskFixedRef {
    std::string m_strCollectionTaskId;
    std::uint64_t m_u64Revision = 0;
    std::string m_strSha256;

    bool operator==(const CollectionTaskFixedRef &) const = default;
};

/// 执行单固定引用 `{execution_order_id, revision, sha256}`。
struct CollectionOrderFixedRef {
    std::string m_strExecutionOrderId;
    std::uint64_t m_u64Revision = 0;
    std::string m_strSha256;

    bool operator==(const CollectionOrderFixedRef &) const = default;
};

/// 固定包内文件引用；字段集合与既有 artifact 形状一致。
struct CollectionArtifactFixedRef {
    std::string m_strPackageId;
    std::uint64_t m_u64Version = 0;
    std::string m_strManifestDigest;
    std::string m_strPath;
    std::string m_strSha256;

    bool operator==(const CollectionArtifactFixedRef &) const = default;
};

/// 任务修订中参与归属判定的不可变字段。
struct CollectionTaskAttributionScope {
    CollectionTaskFixedRef m_ref;
    std::string m_strProjectId;
    std::string m_strTaskId;
    std::string m_strSceneId;
    std::string m_strInstruction;
    /// 显式上下文依据（固定引用或摘要）；跨版本必须非空且一致。
    std::string m_strContextBasis;
    /// 显式验收依据（固定码或摘要）；跨版本必须非空且一致。
    std::string m_strAcceptanceBasis;
    /// 非管理字段的不可变范围摘要；跨版本必须非空且一致。
    std::string m_strRequirementScopeSha256;
    /// manual / active_learning。
    std::string m_strSourceKind;
    std::string m_strPlanId;
    std::uint64_t m_u64PlanRevision = 0;
    std::string m_strPlanSha256;
    std::string m_strGroupTaskId;
    std::string m_strGroupSceneId;
    /// 管理字段：跨版本差异只允许发生在这里。
    std::uint64_t m_u64TargetCount = 0;
    std::uint64_t m_u64PriorityOrder = 0;
    std::string m_strOwnerId;
    std::string m_strConfirmedAt;
    /// 当前修订显式声明的跨版本等效依据；只有已知固定码才可能等效。
    std::string m_strEquivalenceBasis;

    bool operator==(const CollectionTaskAttributionScope &) const = default;
};

/// 执行单的固定归属视图；机器人/操作员是实际执行身份。
struct CollectionOrderAttributionScope {
    CollectionOrderFixedRef m_ref;
    std::string m_strProjectId;
    CollectionTaskFixedRef m_taskRef;
    std::string m_strOperatorId;
    std::string m_strRobotId;
    std::string m_strCreatedAt;

    bool operator==(const CollectionOrderAttributionScope &) const = default;
};

/// 已归一化的实际尝试事实。调用方负责保证它们来自可信证据，而非客户端自填。
struct CollectionAttributionActualFacts {
    std::string m_strEpisodeId;
    std::string m_strSourceGroupId;
    CollectionArtifactFixedRef m_artifact;
    std::string m_strTaskId;
    std::string m_strSceneId;
    std::string m_strInstruction;
    std::string m_strOperatorId;
    std::string m_strRobotId;
    std::string m_strStartedAt;
};

/// 原始报告与既有归属。`original` 仅用于事件留痕，不覆盖 reported 事实。
struct CollectionAttributionFacts {
    CollectionTaskFixedRef m_reportedTaskRef;
    CollectionOrderFixedRef m_reportedOrderRef;
    CollectionAttributionActualFacts m_actual;
    bool m_bOriginalAttributionPresent = false;
    CollectionTaskFixedRef m_originalTaskRef;
    CollectionOrderFixedRef m_originalOrderRef;
};

/// 人工评审决定。
enum class CollectionAttributionDecision {
    kHold = 0,
    kResolve,
    kNoCredit,
};

struct CollectionAttributionReview {
    CollectionAttributionDecision m_eDecision = CollectionAttributionDecision::kHold;
    std::string m_strReason;
    std::optional<CollectionTaskFixedRef> m_optResolvedTaskRef;
    std::optional<CollectionOrderFixedRef> m_optResolvedOrderRef;
    std::optional<CollectionTaskFixedRef> m_optCreditTaskRef;
};

/// 纯判定所需的只读视图；reported 记录与候选修订/执行单都在这里给出。
struct CollectionAttributionContext {
    CollectionAttributionFacts m_facts;
    CollectionTaskAttributionScope m_reportedTask;
    CollectionOrderAttributionScope m_reportedOrder;
    std::vector<CollectionTaskAttributionScope> m_vTaskScopes;
    std::vector<CollectionOrderAttributionScope> m_vOrderScopes;
    /// 可选、可信的平台决定时间（RFC 3339）。为空时本 helper 不推断决定时间，
    /// CT core 必须在 apply 前保证决定时间不早于跨版本目标确认。
    std::string m_strDecisionAt;
};

/**
 * @brief 服务端已核验的支撑 pin。
 *
 * pin 把固定 Episode provenance/QA 证据身份与一个真实任务版本、真实执行单绑定。
 * 上游必须核验 `m_strEvidenceSha256` 对应的证据字节；本 helper 只校验 pin 的形状、
 * 与 verified actual 的 episode/source 一致，以及与 resolved task/order 精确一致。
 */
struct CollectionAttributionSupportPin {
    std::string m_strEpisodeId;
    std::string m_strSourceGroupId;
    CollectionTaskFixedRef m_taskRef;
    CollectionOrderFixedRef m_orderRef;
    std::string m_strEvidenceSha256;
    std::string m_strVerifiedAt;

    bool operator==(const CollectionAttributionSupportPin &) const = default;
};

/**
 * @brief 独立于 receipt reported 引用的已核验回执纠正上下文。
 *
 * `m_jsOriginalReported` 只作为不可变审计载荷原样带入事件，可为 null、缺失或与真实
 * 绑定不符；本 helper 不解析它、不用它做任务/项目/人员/设备判断。
 * `m_optVerifiedActual` 必须由上游从固定 Episode provenance 或 QA 证据归一化；
 * `m_vSupportPins` 必须由服务端核验后提供。认证项目/任务来自调用方上下文，不能取
 * receipt 自报元数据。
 */
struct CollectionVerifiedReceiptContext {
    Json m_jsOriginalReported = Json(nullptr);
    std::string m_strAuthenticatedProjectId;
    std::string m_strAuthenticatedCollectionTaskId;
    std::optional<CollectionAttributionActualFacts> m_optVerifiedActual;
    std::vector<CollectionTaskAttributionScope> m_vTaskScopes;
    std::vector<CollectionOrderAttributionScope> m_vOrderScopes;
    std::vector<CollectionAttributionSupportPin> m_vSupportPins;
    /// 可选、可信平台决定时间；为空时 apply 前置条件由 CT core 保证。
    std::string m_strDecisionAt;
};

/// 规则结果分类；拒绝一律按 hold 处理，且不生成可持久化事件。
enum class CollectionAttributionRule {
    kAcceptedHold = 0,
    kAcceptedResolve,
    kAcceptedNoCredit,
    kRejectedHold,
};

struct CollectionAttributionResult {
    CollectionAttributionRule m_eRule = CollectionAttributionRule::kRejectedHold;
    std::string m_strCode;
    std::string m_strMessage;
    Json m_jsDecisionEvent = Json::object();

    bool accepted() const {
        return m_eRule != CollectionAttributionRule::kRejectedHold;
    }

    CollectionAttributionDecision decision() const {
        switch (m_eRule) {
            case CollectionAttributionRule::kAcceptedResolve:
                return CollectionAttributionDecision::kResolve;
            case CollectionAttributionRule::kAcceptedNoCredit:
                return CollectionAttributionDecision::kNoCredit;
            case CollectionAttributionRule::kAcceptedHold:
            case CollectionAttributionRule::kRejectedHold:
                break;
        }
        return CollectionAttributionDecision::kHold;
    }
};

/// 跨版本范围比较结果。
struct CollectionScopeEquivalence {
    bool m_bEquivalent = false;
    std::string m_strKind;
    std::string m_strCode;
    std::string m_strMessage;
    std::vector<std::string> m_vDifferingFields;
};

/// 关闭 JSON 评审入口的解析结果。
struct CollectionAttributionReviewParse {
    bool m_bOk = false;
    std::string m_strCode;
    std::string m_strMessage;
    CollectionAttributionReview m_review;
};

namespace detail {

inline bool isLowerHex(std::string_view vText, std::size_t nLength) {
    if (vText.size() != nLength) return false;
    for (char chValue : vText) {
        const bool bDigit = chValue >= '0' && chValue <= '9';
        const bool bLower = chValue >= 'a' && chValue <= 'f';
        if (!bDigit && !bLower) return false;
    }
    return true;
}

inline bool isSha256(std::string_view vText) { return isLowerHex(vText, 64); }
inline bool isCollectionTaskId(std::string_view vText) { return isLowerHex(vText, 32); }

inline bool isBoundedText(const std::string &strValue, std::size_t nMaxBytes,
                          bool bAllowSlash) {
    if (strValue.empty() || strValue.size() > nMaxBytes) return false;
    for (unsigned char byValue : strValue) {
        if (byValue < 0x20 || byValue == 0x7F) return false;
        if (!bAllowSlash && byValue == '/') return false;
    }
    return true;
}

inline bool isPositiveJsonInteger(const Json &jsValue, std::uint64_t &u64Out) {
    if (jsValue.is_number_unsigned()) {
        u64Out = jsValue.get<std::uint64_t>();
        return u64Out > 0;
    }
    if (jsValue.is_number_integer()) {
        const std::int64_t i64Value = jsValue.get<std::int64_t>();
        if (i64Value <= 0) return false;
        u64Out = static_cast<std::uint64_t>(i64Value);
        return true;
    }
    return false;
}

inline bool jsonString(const Json &jsObject, const char *szKey, std::string &strOut) {
    const auto iter = jsObject.find(szKey);
    if (iter == jsObject.end() || !iter->is_string()) return false;
    strOut = iter->get<std::string>();
    return true;
}

inline bool exactKeys(const Json &jsObject, std::string_view vKeyA, std::string_view vKeyB,
                      std::string_view vKeyC) {
    if (!jsObject.is_object() || jsObject.size() != 3) return false;
    for (const auto &item : jsObject.items()) {
        const std::string_view vKey = item.key();
        if (vKey != vKeyA && vKey != vKeyB && vKey != vKeyC) return false;
    }
    return jsObject.contains(std::string(vKeyA)) && jsObject.contains(std::string(vKeyB)) &&
           jsObject.contains(std::string(vKeyC));
}

inline bool isKnownEquivalenceBasis(std::string_view vBasis) {
    return vBasis == kCollectionAttributionBasisManagementOnly;
}

inline const char *decisionCode(CollectionAttributionDecision eDecision) {
    switch (eDecision) {
        case CollectionAttributionDecision::kResolve:
            return kCollectionAttributionDecisionResolve;
        case CollectionAttributionDecision::kNoCredit:
            return kCollectionAttributionDecisionNoCredit;
        case CollectionAttributionDecision::kHold:
            break;
    }
    return kCollectionAttributionDecisionHold;
}

inline bool parseDecision(const std::string &strDecision,
                          CollectionAttributionDecision &eOut) {
    if (strDecision == kCollectionAttributionDecisionHold) {
        eOut = CollectionAttributionDecision::kHold;
        return true;
    }
    if (strDecision == kCollectionAttributionDecisionResolve) {
        eOut = CollectionAttributionDecision::kResolve;
        return true;
    }
    if (strDecision == kCollectionAttributionDecisionNoCredit) {
        eOut = CollectionAttributionDecision::kNoCredit;
        return true;
    }
    return false;
}

inline Json taskRefJson(const CollectionTaskFixedRef &ref) {
    return Json{{"collection_task_id", ref.m_strCollectionTaskId},
                {"revision", ref.m_u64Revision},
                {"sha256", ref.m_strSha256}};
}

inline Json orderRefJson(const CollectionOrderFixedRef &ref) {
    return Json{{"execution_order_id", ref.m_strExecutionOrderId},
                {"revision", ref.m_u64Revision},
                {"sha256", ref.m_strSha256}};
}

inline Json artifactJson(const CollectionArtifactFixedRef &ref) {
    return Json{{"package_id", ref.m_strPackageId},
                {"version", ref.m_u64Version},
                {"manifest_digest", ref.m_strManifestDigest},
                {"path", ref.m_strPath},
                {"sha256", ref.m_strSha256}};
}

inline Json actualJson(const CollectionAttributionActualFacts &actual) {
    return Json{{"episode_id", actual.m_strEpisodeId},
                {"source_group_id", actual.m_strSourceGroupId},
                {"task_id", actual.m_strTaskId},
                {"scene_id", actual.m_strSceneId},
                {"instruction", actual.m_strInstruction},
                {"operator_id", actual.m_strOperatorId},
                {"robot_id", actual.m_strRobotId},
                {"started_at", actual.m_strStartedAt},
                {"artifact", artifactJson(actual.m_artifact)}};
}

inline bool isActualFactsValid(const CollectionAttributionActualFacts &actual,
                               std::string &strCode) {
    if (!isBoundedText(actual.m_strEpisodeId, 512, true)) {
        strCode = kCollectionAttributionCodeInvalidActual;
        return false;
    }
    if (!isSha256(actual.m_strSourceGroupId)) {
        strCode = kCollectionAttributionCodeInvalidActual;
        return false;
    }
    if (!isBoundedText(actual.m_strTaskId, 128, false) ||
        !isBoundedText(actual.m_strSceneId, 128, false) ||
        !isBoundedText(actual.m_strInstruction, 4096, true) ||
        !isBoundedText(actual.m_strOperatorId, 128, false) ||
        !isBoundedText(actual.m_strRobotId, 128, false)) {
        strCode = kCollectionAttributionCodeInvalidActual;
        return false;
    }
    if (!isBoundedText(actual.m_artifact.m_strPackageId, 128, false) ||
        actual.m_artifact.m_u64Version == 0 ||
        !isSha256(actual.m_artifact.m_strManifestDigest) ||
        !isBoundedText(actual.m_artifact.m_strPath, 1024, true) ||
        !isSha256(actual.m_artifact.m_strSha256)) {
        strCode = kCollectionAttributionCodeInvalidArtifactRef;
        return false;
    }
    if (!parseRfc3339(actual.m_strStartedAt).has_value()) {
        strCode = kCollectionAttributionCodeInvalidTime;
        return false;
    }
    return true;
}

inline bool isTaskScopeValid(const CollectionTaskAttributionScope &scope,
                             std::string &strCode) {
    if (!isCollectionTaskId(scope.m_ref.m_strCollectionTaskId) ||
        scope.m_ref.m_u64Revision == 0 || !isSha256(scope.m_ref.m_strSha256)) {
        strCode = kCollectionAttributionCodeInvalidTaskRef;
        return false;
    }
    if (!isBoundedText(scope.m_strProjectId, 128, false) ||
        !isBoundedText(scope.m_strTaskId, 128, false) ||
        !isBoundedText(scope.m_strSceneId, 128, false) ||
        !isBoundedText(scope.m_strInstruction, 4096, true)) {
        strCode = kCollectionAttributionCodeInvalidScope;
        return false;
    }
    if (!isBoundedText(scope.m_strContextBasis, 512, true) ||
        !isBoundedText(scope.m_strAcceptanceBasis, 512, true) ||
        !isSha256(scope.m_strRequirementScopeSha256)) {
        strCode = kCollectionAttributionCodeInvalidScope;
        return false;
    }
    if (!parseRfc3339(scope.m_strConfirmedAt).has_value()) {
        strCode = kCollectionAttributionCodeInvalidTime;
        return false;
    }
    if (scope.m_strSourceKind == "manual") {
        if (!scope.m_strPlanId.empty() || scope.m_u64PlanRevision != 0 ||
            !scope.m_strPlanSha256.empty() || !scope.m_strGroupTaskId.empty() ||
            !scope.m_strGroupSceneId.empty()) {
            strCode = kCollectionAttributionCodeSourcePinMismatch;
            return false;
        }
        return true;
    }
    if (scope.m_strSourceKind == "active_learning") {
        if (!isBoundedText(scope.m_strPlanId, 128, false) ||
            scope.m_u64PlanRevision == 0 || !isSha256(scope.m_strPlanSha256) ||
            !isBoundedText(scope.m_strGroupTaskId, 128, false) ||
            !isBoundedText(scope.m_strGroupSceneId, 128, false)) {
            strCode = kCollectionAttributionCodeSourcePinMissing;
            return false;
        }
        if (scope.m_strGroupTaskId != scope.m_strTaskId ||
            scope.m_strGroupSceneId != scope.m_strSceneId) {
            strCode = kCollectionAttributionCodeSourcePinMismatch;
            return false;
        }
        return true;
    }
    strCode = kCollectionAttributionCodeSourcePinMissing;
    return false;
}

inline bool isOrderScopeValid(const CollectionOrderAttributionScope &order,
                              std::string &strCode) {
    if (!isCollectionTaskId(order.m_ref.m_strExecutionOrderId) ||
        order.m_ref.m_u64Revision == 0 || !isSha256(order.m_ref.m_strSha256)) {
        strCode = kCollectionAttributionCodeInvalidOrderRef;
        return false;
    }
    if (!isBoundedText(order.m_strProjectId, 128, false) ||
        !isCollectionTaskId(order.m_taskRef.m_strCollectionTaskId) ||
        order.m_taskRef.m_u64Revision == 0 ||
        !isSha256(order.m_taskRef.m_strSha256)) {
        strCode = kCollectionAttributionCodeInvalidOrder;
        return false;
    }
    if (!isBoundedText(order.m_strOperatorId, 128, false) ||
        !isBoundedText(order.m_strRobotId, 128, false)) {
        strCode = kCollectionAttributionCodeInvalidOrder;
        return false;
    }
    if (!parseRfc3339(order.m_strCreatedAt).has_value()) {
        strCode = kCollectionAttributionCodeInvalidTime;
        return false;
    }
    return true;
}

inline bool isTaskRefJson(const Json &jsRef, CollectionTaskFixedRef &ref) {
    if (!exactKeys(jsRef, "collection_task_id", "revision", "sha256")) return false;
    if (!jsonString(jsRef, "collection_task_id", ref.m_strCollectionTaskId) ||
        !jsonString(jsRef, "sha256", ref.m_strSha256) ||
        !isPositiveJsonInteger(jsRef.at("revision"), ref.m_u64Revision)) {
        return false;
    }
    return isCollectionTaskId(ref.m_strCollectionTaskId) && isSha256(ref.m_strSha256);
}

inline bool isOrderRefJson(const Json &jsRef, CollectionOrderFixedRef &ref) {
    if (!exactKeys(jsRef, "execution_order_id", "revision", "sha256")) return false;
    if (!jsonString(jsRef, "execution_order_id", ref.m_strExecutionOrderId) ||
        !jsonString(jsRef, "sha256", ref.m_strSha256) ||
        !isPositiveJsonInteger(jsRef.at("revision"), ref.m_u64Revision)) {
        return false;
    }
    return isCollectionTaskId(ref.m_strExecutionOrderId) && isSha256(ref.m_strSha256);
}

template <std::size_t N>
inline bool containsKey(const std::array<std::string_view, N> &arrKeys,
                        std::string_view vKey) {
    for (const std::string_view vCandidate : arrKeys) {
        if (vCandidate == vKey) return true;
    }
    return false;
}

inline bool isDerivedReviewField(std::string_view vKey) {
    constexpr std::array<std::string_view, 24> kSetDerived = {
        "actual_count", "qualified_count", "credit_count", "registered_attempt_count",
        "delivered_count", "pending_count", "rejected_count", "excluded_count",
        "qualification", "qualifications", "qualified", "delivered", "episode_id",
        "source_group_id", "task_id", "scene_id", "instruction", "operator_id",
        "robot_id", "started_at", "artifact", "old_robot_id", "new_robot_id",
        "corrected_started_at"};
    return containsKey(kSetDerived, vKey);
}

inline bool isAllowedReviewField(std::string_view vKey) {
    constexpr std::array<std::string_view, 5> kSetAllowed = {
        "decision", "reason", "resolved_task_ref", "resolved_order_ref", "credit_task_ref"};
    return containsKey(kSetAllowed, vKey);
}

}  // namespace detail

/// 固定任务引用形状校验（32 位小写十六进制 ID、正修订、64 位小写十六进制摘要）。
inline bool isCanonicalCollectionTaskRef(const CollectionTaskFixedRef &ref) {
    return detail::isCollectionTaskId(ref.m_strCollectionTaskId) &&
           ref.m_u64Revision > 0 && detail::isSha256(ref.m_strSha256);
}

/// 固定执行单引用形状校验。
inline bool isCanonicalCollectionOrderRef(const CollectionOrderFixedRef &ref) {
    return detail::isCollectionTaskId(ref.m_strExecutionOrderId) &&
           ref.m_u64Revision > 0 && detail::isSha256(ref.m_strSha256);
}

/**
 * @brief 解析关闭字段集的评审对象。
 *
 * 允许的顶层字段只有 `decision`、`reason`、`resolved_task_ref`、
 * `resolved_order_ref`、`credit_task_ref`。未知字段失败关闭；已知的客户端派生字段
 * （actual/qualification/credit count、实际机器人/时间等）返回专门的稳定码。
 */
inline CollectionAttributionReviewParse parseCollectionAttributionReview(const Json &jsReview) {
    CollectionAttributionReviewParse parse;
    if (!jsReview.is_object()) {
        parse.m_strCode = kCollectionAttributionCodeInvalidReview;
        parse.m_strMessage = "评审入口必须是 JSON 对象";
        return parse;
    }
    for (const auto &item : jsReview.items()) {
        const std::string_view vKey = item.key();
        if (detail::isDerivedReviewField(vKey)) {
            parse.m_strCode = kCollectionAttributionCodeClientSuppliedDerived;
            parse.m_strMessage = "评审入口不能提交 actual/qualification/credit 计数";
            return parse;
        }
        if (!detail::isAllowedReviewField(vKey)) {
            parse.m_strCode = kCollectionAttributionCodeInvalidReviewField;
            parse.m_strMessage = "评审入口包含未知字段: " + std::string(vKey);
            return parse;
        }
    }
    std::string strDecision;
    if (!detail::jsonString(jsReview, "decision", strDecision) ||
        !detail::parseDecision(strDecision, parse.m_review.m_eDecision)) {
        parse.m_strCode = kCollectionAttributionCodeInvalidReview;
        parse.m_strMessage = "decision 必须是 hold/resolve/no_credit";
        return parse;
    }
    if (!detail::jsonString(jsReview, "reason", parse.m_review.m_strReason) ||
        !detail::isBoundedText(parse.m_review.m_strReason, 4096, true)) {
        parse.m_strCode = kCollectionAttributionCodeInvalidReview;
        parse.m_strMessage = "reason 必须是非空有界文本";
        return parse;
    }
    const auto fnParseOptionalTaskRef = [&](const char *szKey,
                                            std::optional<CollectionTaskFixedRef> &optRef,
                                            const char *szCode) {
        const auto iter = jsReview.find(szKey);
        if (iter == jsReview.end() || iter->is_null()) return true;
        CollectionTaskFixedRef ref;
        if (!detail::isTaskRefJson(*iter, ref)) {
            parse.m_strCode = szCode;
            parse.m_strMessage = std::string(szKey) + " 不是固定任务引用";
            return false;
        }
        optRef = std::move(ref);
        return true;
    };
    const auto fnParseOptionalOrderRef = [&](const char *szKey,
                                             std::optional<CollectionOrderFixedRef> &optRef,
                                             const char *szCode) {
        const auto iter = jsReview.find(szKey);
        if (iter == jsReview.end() || iter->is_null()) return true;
        CollectionOrderFixedRef ref;
        if (!detail::isOrderRefJson(*iter, ref)) {
            parse.m_strCode = szCode;
            parse.m_strMessage = std::string(szKey) + " 不是固定执行单引用";
            return false;
        }
        optRef = std::move(ref);
        return true;
    };
    if (!fnParseOptionalTaskRef("resolved_task_ref", parse.m_review.m_optResolvedTaskRef,
                                kCollectionAttributionCodeInvalidTaskRef) ||
        !fnParseOptionalOrderRef("resolved_order_ref",
                                 parse.m_review.m_optResolvedOrderRef,
                                 kCollectionAttributionCodeInvalidOrderRef) ||
        !fnParseOptionalTaskRef("credit_task_ref", parse.m_review.m_optCreditTaskRef,
                                kCollectionAttributionCodeInvalidTaskRef)) {
        return parse;
    }
    if (parse.m_review.m_optResolvedOrderRef.has_value() &&
        !parse.m_review.m_optResolvedTaskRef.has_value()) {
        parse.m_strCode = kCollectionAttributionCodeResolvedOrderWithoutTask;
        parse.m_strMessage = "resolved_order_ref 必须与 resolved_task_ref 一起给出";
        return parse;
    }
    if (parse.m_review.m_eDecision == CollectionAttributionDecision::kResolve &&
        !parse.m_review.m_optResolvedTaskRef.has_value()) {
        parse.m_strCode = kCollectionAttributionCodeResolveMissingRef;
        parse.m_strMessage = "resolve 必须给出 resolved_task_ref";
        return parse;
    }
    if (parse.m_review.m_eDecision == CollectionAttributionDecision::kHold &&
        (parse.m_review.m_optResolvedTaskRef.has_value() ||
         parse.m_review.m_optResolvedOrderRef.has_value() ||
         parse.m_review.m_optCreditTaskRef.has_value())) {
        parse.m_strCode = kCollectionAttributionCodeHoldHasResolution;
        parse.m_strMessage = "hold 不能携带 resolved/credit 引用";
        return parse;
    }
    if (parse.m_review.m_eDecision == CollectionAttributionDecision::kNoCredit &&
        parse.m_review.m_optCreditTaskRef.has_value()) {
        parse.m_strCode = kCollectionAttributionCodeNoCreditHasCredit;
        parse.m_strMessage = "no_credit 不能携带 credit_task_ref";
        return parse;
    }
    parse.m_bOk = true;
    parse.m_strCode = kCollectionAttributionCodeAccepted;
    return parse;
}

/**
 * @brief 比较两个不可变任务修订范围，判断是否可作为同任务跨版本目标。
 *
 * 仅当左/右引用相同时返回 exact；引用不同时要求同 collection_task_id/项目、
 * task_id/scene_id/instruction/上下文依据/验收依据/范围摘要与 AL/source/group pin
 * 全部一致，并且右侧（目标修订）声明已知等效依据。只允许
 * `target_count`/`priority_order`/`owner_id` 三个管理字段不同。
 */
inline CollectionScopeEquivalence compareCollectionAttributionScopes(
    const CollectionTaskAttributionScope &left,
    const CollectionTaskAttributionScope &right) {
    CollectionScopeEquivalence result;
    std::string strCode;
    if (!detail::isTaskScopeValid(left, strCode)) {
        result.m_strCode = strCode;
        result.m_strMessage = "reported scope 不完整";
        return result;
    }
    if (!detail::isTaskScopeValid(right, strCode)) {
        result.m_strCode = strCode;
        result.m_strMessage = "target scope 不完整";
        return result;
    }
    if (left.m_ref == right.m_ref) {
        if (left.m_strProjectId == right.m_strProjectId &&
            left.m_strTaskId == right.m_strTaskId &&
            left.m_strSceneId == right.m_strSceneId &&
            left.m_strInstruction == right.m_strInstruction &&
            left.m_strContextBasis == right.m_strContextBasis &&
            left.m_strAcceptanceBasis == right.m_strAcceptanceBasis &&
            left.m_strRequirementScopeSha256 == right.m_strRequirementScopeSha256 &&
            left.m_strSourceKind == right.m_strSourceKind &&
            left.m_strPlanId == right.m_strPlanId &&
            left.m_u64PlanRevision == right.m_u64PlanRevision &&
            left.m_strPlanSha256 == right.m_strPlanSha256 &&
            left.m_strGroupTaskId == right.m_strGroupTaskId &&
            left.m_strGroupSceneId == right.m_strGroupSceneId &&
            left.m_u64TargetCount == right.m_u64TargetCount &&
            left.m_u64PriorityOrder == right.m_u64PriorityOrder &&
            left.m_strOwnerId == right.m_strOwnerId &&
            left.m_strConfirmedAt == right.m_strConfirmedAt &&
            left.m_strEquivalenceBasis == right.m_strEquivalenceBasis) {
            result.m_bEquivalent = true;
            result.m_strKind = kCollectionAttributionEquivalenceExact;
            result.m_strCode = kCollectionAttributionCodeAccepted;
            return result;
        }
        result.m_strCode = kCollectionAttributionCodeScopeRefConflict;
        result.m_strMessage = "同一固定引用对应不一致的范围";
        return result;
    }
    if (left.m_ref.m_strCollectionTaskId != right.m_ref.m_strCollectionTaskId) {
        result.m_strCode = kCollectionAttributionCodeCrossTask;
        result.m_strMessage = "跨 collection_task_id 不能自动等效";
        return result;
    }
    if (left.m_strProjectId != right.m_strProjectId) {
        result.m_strCode = kCollectionAttributionCodeScopeProjectMismatch;
        result.m_strMessage = "跨项目范围不能等效";
        return result;
    }
    if (left.m_strTaskId != right.m_strTaskId) {
        result.m_strCode = kCollectionAttributionCodeScopeTaskMismatch;
        result.m_strMessage = "task_id 不一致";
        return result;
    }
    if (left.m_strSceneId != right.m_strSceneId) {
        result.m_strCode = kCollectionAttributionCodeScopeSceneMismatch;
        result.m_strMessage = "scene_id 不一致";
        return result;
    }
    if (left.m_strInstruction != right.m_strInstruction) {
        result.m_strCode = kCollectionAttributionCodeScopeInstructionMismatch;
        result.m_strMessage = "instruction 不一致";
        return result;
    }
    if (left.m_strContextBasis != right.m_strContextBasis) {
        result.m_strCode = kCollectionAttributionCodeScopeContextMismatch;
        result.m_strMessage = "显式上下文依据不一致";
        return result;
    }
    if (left.m_strAcceptanceBasis != right.m_strAcceptanceBasis) {
        result.m_strCode = kCollectionAttributionCodeScopeAcceptanceMismatch;
        result.m_strMessage = "显式验收依据不一致";
        return result;
    }
    if (left.m_strRequirementScopeSha256 != right.m_strRequirementScopeSha256) {
        result.m_strCode = kCollectionAttributionCodeScopeRequirementMismatch;
        result.m_strMessage = "不可变范围摘要不一致";
        return result;
    }
    if (left.m_strSourceKind != right.m_strSourceKind ||
        left.m_strPlanId != right.m_strPlanId ||
        left.m_u64PlanRevision != right.m_u64PlanRevision ||
        left.m_strPlanSha256 != right.m_strPlanSha256 ||
        left.m_strGroupTaskId != right.m_strGroupTaskId ||
        left.m_strGroupSceneId != right.m_strGroupSceneId) {
        result.m_strCode = kCollectionAttributionCodeSourcePinMismatch;
        result.m_strMessage = "AL/source/group pin 不一致";
        return result;
    }
    if (right.m_strEquivalenceBasis.empty()) {
        result.m_strCode = kCollectionAttributionCodeBasisMissing;
        result.m_strMessage = "目标修订未声明显式等效依据";
        return result;
    }
    if (!detail::isKnownEquivalenceBasis(right.m_strEquivalenceBasis)) {
        result.m_strCode = kCollectionAttributionCodeBasisUnknown;
        result.m_strMessage = "等效依据不是已知固定码";
        return result;
    }
    result.m_bEquivalent = true;
    result.m_strKind = kCollectionAttributionEquivalenceTargetOnly;
    result.m_strCode = kCollectionAttributionCodeAccepted;
    return result;
}

namespace detail {

inline const CollectionTaskAttributionScope *findTaskScopeInList(
    const std::vector<CollectionTaskAttributionScope> &vScopes,
    const CollectionTaskFixedRef &ref, std::string &strCode) {
    const CollectionTaskAttributionScope *pFound = nullptr;
    for (const CollectionTaskAttributionScope &scope : vScopes) {
        if (!(scope.m_ref == ref)) continue;
        if (pFound != nullptr && !(*pFound == scope)) {
            strCode = kCollectionAttributionCodeScopeRefConflict;
            return nullptr;
        }
        if (pFound == nullptr) pFound = &scope;
    }
    if (pFound == nullptr) strCode = kCollectionAttributionCodeResolvedUnavailable;
    return pFound;
}

inline const CollectionOrderAttributionScope *findOrderScopeInList(
    const std::vector<CollectionOrderAttributionScope> &vOrders,
    const CollectionOrderFixedRef &ref, std::string &strCode) {
    const CollectionOrderAttributionScope *pFound = nullptr;
    for (const CollectionOrderAttributionScope &order : vOrders) {
        if (!(order.m_ref == ref)) continue;
        if (pFound != nullptr && !(*pFound == order)) {
            strCode = kCollectionAttributionCodeScopeRefConflict;
            return nullptr;
        }
        if (pFound == nullptr) pFound = &order;
    }
    if (pFound == nullptr) strCode = kCollectionAttributionCodeResolvedUnavailable;
    return pFound;
}

inline const CollectionTaskAttributionScope *findTaskScope(
    const CollectionAttributionContext &ctx, const CollectionTaskFixedRef &ref,
    std::string &strCode) {
    return findTaskScopeInList(ctx.m_vTaskScopes, ref, strCode);
}

inline const CollectionOrderAttributionScope *findOrderScope(
    const CollectionAttributionContext &ctx, const CollectionOrderFixedRef &ref,
    std::string &strCode) {
    return findOrderScopeInList(ctx.m_vOrderScopes, ref, strCode);
}

inline bool isSupportPinValid(const CollectionAttributionSupportPin &pin) {
    return isBoundedText(pin.m_strEpisodeId, 512, true) &&
           isSha256(pin.m_strSourceGroupId) &&
           isCanonicalCollectionTaskRef(pin.m_taskRef) &&
           isCanonicalCollectionOrderRef(pin.m_orderRef) &&
           isSha256(pin.m_strEvidenceSha256) &&
           parseRfc3339(pin.m_strVerifiedAt).has_value();
}

inline Json supportPinJson(const CollectionAttributionSupportPin &pin) {
    return Json{{"episode_id", pin.m_strEpisodeId},
                {"source_group_id", pin.m_strSourceGroupId},
                {"collection_task_ref", taskRefJson(pin.m_taskRef)},
                {"execution_order_ref", orderRefJson(pin.m_orderRef)},
                {"evidence_sha256", pin.m_strEvidenceSha256},
                {"verified_at", pin.m_strVerifiedAt}};
}

inline bool isAuthenticatedProject(const std::string &strProject) {
    return isBoundedText(strProject, 128, false);
}

inline CollectionAttributionResult reject(const std::string &strCode,
                                          const std::string &strMessage) {
    CollectionAttributionResult result;
    result.m_eRule = CollectionAttributionRule::kRejectedHold;
    result.m_strCode = strCode;
    result.m_strMessage = strMessage;
    return result;
}

inline bool sameTimeOrAfter(const std::string &strActual, const std::string &strBound,
                            std::string &strCode) {
    const auto optActual = parseRfc3339(strActual);
    const auto optBound = parseRfc3339(strBound);
    if (!optActual.has_value() || !optBound.has_value()) {
        strCode = kCollectionAttributionCodeInvalidTime;
        return false;
    }
    if (*optActual < *optBound) return false;
    return true;
}

}  // namespace detail

/**
 * @brief 纯评估一次人工归属决定。
 *
 * 顺序：固定引用/实际事实形状 → reported 任务与执行单绑定 → 实际范围/身份/时间 →
 * resolved 任务/执行单（同引用或同任务跨版本）→ 可选 credit_task_ref。
 * 拒绝时返回 `kRejectedHold` 和稳定码，不生成事件；接受时生成 decision event。
 *
 * 时间：reported 任务确认与 reported 执行单创建是实际开始下界；resolved 真实执行单
 * 仍按自身创建时间严格准入；resolved/credit 目标修订只要求自身 `confirmed_at` 合法，
 * 且若 `ctx.m_strDecisionAt` 非空，决定时间不得早于目标确认。决定时间为空表示 apply
 * 前置条件由 CT core 保证，本 helper 不生成时钟。缺少/不匹配的 reported 引用不会被
 * hold 绕过。
 *
 * 本函数不改变输入、不读取当前证据、不写计数。
 */
inline CollectionAttributionResult evaluateCollectionAttribution(
    const CollectionAttributionContext &ctx, const CollectionAttributionReview &review) {
    const CollectionAttributionFacts &facts = ctx.m_facts;
    std::optional<TimePoint> optDecisionAt;
    if (!ctx.m_strDecisionAt.empty()) {
        optDecisionAt = parseRfc3339(ctx.m_strDecisionAt);
        if (!optDecisionAt.has_value()) {
            return detail::reject(kCollectionAttributionCodeInvalidTime,
                                  "decision_at 不是有效 RFC3339");
        }
    }
    if (!detail::isBoundedText(review.m_strReason, 4096, true)) {
        return detail::reject(kCollectionAttributionCodeInvalidReview,
                              "评审原因必须是非空有界文本");
    }
    if (review.m_eDecision == CollectionAttributionDecision::kResolve &&
        !review.m_optResolvedTaskRef.has_value()) {
        return detail::reject(kCollectionAttributionCodeResolveMissingRef,
                              "resolve 必须给出 resolved_task_ref");
    }
    if (review.m_eDecision == CollectionAttributionDecision::kHold &&
        (review.m_optResolvedTaskRef.has_value() ||
         review.m_optResolvedOrderRef.has_value() ||
         review.m_optCreditTaskRef.has_value())) {
        return detail::reject(kCollectionAttributionCodeHoldHasResolution,
                              "hold 不能携带 resolved/credit 引用");
    }
    if (review.m_eDecision == CollectionAttributionDecision::kNoCredit &&
        review.m_optCreditTaskRef.has_value()) {
        return detail::reject(kCollectionAttributionCodeNoCreditHasCredit,
                              "no_credit 不能携带 credit_task_ref");
    }
    if (review.m_optResolvedOrderRef.has_value() &&
        !review.m_optResolvedTaskRef.has_value()) {
        return detail::reject(kCollectionAttributionCodeResolvedOrderWithoutTask,
                              "resolved_order_ref 必须与 resolved_task_ref 一起给出");
    }
    for (const std::optional<CollectionTaskFixedRef> &optRef :
         {review.m_optResolvedTaskRef, review.m_optCreditTaskRef}) {
        if (optRef.has_value() && !isCanonicalCollectionTaskRef(*optRef)) {
            return detail::reject(kCollectionAttributionCodeInvalidTaskRef,
                                  "resolved/credit 任务引用形状非法");
        }
    }
    if (review.m_optResolvedOrderRef.has_value() &&
        !isCanonicalCollectionOrderRef(*review.m_optResolvedOrderRef)) {
        return detail::reject(kCollectionAttributionCodeInvalidOrderRef,
                              "resolved 执行单引用形状非法");
    }

    if (!isCanonicalCollectionTaskRef(facts.m_reportedTaskRef)) {
        return detail::reject(kCollectionAttributionCodeInvalidTaskRef,
                              "reported 任务引用形状非法");
    }
    if (!isCanonicalCollectionOrderRef(facts.m_reportedOrderRef)) {
        return detail::reject(kCollectionAttributionCodeInvalidOrderRef,
                              "reported 执行单引用形状非法");
    }
    std::string strCode;
    if (!detail::isActualFactsValid(facts.m_actual, strCode)) {
        return detail::reject(strCode, "实际事实或证据引用不完整");
    }
    if (facts.m_bOriginalAttributionPresent &&
        (!isCanonicalCollectionTaskRef(facts.m_originalTaskRef) ||
         !isCanonicalCollectionOrderRef(facts.m_originalOrderRef))) {
        return detail::reject(kCollectionAttributionCodeInvalidOriginal,
                              "original 归属引用形状非法");
    }
    if (!detail::isTaskScopeValid(ctx.m_reportedTask, strCode)) {
        return detail::reject(strCode, "reported 任务范围不完整");
    }
    if (!detail::isOrderScopeValid(ctx.m_reportedOrder, strCode)) {
        return detail::reject(strCode, "reported 执行单范围不完整");
    }
    if (ctx.m_reportedTask.m_ref != facts.m_reportedTaskRef) {
        return detail::reject(kCollectionAttributionCodeReportedTaskMismatch,
                              "reported 任务引用与任务视图不一致");
    }
    if (ctx.m_reportedOrder.m_ref != facts.m_reportedOrderRef) {
        return detail::reject(kCollectionAttributionCodeReportedOrderMismatch,
                              "reported 执行单引用与执行单视图不一致");
    }
    if (ctx.m_reportedOrder.m_taskRef != ctx.m_reportedTask.m_ref ||
        ctx.m_reportedOrder.m_strProjectId != ctx.m_reportedTask.m_strProjectId) {
        return detail::reject(kCollectionAttributionCodeOrderTaskMismatch,
                              "执行单未绑定到 reported 任务版本");
    }
    if (facts.m_actual.m_strTaskId != ctx.m_reportedTask.m_strTaskId ||
        facts.m_actual.m_strSceneId != ctx.m_reportedTask.m_strSceneId ||
        facts.m_actual.m_strInstruction != ctx.m_reportedTask.m_strInstruction) {
        return detail::reject(kCollectionAttributionCodeActualScopeMismatch,
                              "实际 task/scene/instruction 与 reported 范围不一致");
    }
    if (facts.m_actual.m_strOperatorId != ctx.m_reportedOrder.m_strOperatorId) {
        return detail::reject(kCollectionAttributionCodeOperatorMismatch,
                              "实际操作员与 reported 执行单不一致");
    }
    if (facts.m_actual.m_strRobotId != ctx.m_reportedOrder.m_strRobotId) {
        return detail::reject(kCollectionAttributionCodeRobotMismatch,
                              "实际机器人与 reported 执行单不一致");
    }
    if (!detail::sameTimeOrAfter(facts.m_actual.m_strStartedAt,
                                 ctx.m_reportedTask.m_strConfirmedAt, strCode)) {
        return detail::reject(strCode.empty() ? kCollectionAttributionCodeStartBeforeTask
                                              : strCode,
                              "实际开始时间早于任务确认或不合法");
    }
    if (!detail::sameTimeOrAfter(facts.m_actual.m_strStartedAt,
                                 ctx.m_reportedOrder.m_strCreatedAt, strCode)) {
        return detail::reject(strCode.empty() ? kCollectionAttributionCodeStartBeforeOrder
                                              : strCode,
                              "实际开始时间早于执行单创建或不合法");
    }

    CollectionTaskAttributionScope resolvedTask = ctx.m_reportedTask;
    CollectionOrderAttributionScope resolvedOrder = ctx.m_reportedOrder;
    std::string strEquivalence = kCollectionAttributionEquivalenceExact;
    if (review.m_optResolvedTaskRef.has_value() &&
        !(*review.m_optResolvedTaskRef == ctx.m_reportedTask.m_ref)) {
        const CollectionTaskAttributionScope *pTarget =
            detail::findTaskScope(ctx, *review.m_optResolvedTaskRef, strCode);
        if (pTarget == nullptr) {
            return detail::reject(strCode.empty() ? kCollectionAttributionCodeResolvedUnavailable
                                                  : strCode,
                                  "resolved 任务引用不在固定视图中");
        }
        const CollectionScopeEquivalence equivalence =
            compareCollectionAttributionScopes(ctx.m_reportedTask, *pTarget);
        if (!equivalence.m_bEquivalent) {
            return detail::reject(equivalence.m_strCode, equivalence.m_strMessage);
        }
        resolvedTask = *pTarget;
        strEquivalence = equivalence.m_strKind;
        const auto optTargetConfirmed = parseRfc3339(resolvedTask.m_strConfirmedAt);
        if (!optTargetConfirmed.has_value()) {
            return detail::reject(kCollectionAttributionCodeInvalidTime,
                                  "resolved 任务确认时间不合法");
        }
        if (optDecisionAt.has_value() && *optDecisionAt < *optTargetConfirmed) {
            return detail::reject(kCollectionAttributionCodeDecisionBeforeTarget,
                                  "决定时间早于 resolved 任务确认");
        }
    }
    if (review.m_optResolvedOrderRef.has_value() &&
        !(*review.m_optResolvedOrderRef == ctx.m_reportedOrder.m_ref)) {
        const CollectionOrderAttributionScope *pTarget =
            detail::findOrderScope(ctx, *review.m_optResolvedOrderRef, strCode);
        if (pTarget == nullptr) {
            return detail::reject(strCode.empty() ? kCollectionAttributionCodeResolvedUnavailable
                                                  : strCode,
                                  "resolved 执行单引用不在固定视图中");
        }
        if (!detail::isOrderScopeValid(*pTarget, strCode)) {
            return detail::reject(strCode, "resolved 执行单范围不完整");
        }
        if (pTarget->m_taskRef.m_strCollectionTaskId !=
            resolvedTask.m_ref.m_strCollectionTaskId) {
            return detail::reject(kCollectionAttributionCodeCrossTask,
                                  "resolved 执行单与任务不属于同一 collection_task_id");
        }
        if (!(pTarget->m_taskRef == ctx.m_reportedTask.m_ref ||
              pTarget->m_taskRef == resolvedTask.m_ref)) {
            return detail::reject(kCollectionAttributionCodeOrderTaskMismatch,
                                  "resolved 执行单未绑定原任务或 resolved 任务");
        }
        if (facts.m_actual.m_strOperatorId != pTarget->m_strOperatorId) {
            return detail::reject(kCollectionAttributionCodeOperatorMismatch,
                                  "实际操作员与 resolved 执行单不一致");
        }
        if (facts.m_actual.m_strRobotId != pTarget->m_strRobotId) {
            return detail::reject(kCollectionAttributionCodeRobotMismatch,
                                  "实际机器人与 resolved 执行单不一致");
        }
        if (!detail::sameTimeOrAfter(facts.m_actual.m_strStartedAt,
                                     pTarget->m_strCreatedAt, strCode)) {
            return detail::reject(strCode.empty() ? kCollectionAttributionCodeStartBeforeOrder
                                                  : strCode,
                                  "实际开始时间早于 resolved 执行单创建");
        }
        resolvedOrder = *pTarget;
    }

    std::optional<CollectionTaskAttributionScope> optCreditTask;
    if (review.m_optCreditTaskRef.has_value()) {
        if (review.m_eDecision != CollectionAttributionDecision::kResolve) {
            return detail::reject(kCollectionAttributionCodeCreditMismatch,
                                  "只有 resolve 可以给出 credit_task_ref");
        }
        if (review.m_optCreditTaskRef->m_strCollectionTaskId !=
            resolvedTask.m_ref.m_strCollectionTaskId) {
            return detail::reject(kCollectionAttributionCodeCrossTask,
                                  "credit_task_ref 不能跨 collection_task_id");
        }
        if (*review.m_optCreditTaskRef == resolvedTask.m_ref) {
            optCreditTask = resolvedTask;
        } else {
            const CollectionTaskAttributionScope *pTarget =
                detail::findTaskScope(ctx, *review.m_optCreditTaskRef, strCode);
            if (pTarget == nullptr) {
                return detail::reject(strCode.empty() ? kCollectionAttributionCodeCreditUnavailable
                                                      : strCode,
                                      "credit 任务引用不在固定视图中");
            }
            const CollectionScopeEquivalence equivalence =
                compareCollectionAttributionScopes(resolvedTask, *pTarget);
            if (!equivalence.m_bEquivalent) {
                return detail::reject(equivalence.m_strCode, equivalence.m_strMessage);
            }
            if (equivalence.m_strKind != kCollectionAttributionEquivalenceTargetOnly) {
                return detail::reject(kCollectionAttributionCodeCreditMismatch,
                                      "credit 目标不是同任务 target-only 等效修订");
            }
            if (pTarget->m_ref.m_u64Revision <= resolvedTask.m_ref.m_u64Revision) {
                return detail::reject(kCollectionAttributionCodeCreditMismatch,
                                      "credit 目标修订必须晚于 resolved 修订");
            }
            const auto optTargetConfirmed = parseRfc3339(pTarget->m_strConfirmedAt);
            if (!optTargetConfirmed.has_value()) {
                return detail::reject(kCollectionAttributionCodeInvalidTime,
                                      "credit 任务确认时间不合法");
            }
            if (optDecisionAt.has_value() && *optDecisionAt < *optTargetConfirmed) {
                return detail::reject(kCollectionAttributionCodeDecisionBeforeTarget,
                                      "决定时间早于 credit 任务确认");
            }
            optCreditTask = *pTarget;
        }
    }

    Json jsReported = {{"collection_task_ref", detail::taskRefJson(facts.m_reportedTaskRef)},
                       {"execution_order_ref",
                        detail::orderRefJson(facts.m_reportedOrderRef)}};
    Json jsOriginal = nullptr;
    if (facts.m_bOriginalAttributionPresent) {
        jsOriginal = {{"collection_task_ref", detail::taskRefJson(facts.m_originalTaskRef)},
                      {"execution_order_ref",
                       detail::orderRefJson(facts.m_originalOrderRef)}};
    }
    Json jsResolved = nullptr;
    if (review.m_eDecision != CollectionAttributionDecision::kHold) {
        jsResolved = {{"collection_task_ref", detail::taskRefJson(resolvedTask.m_ref)},
                      {"execution_order_ref", detail::orderRefJson(resolvedOrder.m_ref)},
                      {"task_id", resolvedTask.m_strTaskId},
                      {"scene_id", resolvedTask.m_strSceneId},
                      {"instruction", resolvedTask.m_strInstruction},
                      {"equivalence", strEquivalence}};
    }
    Json jsCredit = nullptr;
    if (optCreditTask.has_value()) {
        jsCredit = detail::taskRefJson(optCreditTask->m_ref);
    }
    Json jsEvidence = {{"episode_id", facts.m_actual.m_strEpisodeId},
                       {"source_group_id", facts.m_actual.m_strSourceGroupId},
                       {"artifact", detail::artifactJson(facts.m_actual.m_artifact)}};

    CollectionAttributionResult result;
    switch (review.m_eDecision) {
        case CollectionAttributionDecision::kResolve:
            result.m_eRule = CollectionAttributionRule::kAcceptedResolve;
            break;
        case CollectionAttributionDecision::kNoCredit:
            result.m_eRule = CollectionAttributionRule::kAcceptedNoCredit;
            break;
        case CollectionAttributionDecision::kHold:
            result.m_eRule = CollectionAttributionRule::kAcceptedHold;
            break;
    }
    result.m_strCode = kCollectionAttributionCodeAccepted;
    result.m_jsDecisionEvent = {
        {"schema_version", 1},
        {"kind", "collection_attribution_decision"},
        {"decision",
         detail::decisionCode(review.m_eDecision)},
        {"code", kCollectionAttributionCodeAccepted},
        {"reason", review.m_strReason},
        {"reported", std::move(jsReported)},
        {"original", std::move(jsOriginal)},
        {"actual", detail::actualJson(facts.m_actual)},
        {"resolved", std::move(jsResolved)},
        {"credit_task_ref", std::move(jsCredit)},
        {"evidence", std::move(jsEvidence)}};
    return result;
}

/**
 * @brief 纯评估“已核验回执”的归属纠正，与 receipt reported 引用解耦。
 *
 * 适用场景：receipt 的 reported task/order 缺失、错误或不可用，但上游已从固定
 * Episode provenance/QA 证据归一化出真实实际身份，并核验了对应任务/执行单与支撑 pin。
 * 本 helper 不解析、不修正 `m_jsOriginalReported`，只把它原样带入事件供审计；绑定、
 * 认证项目/任务、实际身份、人员/设备、时间和 support pin 都以独立核验上下文为准。
 *
 * 决定语义：
 *   - hold / no_credit：不需要 verified actual 或 support pin，永远不产生 credit；
 *   - resolve：必须给出 resolved task/order、verified actual 和至少一个匹配 pin；
 *     实际 task/scene/instruction/operator/robot/start 必须匹配真实任务/执行单，
 *     且开始时间不得早于该任务确认或执行单创建；
 *   - credit 只在显式给出 `credit_task_ref` 时产生，并按既有同任务 target-only
 *     等效规则校验；不会自动把 resolved 或当前修订当 credit 目标。
 *
 * 本函数不写状态、不分配额度、不校验当前证据守卫；这些仍是 CT core 的职责。
 */
inline CollectionAttributionResult evaluateVerifiedReceiptAttribution(
    const CollectionVerifiedReceiptContext &ctx,
    const CollectionAttributionReview &review) {
    if (!detail::isBoundedText(review.m_strReason, 4096, true)) {
        return detail::reject(kCollectionAttributionCodeInvalidReview,
                              "评审原因必须是非空有界文本");
    }
    if (!detail::isAuthenticatedProject(ctx.m_strAuthenticatedProjectId) ||
        !detail::isCollectionTaskId(ctx.m_strAuthenticatedCollectionTaskId)) {
        return detail::reject(kCollectionAttributionCodeAuthenticatedScopeMismatch,
                              "认证项目或 collection_task_id 缺失/不合法");
    }
    std::optional<TimePoint> optDecisionAt;
    if (!ctx.m_strDecisionAt.empty()) {
        optDecisionAt = parseRfc3339(ctx.m_strDecisionAt);
        if (!optDecisionAt.has_value()) {
            return detail::reject(kCollectionAttributionCodeInvalidTime,
                                  "decision_at 不是有效 RFC3339");
        }
    }

    if (review.m_eDecision == CollectionAttributionDecision::kHold &&
        (review.m_optResolvedTaskRef.has_value() ||
         review.m_optResolvedOrderRef.has_value() ||
         review.m_optCreditTaskRef.has_value())) {
        return detail::reject(kCollectionAttributionCodeHoldHasResolution,
                              "hold 不能携带 resolved/credit 引用");
    }
    if (review.m_eDecision == CollectionAttributionDecision::kNoCredit) {
        if (review.m_optCreditTaskRef.has_value()) {
            return detail::reject(kCollectionAttributionCodeNoCreditHasCredit,
                                  "no_credit 不能携带 credit_task_ref");
        }
        if (review.m_optResolvedTaskRef.has_value() ||
            review.m_optResolvedOrderRef.has_value()) {
            return detail::reject(kCollectionAttributionCodeNoCreditHasResolution,
                                  "已核验回执的 no_credit 不建立 resolved 绑定");
        }
    }

    Json jsAuthenticated = {{"project_id", ctx.m_strAuthenticatedProjectId},
                            {"collection_task_id",
                             ctx.m_strAuthenticatedCollectionTaskId}};
    if (review.m_eDecision != CollectionAttributionDecision::kResolve) {
        CollectionAttributionResult result;
        result.m_eRule = review.m_eDecision == CollectionAttributionDecision::kHold
                             ? CollectionAttributionRule::kAcceptedHold
                             : CollectionAttributionRule::kAcceptedNoCredit;
        result.m_strCode = kCollectionAttributionCodeAccepted;
        result.m_jsDecisionEvent = {
            {"schema_version", 1},
            {"kind", "collection_verified_receipt_attribution_decision"},
            {"decision", detail::decisionCode(review.m_eDecision)},
            {"code", kCollectionAttributionCodeAccepted},
            {"reason", review.m_strReason},
            {"authenticated", std::move(jsAuthenticated)},
            {"original_reported", ctx.m_jsOriginalReported},
            {"verified_actual", nullptr},
            {"resolved", nullptr},
            {"credit_task_ref", nullptr},
            {"support_pins", Json::array()}};
        return result;
    }

    if (!review.m_optResolvedTaskRef.has_value()) {
        return detail::reject(kCollectionAttributionCodeResolveMissingRef,
                              "resolve 必须给出 resolved_task_ref");
    }
    if (!review.m_optResolvedOrderRef.has_value()) {
        return detail::reject(kCollectionAttributionCodeResolveMissingOrder,
                              "resolve 必须给出 resolved_order_ref");
    }
    if (!ctx.m_optVerifiedActual.has_value()) {
        return detail::reject(kCollectionAttributionCodeVerifiedActualMissing,
                              "resolve 缺少已核验实际身份");
    }
    if (!isCanonicalCollectionTaskRef(*review.m_optResolvedTaskRef)) {
        return detail::reject(kCollectionAttributionCodeInvalidTaskRef,
                              "resolved 任务引用形状非法");
    }
    if (!isCanonicalCollectionOrderRef(*review.m_optResolvedOrderRef)) {
        return detail::reject(kCollectionAttributionCodeInvalidOrderRef,
                              "resolved 执行单引用形状非法");
    }
    if (review.m_optCreditTaskRef.has_value() &&
        !isCanonicalCollectionTaskRef(*review.m_optCreditTaskRef)) {
        return detail::reject(kCollectionAttributionCodeInvalidTaskRef,
                              "credit 任务引用形状非法");
    }

    const CollectionAttributionActualFacts &actual = *ctx.m_optVerifiedActual;
    std::string strCode;
    if (!detail::isActualFactsValid(actual, strCode)) {
        return detail::reject(strCode, "已核验实际事实或证据引用不完整");
    }

    const CollectionTaskAttributionScope *pTask = detail::findTaskScopeInList(
        ctx.m_vTaskScopes, *review.m_optResolvedTaskRef, strCode);
    if (pTask == nullptr) {
        return detail::reject(strCode.empty() ? kCollectionAttributionCodeResolvedUnavailable
                                              : strCode,
                              "resolved 任务引用不在固定视图中");
    }
    if (!detail::isTaskScopeValid(*pTask, strCode)) {
        return detail::reject(strCode, "resolved 任务范围不完整");
    }
    if (pTask->m_strProjectId != ctx.m_strAuthenticatedProjectId ||
        pTask->m_ref.m_strCollectionTaskId != ctx.m_strAuthenticatedCollectionTaskId) {
        return detail::reject(kCollectionAttributionCodeAuthenticatedScopeMismatch,
                              "resolved 任务不属于认证项目/任务");
    }
    const CollectionOrderAttributionScope *pOrder = detail::findOrderScopeInList(
        ctx.m_vOrderScopes, *review.m_optResolvedOrderRef, strCode);
    if (pOrder == nullptr) {
        return detail::reject(strCode.empty() ? kCollectionAttributionCodeResolvedUnavailable
                                              : strCode,
                              "resolved 执行单引用不在固定视图中");
    }
    if (!detail::isOrderScopeValid(*pOrder, strCode)) {
        return detail::reject(strCode, "resolved 执行单范围不完整");
    }
    if (pOrder->m_strProjectId != ctx.m_strAuthenticatedProjectId ||
        pOrder->m_taskRef.m_strCollectionTaskId !=
            ctx.m_strAuthenticatedCollectionTaskId) {
        return detail::reject(kCollectionAttributionCodeAuthenticatedScopeMismatch,
                              "resolved 执行单不属于认证项目/任务");
    }
    if (!(pOrder->m_taskRef == pTask->m_ref)) {
        return detail::reject(kCollectionAttributionCodeOrderTaskMismatch,
                              "resolved 执行单未绑定到 resolved 任务版本");
    }
    if (actual.m_strTaskId != pTask->m_strTaskId ||
        actual.m_strSceneId != pTask->m_strSceneId ||
        actual.m_strInstruction != pTask->m_strInstruction) {
        return detail::reject(kCollectionAttributionCodeActualScopeMismatch,
                              "已核验实际 task/scene/instruction 与真实任务不一致");
    }
    if (actual.m_strOperatorId != pOrder->m_strOperatorId) {
        return detail::reject(kCollectionAttributionCodeOperatorMismatch,
                              "已核验实际操作员与真实执行单不一致");
    }
    if (actual.m_strRobotId != pOrder->m_strRobotId) {
        return detail::reject(kCollectionAttributionCodeRobotMismatch,
                              "已核验实际机器人与真实执行单不一致");
    }
    if (!detail::sameTimeOrAfter(actual.m_strStartedAt, pTask->m_strConfirmedAt, strCode)) {
        return detail::reject(strCode.empty() ? kCollectionAttributionCodeStartBeforeTask
                                              : strCode,
                              "已核验开始时间早于真实任务确认");
    }
    if (!detail::sameTimeOrAfter(actual.m_strStartedAt, pOrder->m_strCreatedAt, strCode)) {
        return detail::reject(strCode.empty() ? kCollectionAttributionCodeStartBeforeOrder
                                              : strCode,
                              "已核验开始时间早于真实执行单创建");
    }

    bool bPinIdentityMatch = false;
    Json jsPins = Json::array();
    for (const CollectionAttributionSupportPin &pin : ctx.m_vSupportPins) {
        if (pin.m_strEpisodeId != actual.m_strEpisodeId ||
            pin.m_strSourceGroupId != actual.m_strSourceGroupId ||
            !(pin.m_taskRef == pTask->m_ref) || !(pin.m_orderRef == pOrder->m_ref)) {
            continue;
        }
        bPinIdentityMatch = true;
        if (!detail::isSupportPinValid(pin)) continue;
        jsPins.push_back(detail::supportPinJson(pin));
    }
    if (jsPins.empty()) {
        return detail::reject(bPinIdentityMatch ? kCollectionAttributionCodeInvalidSupportPin
                                                : kCollectionAttributionCodeSupportPinMissing,
                              "resolve 缺少与真实执行单匹配的服务端支撑 pin");
    }

    std::optional<CollectionTaskAttributionScope> optCreditTask;
    if (review.m_optCreditTaskRef.has_value()) {
        if (review.m_optCreditTaskRef->m_strCollectionTaskId !=
            ctx.m_strAuthenticatedCollectionTaskId) {
            return detail::reject(kCollectionAttributionCodeCrossTask,
                                  "credit_task_ref 不能跨认证 collection_task_id");
        }
        if (*review.m_optCreditTaskRef == pTask->m_ref) {
            optCreditTask = *pTask;
        } else {
            const CollectionTaskAttributionScope *pCredit = detail::findTaskScopeInList(
                ctx.m_vTaskScopes, *review.m_optCreditTaskRef, strCode);
            if (pCredit == nullptr) {
                return detail::reject(strCode.empty() ? kCollectionAttributionCodeCreditUnavailable
                                                      : strCode,
                                      "credit 任务引用不在固定视图中");
            }
            if (pCredit->m_strProjectId != ctx.m_strAuthenticatedProjectId ||
                pCredit->m_ref.m_strCollectionTaskId !=
                    ctx.m_strAuthenticatedCollectionTaskId) {
                return detail::reject(kCollectionAttributionCodeAuthenticatedScopeMismatch,
                                      "credit 任务不属于认证项目/任务");
            }
            const CollectionScopeEquivalence equivalence =
                compareCollectionAttributionScopes(*pTask, *pCredit);
            if (!equivalence.m_bEquivalent) {
                return detail::reject(equivalence.m_strCode, equivalence.m_strMessage);
            }
            if (equivalence.m_strKind != kCollectionAttributionEquivalenceTargetOnly ||
                pCredit->m_ref.m_u64Revision <= pTask->m_ref.m_u64Revision) {
                return detail::reject(kCollectionAttributionCodeCreditMismatch,
                                      "credit 目标不是更晚的同任务 target-only 等效修订");
            }
            const auto optTargetConfirmed = parseRfc3339(pCredit->m_strConfirmedAt);
            if (!optTargetConfirmed.has_value()) {
                return detail::reject(kCollectionAttributionCodeInvalidTime,
                                      "credit 任务确认时间不合法");
            }
            if (optDecisionAt.has_value() && *optDecisionAt < *optTargetConfirmed) {
                return detail::reject(kCollectionAttributionCodeDecisionBeforeTarget,
                                      "决定时间早于 credit 任务确认");
            }
            optCreditTask = *pCredit;
        }
    }

    Json jsResolved = {{"collection_task_ref", detail::taskRefJson(pTask->m_ref)},
                       {"execution_order_ref", detail::orderRefJson(pOrder->m_ref)},
                       {"task_id", pTask->m_strTaskId},
                       {"scene_id", pTask->m_strSceneId},
                       {"instruction", pTask->m_strInstruction},
                       {"binding", "verified_receipt"}};
    Json jsCredit = nullptr;
    if (optCreditTask.has_value()) {
        jsCredit = detail::taskRefJson(optCreditTask->m_ref);
    }

    CollectionAttributionResult result;
    result.m_eRule = CollectionAttributionRule::kAcceptedResolve;
    result.m_strCode = kCollectionAttributionCodeAccepted;
    result.m_jsDecisionEvent = {
        {"schema_version", 1},
        {"kind", "collection_verified_receipt_attribution_decision"},
        {"decision", kCollectionAttributionDecisionResolve},
        {"code", kCollectionAttributionCodeAccepted},
        {"reason", review.m_strReason},
        {"authenticated", std::move(jsAuthenticated)},
        {"original_reported", ctx.m_jsOriginalReported},
        {"verified_actual", detail::actualJson(actual)},
        {"resolved", std::move(jsResolved)},
        {"credit_task_ref", std::move(jsCredit)},
        {"support_pins", std::move(jsPins)}};
    return result;
}

}  // namespace sp::engine
