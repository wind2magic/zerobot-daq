/**
 * @file collection_attribution_unit.cpp
 * @brief 采集任务归属纠正纯规则的单测（header-only，无数据库/网络/时钟）。
 *
 * 夹具构造真实的固定引用、任务修订、执行单和已归一化实际事实，覆盖：
 *   - 关闭评审入口与拒绝客户端自填实际/合格/信用数量；
 *   - reported/original/actual/resolved/credit 分列且事件不含计数；
 *   - 同任务管理字段变更在已知依据下可跨版本，其余字段/来源/依据变化失败关闭；
 *   - 实际操作员/机器人必须与绑定的旧/新执行单一致；
 *   - 实际开始时间早于执行单时，后补 resolve/credit 不能伪造有效归属。
 */

#include <cstdint>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

#include "common/jsonutil.h"
#include "engine/collection_attribution.h"

namespace {

using sp::Json;
using namespace sp::engine;

int g_nChecks = 0;
int g_nFailures = 0;

void check(bool bOk, const std::string &strWhat) {
    ++g_nChecks;
    if (!bOk) {
        ++g_nFailures;
        std::cerr << "FAIL: " << strWhat << "\n";
    }
}

std::string hexText(char cChar, std::size_t nLength) {
    return std::string(nLength, cChar);
}

CollectionTaskFixedRef makeTaskRef(char cId, std::uint64_t u64Revision, char cSha) {
    return CollectionTaskFixedRef{hexText(cId, 32), u64Revision, hexText(cSha, 64)};
}

CollectionOrderFixedRef makeOrderRef(char cId, std::uint64_t u64Revision, char cSha) {
    return CollectionOrderFixedRef{hexText(cId, 32), u64Revision, hexText(cSha, 64)};
}

Json taskRefJson(const CollectionTaskFixedRef &ref) {
    return Json{{"collection_task_id", ref.m_strCollectionTaskId},
                {"revision", ref.m_u64Revision},
                {"sha256", ref.m_strSha256}};
}

Json orderRefJson(const CollectionOrderFixedRef &ref) {
    return Json{{"execution_order_id", ref.m_strExecutionOrderId},
                {"revision", ref.m_u64Revision},
                {"sha256", ref.m_strSha256}};
}

CollectionTaskAttributionScope makeScope(std::uint64_t u64Revision) {
    CollectionTaskAttributionScope scope;
    scope.m_ref = makeTaskRef('a', u64Revision, static_cast<char>('1' + u64Revision));
    scope.m_strProjectId = "project-1";
    scope.m_strTaskId = "pick_cup";
    scope.m_strSceneId = "table_01";
    scope.m_strInstruction = "pick cup and place it on the tray";
    scope.m_strContextBasis = "context:ctx-v1";
    scope.m_strAcceptanceBasis = "acceptance:human-v1";
    scope.m_strRequirementScopeSha256 = hexText('d', 64);
    scope.m_strSourceKind = "active_learning";
    scope.m_strPlanId = "plan-1";
    scope.m_u64PlanRevision = 1;
    scope.m_strPlanSha256 = hexText('e', 64);
    scope.m_strGroupTaskId = "pick_cup";
    scope.m_strGroupSceneId = "table_01";
    scope.m_u64TargetCount = 3;
    scope.m_u64PriorityOrder = 1;
    scope.m_strOwnerId = "owner_1";
    scope.m_strConfirmedAt = u64Revision == 1 ? "2026-10-15T08:00:00Z"
                                             : "2026-10-15T09:00:00Z";
    scope.m_strEquivalenceBasis =
        u64Revision == 1 ? std::string() : kCollectionAttributionBasisManagementOnly;
    return scope;
}

CollectionTaskAttributionScope makeManagementOnlyScope(std::uint64_t u64Revision) {
    CollectionTaskAttributionScope scope = makeScope(u64Revision);
    scope.m_u64TargetCount = 5;
    scope.m_u64PriorityOrder = 2;
    scope.m_strOwnerId = "owner_2";
    scope.m_strConfirmedAt = "2026-10-15T09:00:00Z";
    scope.m_strEquivalenceBasis = kCollectionAttributionBasisManagementOnly;
    return scope;
}

CollectionOrderAttributionScope makeOrder(const CollectionOrderFixedRef &ref,
                                          const CollectionTaskFixedRef &taskRef,
                                          const std::string &strRobot,
                                          const std::string &strCreatedAt) {
    CollectionOrderAttributionScope order;
    order.m_ref = ref;
    order.m_strProjectId = "project-1";
    order.m_taskRef = taskRef;
    order.m_strOperatorId = "operator_1";
    order.m_strRobotId = strRobot;
    order.m_strCreatedAt = strCreatedAt;
    return order;
}

CollectionAttributionActualFacts makeActual(const std::string &strStartedAt) {
    CollectionAttributionActualFacts actual;
    actual.m_strEpisodeId = "episode-1";
    actual.m_strSourceGroupId = hexText('f', 64);
    actual.m_artifact = CollectionArtifactFixedRef{"package-1", 1, hexText('b', 64),
                                                   "raw/episode-1.h5", hexText('c', 64)};
    actual.m_strTaskId = "pick_cup";
    actual.m_strSceneId = "table_01";
    actual.m_strInstruction = "pick cup and place it on the tray";
    actual.m_strOperatorId = "operator_1";
    actual.m_strRobotId = "robot_1";
    actual.m_strStartedAt = strStartedAt;
    return actual;
}

struct Fixture {
    CollectionTaskFixedRef oldRef;
    CollectionTaskFixedRef newRef;
    CollectionOrderFixedRef orderRef;
    CollectionTaskAttributionScope oldScope;
    CollectionTaskAttributionScope newScope;
    CollectionOrderAttributionScope order;
    CollectionAttributionContext ctx;
};

Fixture makeFixture(const std::string &strStartedAt = "2026-10-17T00:00:00Z") {
    Fixture fixture;
    fixture.oldRef = makeTaskRef('a', 1, '2');
    fixture.newRef = makeTaskRef('a', 2, '3');
    fixture.orderRef = makeOrderRef('b', 1, '4');
    fixture.oldScope = makeScope(1);
    fixture.newScope = makeManagementOnlyScope(2);
    fixture.order = makeOrder(fixture.orderRef, fixture.oldRef, "robot_1",
                              "2026-10-16T00:00:00Z");
    fixture.ctx.m_facts.m_reportedTaskRef = fixture.oldRef;
    fixture.ctx.m_facts.m_reportedOrderRef = fixture.orderRef;
    fixture.ctx.m_facts.m_actual = makeActual(strStartedAt);
    fixture.ctx.m_reportedTask = fixture.oldScope;
    fixture.ctx.m_reportedOrder = fixture.order;
    fixture.ctx.m_vTaskScopes.push_back(fixture.newScope);
    return fixture;
}

CollectionAttributionReview resolveReview(const CollectionTaskFixedRef &resolvedRef,
                                          std::optional<CollectionTaskFixedRef> optCredit) {
    CollectionAttributionReview review;
    review.m_eDecision = CollectionAttributionDecision::kResolve;
    review.m_strReason = "manual attribution review";
    review.m_optResolvedTaskRef = resolvedRef;
    review.m_optCreditTaskRef = std::move(optCredit);
    return review;
}

CollectionAttributionSupportPin makeSupportPin(
    const CollectionAttributionActualFacts &actual,
    const CollectionTaskFixedRef &taskRef, const CollectionOrderFixedRef &orderRef) {
    return CollectionAttributionSupportPin{actual.m_strEpisodeId,
                                           actual.m_strSourceGroupId,
                                           taskRef,
                                           orderRef,
                                           hexText('9', 64),
                                           "2026-10-18T00:00:00Z"};
}

bool hasDerivedKey(const Json &jsValue) {
    if (jsValue.is_object()) {
        for (const auto &item : jsValue.items()) {
            const std::string &strKey = item.key();
            if (strKey.find("count") != std::string::npos ||
                strKey.find("qualif") != std::string::npos) {
                return true;
            }
            if (hasDerivedKey(item.value())) return true;
        }
    } else if (jsValue.is_array()) {
        for (const Json &jsItem : jsValue) {
            if (hasDerivedKey(jsItem)) return true;
        }
    }
    return false;
}

void testCanonicalRefsAndClosedReview() {
    const CollectionTaskFixedRef goodTask = makeTaskRef('a', 1, '2');
    const CollectionOrderFixedRef goodOrder = makeOrderRef('b', 1, '3');
    check(isCanonicalCollectionTaskRef(goodTask), "固定任务引用：合法形状通过");
    check(isCanonicalCollectionOrderRef(goodOrder), "固定执行单引用：合法形状通过");
    check(!isCanonicalCollectionTaskRef(makeTaskRef('a', 0, '2')),
          "固定任务引用：修订 0 拒绝");
    check(!isCanonicalCollectionTaskRef(makeTaskRef('A', 1, '2')),
          "固定任务引用：大写 ID 拒绝");

    Json jsReview = {{"decision", "resolve"},
                     {"reason", "basis reviewed"},
                     {"resolved_task_ref", taskRefJson(goodTask)}};
    CollectionAttributionReviewParse parse = parseCollectionAttributionReview(jsReview);
    check(parse.m_bOk, "关闭评审入口：合法 resolve 通过");
    check(parse.m_review.m_eDecision == CollectionAttributionDecision::kResolve,
          "关闭评审入口：decision 解析");

    Json jsHold = {{"decision", "hold"}, {"reason", "waiting for evidence"}};
    check(parseCollectionAttributionReview(jsHold).m_bOk, "关闭评审入口：合法 hold 通过");

    Json jsNoCredit = {{"decision", "no_credit"}, {"reason", "duplicate source"}};
    check(parseCollectionAttributionReview(jsNoCredit).m_bOk,
          "关闭评审入口：合法 no_credit 通过");

    Json jsCount = jsReview;
    jsCount["qualified_count"] = 3;
    CollectionAttributionReviewParse countParse = parseCollectionAttributionReview(jsCount);
    check(!countParse.m_bOk, "关闭评审入口：客户端合格数拒绝");
    check(countParse.m_strCode == kCollectionAttributionCodeClientSuppliedDerived,
          "关闭评审入口：合格数稳定码");

    Json jsActualCount = jsReview;
    jsActualCount["actual_count"] = 3;
    check(parseCollectionAttributionReview(jsActualCount).m_strCode ==
              kCollectionAttributionCodeClientSuppliedDerived,
          "关闭评审入口：客户端实际数拒绝");

    Json jsActual = jsReview;
    jsActual["robot_id"] = "robot_2";
    check(parseCollectionAttributionReview(jsActual).m_strCode ==
              kCollectionAttributionCodeClientSuppliedDerived,
          "关闭评审入口：客户端实际机器人拒绝");

    Json jsQualification = jsReview;
    jsQualification["qualification"] = "qualified";
    check(parseCollectionAttributionReview(jsQualification).m_strCode ==
              kCollectionAttributionCodeClientSuppliedDerived,
          "关闭评审入口：客户端合格结论拒绝");

    Json jsCreditCount = jsReview;
    jsCreditCount["credit_count"] = 1;
    check(parseCollectionAttributionReview(jsCreditCount).m_strCode ==
              kCollectionAttributionCodeClientSuppliedDerived,
          "关闭评审入口：客户端信用数拒绝");

    Json jsUnknown = jsReview;
    jsUnknown["extra"] = true;
    check(parseCollectionAttributionReview(jsUnknown).m_strCode ==
              kCollectionAttributionCodeInvalidReviewField,
          "关闭评审入口：未知字段拒绝");

    Json jsBadRef = jsReview;
    jsBadRef["resolved_task_ref"]["revision"] = 0;
    check(parseCollectionAttributionReview(jsBadRef).m_strCode ==
              kCollectionAttributionCodeInvalidTaskRef,
          "关闭评审入口：非规范任务引用拒绝");

    Json jsExtraRefKey = jsReview;
    jsExtraRefKey["resolved_task_ref"]["extra"] = "x";
    check(parseCollectionAttributionReview(jsExtraRefKey).m_strCode ==
              kCollectionAttributionCodeInvalidTaskRef,
          "关闭评审入口：固定引用多字段拒绝");

    Json jsHoldRef = jsHold;
    jsHoldRef["resolved_task_ref"] = taskRefJson(goodTask);
    check(parseCollectionAttributionReview(jsHoldRef).m_strCode ==
              kCollectionAttributionCodeHoldHasResolution,
          "关闭评审入口：hold 携带 resolved 拒绝");

    Json jsNoCreditRef = jsNoCredit;
    jsNoCreditRef["credit_task_ref"] = taskRefJson(goodTask);
    check(parseCollectionAttributionReview(jsNoCreditRef).m_strCode ==
              kCollectionAttributionCodeNoCreditHasCredit,
          "关闭评审入口：no_credit 携带 credit 拒绝");

    Json jsResolveMissing = {{"decision", "resolve"}, {"reason", "missing ref"}};
    check(parseCollectionAttributionReview(jsResolveMissing).m_strCode ==
              kCollectionAttributionCodeResolveMissingRef,
          "关闭评审入口：resolve 缺少目标拒绝");

    Json jsOrderOnly = {{"decision", "resolve"},
                        {"reason", "order only"},
                        {"resolved_order_ref", orderRefJson(goodOrder)}};
    check(parseCollectionAttributionReview(jsOrderOnly).m_strCode ==
              kCollectionAttributionCodeResolvedOrderWithoutTask,
          "关闭评审入口：只有执行单引用拒绝");
}

void testScopeEquivalenceRules() {
    const CollectionTaskAttributionScope oldScope = makeScope(1);
    const CollectionTaskAttributionScope newScope = makeManagementOnlyScope(2);

    const CollectionScopeEquivalence accepted =
        compareCollectionAttributionScopes(oldScope, newScope);
    check(accepted.m_bEquivalent, "跨版本：管理字段差异在已知依据下通过");
    check(accepted.m_strKind == kCollectionAttributionEquivalenceTargetOnly,
          "跨版本：分类为 target-only 管理变更");

    const CollectionScopeEquivalence exact =
        compareCollectionAttributionScopes(newScope, newScope);
    check(exact.m_bEquivalent && exact.m_strKind == kCollectionAttributionEquivalenceExact,
          "同引用：精确等效");

    {
        CollectionTaskAttributionScope changed = oldScope;
        changed.m_u64TargetCount = 9;
        const CollectionScopeEquivalence result =
            compareCollectionAttributionScopes(oldScope, changed);
        check(!result.m_bEquivalent &&
                  result.m_strCode == kCollectionAttributionCodeScopeRefConflict,
              "同引用：范围内容不一致拒绝");
    }

    {
        CollectionTaskAttributionScope changed = newScope;
        changed.m_strTaskId = "other_task";
        changed.m_strGroupTaskId = "other_task";
        const CollectionScopeEquivalence result =
            compareCollectionAttributionScopes(oldScope, changed);
        check(!result.m_bEquivalent &&
                  result.m_strCode == kCollectionAttributionCodeScopeTaskMismatch,
              "跨版本：task_id 变化拒绝");
    }
    {
        CollectionTaskAttributionScope changed = newScope;
        changed.m_strSceneId = "other_scene";
        changed.m_strGroupSceneId = "other_scene";
        const CollectionScopeEquivalence result =
            compareCollectionAttributionScopes(oldScope, changed);
        check(!result.m_bEquivalent &&
                  result.m_strCode == kCollectionAttributionCodeScopeSceneMismatch,
              "跨版本：scene_id 变化拒绝");
    }
    {
        CollectionTaskAttributionScope changed = newScope;
        changed.m_strInstruction = "different instruction";
        const CollectionScopeEquivalence result =
            compareCollectionAttributionScopes(oldScope, changed);
        check(!result.m_bEquivalent &&
                  result.m_strCode == kCollectionAttributionCodeScopeInstructionMismatch,
              "跨版本：instruction 变化拒绝");
    }
    {
        CollectionTaskAttributionScope changed = newScope;
        changed.m_strRequirementScopeSha256 = hexText('c', 64);
        const CollectionScopeEquivalence result =
            compareCollectionAttributionScopes(oldScope, changed);
        check(!result.m_bEquivalent &&
                  result.m_strCode == kCollectionAttributionCodeScopeRequirementMismatch,
              "跨版本：非管理范围摘要变化拒绝");
    }
    {
        CollectionTaskAttributionScope changed = newScope;
        changed.m_strContextBasis = "context:ctx-v2";
        const CollectionScopeEquivalence result =
            compareCollectionAttributionScopes(oldScope, changed);
        check(!result.m_bEquivalent &&
                  result.m_strCode == kCollectionAttributionCodeScopeContextMismatch,
              "跨版本：上下文依据变化拒绝");
    }
    {
        CollectionTaskAttributionScope changed = newScope;
        changed.m_strAcceptanceBasis = "acceptance:human-v2";
        const CollectionScopeEquivalence result =
            compareCollectionAttributionScopes(oldScope, changed);
        check(!result.m_bEquivalent &&
                  result.m_strCode == kCollectionAttributionCodeScopeAcceptanceMismatch,
              "跨版本：验收依据变化拒绝");
    }
    {
        CollectionTaskAttributionScope changed = newScope;
        changed.m_ref.m_strCollectionTaskId = hexText('b', 32);
        const CollectionScopeEquivalence result =
            compareCollectionAttributionScopes(oldScope, changed);
        check(!result.m_bEquivalent &&
                  result.m_strCode == kCollectionAttributionCodeCrossTask,
              "跨版本：跨 collection_task_id 拒绝");
    }
    {
        CollectionTaskAttributionScope changed = newScope;
        changed.m_strPlanSha256 = hexText('f', 64);
        const CollectionScopeEquivalence result =
            compareCollectionAttributionScopes(oldScope, changed);
        check(!result.m_bEquivalent &&
                  result.m_strCode == kCollectionAttributionCodeSourcePinMismatch,
              "跨版本：AL 计划 pin 变化拒绝");
    }
    {
        CollectionTaskAttributionScope changed = newScope;
        changed.m_strEquivalenceBasis = "unknown_basis";
        const CollectionScopeEquivalence result =
            compareCollectionAttributionScopes(oldScope, changed);
        check(!result.m_bEquivalent &&
                  result.m_strCode == kCollectionAttributionCodeBasisUnknown,
              "跨版本：未知等效依据拒绝");
    }
    {
        CollectionTaskAttributionScope changed = newScope;
        changed.m_strEquivalenceBasis.clear();
        const CollectionScopeEquivalence result =
            compareCollectionAttributionScopes(oldScope, changed);
        check(!result.m_bEquivalent &&
                  result.m_strCode == kCollectionAttributionCodeBasisMissing,
              "跨版本：缺失等效依据拒绝");
    }
    {
        CollectionTaskAttributionScope changed = newScope;
        changed.m_strPlanId.clear();
        const CollectionScopeEquivalence result =
            compareCollectionAttributionScopes(oldScope, changed);
        check(!result.m_bEquivalent &&
                  result.m_strCode == kCollectionAttributionCodeSourcePinMissing,
              "跨版本：缺失来源 pin 拒绝");
    }
}

void testResolveCrossVersionAndEventSeparation() {
    Fixture fixture = makeFixture();
    const CollectionAttributionResult result =
        evaluateCollectionAttribution(fixture.ctx, resolveReview(fixture.newRef, std::nullopt));
    check(result.accepted(), "跨版本 resolve：接受");
    check(result.decision() == CollectionAttributionDecision::kResolve,
          "跨版本 resolve：决定为 resolve");
    check(result.m_strCode == kCollectionAttributionCodeAccepted, "跨版本 resolve：成功码");
    const Json &jsEvent = result.m_jsDecisionEvent;
    check(jsEvent["decision"] == kCollectionAttributionDecisionResolve,
          "事件：decision=resolve");
    check(jsEvent["reported"]["collection_task_ref"] == taskRefJson(fixture.oldRef),
          "事件：reported 任务引用独立");
    check(jsEvent["reported"]["execution_order_ref"] == orderRefJson(fixture.orderRef),
          "事件：reported 执行单引用独立");
    check(jsEvent["actual"]["episode_id"] == "episode-1", "事件：actual 事实独立");
    check(jsEvent["actual"]["robot_id"] == "robot_1", "事件：actual 机器人");
    check(jsEvent["resolved"]["collection_task_ref"]["revision"] == 2,
          "事件：resolved 指向新修订");
    check(jsEvent["resolved"]["equivalence"] == kCollectionAttributionEquivalenceTargetOnly,
          "事件：跨版本分类");
    check(jsEvent["credit_task_ref"].is_null(), "事件：未给出 credit 时为 null");
    check(jsEvent["original"].is_null(), "事件：无 original 时为 null");
    check(jsEvent["evidence"]["source_group_id"] == hexText('f', 64),
          "事件：稳定同源证据");
    check(!hasDerivedKey(jsEvent), "事件：不包含 count/qualification 字段");
}

void testManagementOnlyCreditAndOriginal() {
    Fixture fixture = makeFixture();
    fixture.ctx.m_facts.m_bOriginalAttributionPresent = true;
    fixture.ctx.m_facts.m_originalTaskRef = makeTaskRef('c', 1, '5');
    fixture.ctx.m_facts.m_originalOrderRef = makeOrderRef('d', 1, '6');
    const CollectionAttributionResult result = evaluateCollectionAttribution(
        fixture.ctx, resolveReview(fixture.oldRef, fixture.newRef));
    check(result.accepted(), "管理字段变更：resolved 旧引用 + credit 新修订接受");
    const Json &jsEvent = result.m_jsDecisionEvent;
    check(jsEvent["resolved"]["collection_task_ref"]["revision"] == 1,
          "管理字段变更：resolved 保留实际旧版本");
    check(jsEvent["credit_task_ref"]["revision"] == 2,
          "管理字段变更：credit 指向已知 target-only 新版本");
    check(jsEvent["original"]["collection_task_ref"]["collection_task_id"] ==
              hexText('c', 32),
          "事件：original 引用与 reported 分列");
    check(jsEvent["reported"]["collection_task_ref"]["collection_task_id"] ==
              hexText('a', 32),
          "事件：reported 不被 original 覆盖");
}

void testRejectMatrixThroughEvaluation() {
    {
        Fixture fixture = makeFixture();
        CollectionAttributionReview review = resolveReview(fixture.newRef, std::nullopt);
        review.m_optResolvedTaskRef = makeTaskRef('b', 2, '3');
        fixture.ctx.m_vTaskScopes.push_back(makeManagementOnlyScope(2));
        fixture.ctx.m_vTaskScopes.back().m_ref = *review.m_optResolvedTaskRef;
        const CollectionAttributionResult result =
            evaluateCollectionAttribution(fixture.ctx, review);
        check(!result.accepted() && result.m_strCode == kCollectionAttributionCodeCrossTask,
              "评估：跨任务 resolved 拒绝");
    }
    {
        Fixture fixture = makeFixture();
        CollectionTaskAttributionScope changed = fixture.newScope;
        changed.m_strTaskId = "other_task";
        changed.m_strGroupTaskId = "other_task";
        fixture.ctx.m_vTaskScopes.clear();
        fixture.ctx.m_vTaskScopes.push_back(changed);
        const CollectionAttributionResult result = evaluateCollectionAttribution(
            fixture.ctx, resolveReview(changed.m_ref, std::nullopt));
        check(!result.accepted() &&
                  result.m_strCode == kCollectionAttributionCodeScopeTaskMismatch,
              "评估：task_id 变化拒绝");
    }
    {
        Fixture fixture = makeFixture();
        CollectionTaskAttributionScope changed = fixture.newScope;
        changed.m_strPlanSha256 = hexText('f', 64);
        fixture.ctx.m_vTaskScopes.clear();
        fixture.ctx.m_vTaskScopes.push_back(changed);
        const CollectionAttributionResult result = evaluateCollectionAttribution(
            fixture.ctx, resolveReview(changed.m_ref, std::nullopt));
        check(!result.accepted() &&
                  result.m_strCode == kCollectionAttributionCodeSourcePinMismatch,
              "评估：来源 pin 变化拒绝");
    }
    {
        Fixture fixture = makeFixture();
        CollectionTaskAttributionScope changed = fixture.newScope;
        changed.m_strEquivalenceBasis = "unknown_basis";
        fixture.ctx.m_vTaskScopes.clear();
        fixture.ctx.m_vTaskScopes.push_back(changed);
        const CollectionAttributionResult result = evaluateCollectionAttribution(
            fixture.ctx, resolveReview(changed.m_ref, std::nullopt));
        check(!result.accepted() &&
                  result.m_strCode == kCollectionAttributionCodeBasisUnknown,
              "评估：未知依据拒绝");
    }
    {
        Fixture fixture = makeFixture();
        CollectionAttributionReview review =
            resolveReview(fixture.oldRef, makeTaskRef('b', 2, '3'));
        fixture.ctx.m_vTaskScopes.push_back(makeManagementOnlyScope(2));
        fixture.ctx.m_vTaskScopes.back().m_ref = *review.m_optCreditTaskRef;
        const CollectionAttributionResult result =
            evaluateCollectionAttribution(fixture.ctx, review);
        check(!result.accepted() && result.m_strCode == kCollectionAttributionCodeCrossTask,
              "评估：跨任务 credit 拒绝");
    }
}

void testRobotIdentityAndTiming() {
    {
        Fixture fixture = makeFixture();
        fixture.ctx.m_facts.m_actual.m_strRobotId = "robot_fake";
        const CollectionAttributionResult result =
            evaluateCollectionAttribution(fixture.ctx, resolveReview(fixture.oldRef, std::nullopt));
        check(!result.accepted() &&
                  result.m_strCode == kCollectionAttributionCodeRobotMismatch,
              "身份：伪造旧执行单机器人拒绝");
    }
    {
        Fixture fixture = makeFixture();
        const CollectionOrderFixedRef newOrderRef = makeOrderRef('e', 1, '7');
        fixture.ctx.m_vOrderScopes.push_back(
            makeOrder(newOrderRef, fixture.oldRef, "robot_2", "2026-10-16T00:00:00Z"));
        CollectionAttributionReview review = resolveReview(fixture.oldRef, std::nullopt);
        review.m_optResolvedOrderRef = newOrderRef;
        const CollectionAttributionResult result =
            evaluateCollectionAttribution(fixture.ctx, review);
        check(!result.accepted() &&
                  result.m_strCode == kCollectionAttributionCodeRobotMismatch,
              "身份：伪造新执行单机器人拒绝");
    }
    {
        Fixture fixture = makeFixture("2026-10-15T12:00:00Z");
        CollectionAttributionReview review = resolveReview(fixture.oldRef, fixture.newRef);
        review.m_strReason = "late correction after the attempt was reported";
        const CollectionAttributionResult result =
            evaluateCollectionAttribution(fixture.ctx, review);
        check(!result.accepted() &&
                  result.m_strCode == kCollectionAttributionCodeStartBeforeOrder,
              "时间：开始早于执行单，后补 resolve/credit 不能伪造归属");
    }
    {
        Fixture fixture = makeFixture("2026-10-14T00:00:00Z");
        const CollectionAttributionResult result =
            evaluateCollectionAttribution(fixture.ctx, resolveReview(fixture.oldRef, std::nullopt));
        check(!result.accepted() &&
                  result.m_strCode == kCollectionAttributionCodeStartBeforeTask,
              "时间：开始早于任务确认拒绝");
    }
    {
        Fixture fixture = makeFixture("2026-10-16T12:00:00Z");
        const CollectionOrderFixedRef lateOrderRef = makeOrderRef('e', 1, '7');
        fixture.ctx.m_vOrderScopes.push_back(makeOrder(
            lateOrderRef, fixture.oldRef, "robot_1", "2026-10-16T13:00:00Z"));
        CollectionAttributionReview review = resolveReview(fixture.oldRef, std::nullopt);
        review.m_optResolvedOrderRef = lateOrderRef;
        const CollectionAttributionResult result =
            evaluateCollectionAttribution(fixture.ctx, review);
        check(!result.accepted() &&
                  result.m_strCode == kCollectionAttributionCodeStartBeforeOrder,
              "时间：resolved 真实执行单晚于实际开始，不得追溯签发");
    }
}

void testCrossVersionTimingAndTargetConfirmation() {
    Fixture fixture = makeFixture("2026-10-16T12:00:00Z");
    CollectionTaskAttributionScope target = makeManagementOnlyScope(2);
    target.m_strConfirmedAt = "2026-10-17T00:00:00Z";
    fixture.ctx.m_vTaskScopes.clear();
    fixture.ctx.m_vTaskScopes.push_back(target);
    fixture.ctx.m_strDecisionAt = "2026-10-18T00:00:00Z";

    {
        // r1 实际开始晚于原任务确认/原执行单创建，但早于等价 r2 激活；
        // 显式当前 credit 决定且决定时间晚于 r2 确认时应接受。
        const CollectionAttributionResult result = evaluateCollectionAttribution(
            fixture.ctx, resolveReview(fixture.oldRef, target.m_ref));
        check(result.accepted(), "跨版本时间：r1 采集早于 r2 激活仍可 credit");
        check(result.m_jsDecisionEvent["credit_task_ref"]["revision"] == 2,
              "跨版本时间：credit 指向 r2");
        check(result.m_jsDecisionEvent["resolved"]["collection_task_ref"]["revision"] == 1,
              "跨版本时间：resolved 保留真实 r1");
    }
    {
        const CollectionAttributionResult result = evaluateCollectionAttribution(
            fixture.ctx, resolveReview(target.m_ref, std::nullopt));
        check(result.accepted(), "跨版本时间：resolved 指向 r2 仍可接受");
        check(result.m_jsDecisionEvent["resolved"]["equivalence"] ==
                  kCollectionAttributionEquivalenceTargetOnly,
              "跨版本时间：resolved 分类为 target-only");
    }
    {
        Fixture decisionBefore = fixture;
        decisionBefore.ctx.m_strDecisionAt = "2026-10-16T18:00:00Z";
        const CollectionAttributionResult result = evaluateCollectionAttribution(
            decisionBefore.ctx, resolveReview(fixture.oldRef, target.m_ref));
        check(!result.accepted() &&
                  result.m_strCode == kCollectionAttributionCodeDecisionBeforeTarget,
              "跨版本时间：决定时间早于 r2 确认拒绝");
    }
    {
        Fixture noDecision = fixture;
        noDecision.ctx.m_strDecisionAt.clear();
        const CollectionAttributionResult result = evaluateCollectionAttribution(
            noDecision.ctx, resolveReview(fixture.oldRef, target.m_ref));
        check(result.accepted(),
              "跨版本时间：未提供决定时间时由 apply 前置条件保证");
    }
    {
        Fixture invalidTarget = fixture;
        invalidTarget.ctx.m_vTaskScopes.clear();
        CollectionTaskAttributionScope bad = target;
        bad.m_strConfirmedAt = "not-a-time";
        invalidTarget.ctx.m_vTaskScopes.push_back(bad);
        const CollectionAttributionResult result = evaluateCollectionAttribution(
            invalidTarget.ctx, resolveReview(fixture.oldRef, bad.m_ref));
        check(!result.accepted() &&
                  result.m_strCode == kCollectionAttributionCodeInvalidTime,
              "跨版本时间：目标确认时间非法拒绝");
    }
}

void testVerifiedReceiptCorrectionPath() {
    const CollectionTaskFixedRef taskRef = makeTaskRef('a', 1, '2');
    const CollectionOrderFixedRef orderRef = makeOrderRef('b', 1, '4');
    const CollectionTaskAttributionScope task = makeScope(1);
    const CollectionOrderAttributionScope order =
        makeOrder(orderRef, taskRef, "robot_1", "2026-10-16T00:00:00Z");

    const auto makeContext = [&]() {
        CollectionVerifiedReceiptContext ctx;
        ctx.m_jsOriginalReported = Json{
            {"collection_task_ref",
             Json{{"collection_task_id", hexText('f', 32)},
                  {"revision", 9},
                  {"sha256", hexText('0', 64)}}},
            {"robot_id", "wrong_robot_from_receipt"}};
        ctx.m_strAuthenticatedProjectId = "project-1";
        ctx.m_strAuthenticatedCollectionTaskId = taskRef.m_strCollectionTaskId;
        ctx.m_optVerifiedActual = makeActual("2026-10-17T00:00:00Z");
        ctx.m_vTaskScopes.push_back(task);
        ctx.m_vOrderScopes.push_back(order);
        ctx.m_vSupportPins.push_back(
            makeSupportPin(*ctx.m_optVerifiedActual, taskRef, orderRef));
        ctx.m_strDecisionAt = "2026-10-18T00:00:00Z";
        return ctx;
    };
    const auto makeResolveReview = [&]() {
        CollectionAttributionReview review = resolveReview(taskRef, std::nullopt);
        review.m_optResolvedOrderRef = orderRef;
        return review;
    };

    {
        CollectionVerifiedReceiptContext ctx = makeContext();
        const Json jsOriginalBefore = ctx.m_jsOriginalReported;
        const std::string strEpisodeBefore = ctx.m_optVerifiedActual->m_strEpisodeId;
        const std::string strRobotBefore = ctx.m_optVerifiedActual->m_strRobotId;
        const std::string strStartedBefore = ctx.m_optVerifiedActual->m_strStartedAt;
        const CollectionAttributionResult result =
            evaluateVerifiedReceiptAttribution(ctx, makeResolveReview());
        check(result.accepted(), "已核验纠正：reported 错误仍按真实执行单 resolve");
        const Json &jsEvent = result.m_jsDecisionEvent;
        check(jsEvent["kind"] == "collection_verified_receipt_attribution_decision",
              "已核验纠正：独立事件类型");
        check(jsEvent["original_reported"] == jsOriginalBefore,
              "已核验纠正：原始 reported JSON 原样留痕");
        check(jsEvent["verified_actual"]["episode_id"] == "episode-1",
              "已核验纠正：事件记录独立实际身份");
        check(jsEvent["resolved"]["execution_order_ref"] == orderRefJson(orderRef),
              "已核验纠正：resolved 使用真实执行单");
        check(jsEvent["credit_task_ref"].is_null(),
              "已核验纠正：未显式 credit 时不自动计数");
        check(jsEvent["support_pins"].size() == 1, "已核验纠正：保留匹配支撑 pin");
        check(!hasDerivedKey(jsEvent), "已核验纠正：事件不含计数/合格字段");
        check(ctx.m_jsOriginalReported == jsOriginalBefore,
              "已核验纠正：不修改原始 reported JSON");
        check(ctx.m_optVerifiedActual->m_strEpisodeId == strEpisodeBefore &&
                  ctx.m_optVerifiedActual->m_strRobotId == strRobotBefore &&
                  ctx.m_optVerifiedActual->m_strStartedAt == strStartedBefore,
              "已核验纠正：不修改已核验实际事实");
    }
    {
        CollectionVerifiedReceiptContext ctx = makeContext();
        ctx.m_jsOriginalReported = Json(nullptr);
        const CollectionAttributionResult result =
            evaluateVerifiedReceiptAttribution(ctx, makeResolveReview());
        check(result.accepted() && result.m_jsDecisionEvent["original_reported"].is_null(),
              "已核验纠正：reported 缺失为 null 仍可纠正");
    }
    {
        CollectionVerifiedReceiptContext ctx = makeContext();
        ctx.m_optVerifiedActual->m_strRobotId = "robot_2";
        const CollectionAttributionResult result =
            evaluateVerifiedReceiptAttribution(ctx, makeResolveReview());
        check(!result.accepted() &&
                  result.m_strCode == kCollectionAttributionCodeRobotMismatch,
              "已核验纠正：实际机器人与真实执行单不符拒绝");
    }
    {
        CollectionVerifiedReceiptContext ctx = makeContext();
        ctx.m_vSupportPins.clear();
        const CollectionAttributionResult result =
            evaluateVerifiedReceiptAttribution(ctx, makeResolveReview());
        check(!result.accepted() &&
                  result.m_strCode == kCollectionAttributionCodeSupportPinMissing,
              "已核验纠正：缺少支撑 pin 拒绝");
    }
    {
        CollectionVerifiedReceiptContext ctx = makeContext();
        ctx.m_vSupportPins.front().m_strEvidenceSha256 = "bad";
        const CollectionAttributionResult result =
            evaluateVerifiedReceiptAttribution(ctx, makeResolveReview());
        check(!result.accepted() &&
                  result.m_strCode == kCollectionAttributionCodeInvalidSupportPin,
              "已核验纠正：非法支撑 pin 拒绝");
    }
    {
        CollectionVerifiedReceiptContext ctx = makeContext();
        CollectionAttributionReview review = makeResolveReview();
        review.m_optResolvedOrderRef = makeOrderRef('e', 1, '7');
        const CollectionAttributionResult result =
            evaluateVerifiedReceiptAttribution(ctx, review);
        check(!result.accepted() &&
                  result.m_strCode == kCollectionAttributionCodeResolvedUnavailable,
              "已核验纠正：猜测的 resolved 执行单拒绝");
    }
    {
        CollectionVerifiedReceiptContext ctx = makeContext();
        const CollectionOrderFixedRef otherOrderRef = makeOrderRef('e', 1, '7');
        ctx.m_vOrderScopes.push_back(makeOrder(otherOrderRef, makeTaskRef('a', 2, '3'),
                                               "robot_1", "2026-10-16T00:00:00Z"));
        CollectionAttributionReview review = makeResolveReview();
        review.m_optResolvedOrderRef = otherOrderRef;
        const CollectionAttributionResult result =
            evaluateVerifiedReceiptAttribution(ctx, review);
        check(!result.accepted() &&
                  result.m_strCode == kCollectionAttributionCodeOrderTaskMismatch,
              "已核验纠正：resolved 执行单绑定其他任务版本拒绝");
    }
    {
        CollectionVerifiedReceiptContext ctx = makeContext();
        CollectionTaskAttributionScope foreign = makeScope(1);
        foreign.m_ref = makeTaskRef('c', 1, '5');
        foreign.m_strProjectId = "project-2";
        ctx.m_vTaskScopes.push_back(foreign);
        CollectionAttributionReview review = resolveReview(foreign.m_ref, std::nullopt);
        review.m_optResolvedOrderRef = orderRef;
        const CollectionAttributionResult result =
            evaluateVerifiedReceiptAttribution(ctx, review);
        check(!result.accepted() &&
                  result.m_strCode == kCollectionAttributionCodeAuthenticatedScopeMismatch,
              "已核验纠正：不按错误 reported 元数据跨认证项目/任务");
    }
    {
        CollectionVerifiedReceiptContext ctx = makeContext();
        const CollectionTaskAttributionScope active = makeManagementOnlyScope(2);
        ctx.m_vTaskScopes.push_back(active);
        const CollectionAttributionResult result =
            evaluateVerifiedReceiptAttribution(ctx, makeResolveReview());
        check(result.accepted() &&
                  result.m_jsDecisionEvent["credit_task_ref"].is_null(),
              "已核验纠正：存在等效活动修订但不自动 credit");
    }
    {
        CollectionVerifiedReceiptContext ctx = makeContext();
        const CollectionTaskAttributionScope active = makeManagementOnlyScope(2);
        ctx.m_vTaskScopes.push_back(active);
        CollectionAttributionReview review = resolveReview(taskRef, active.m_ref);
        review.m_optResolvedOrderRef = orderRef;
        const CollectionAttributionResult result =
            evaluateVerifiedReceiptAttribution(ctx, review);
        check(result.accepted() &&
                  result.m_jsDecisionEvent["credit_task_ref"]["revision"] == 2,
              "已核验纠正：显式同任务 target-only 等效 credit 通过");
    }
    {
        CollectionVerifiedReceiptContext ctx;
        ctx.m_strAuthenticatedProjectId = "project-1";
        ctx.m_strAuthenticatedCollectionTaskId = taskRef.m_strCollectionTaskId;
        CollectionAttributionReview review;
        review.m_eDecision = CollectionAttributionDecision::kHold;
        review.m_strReason = "no verified binding yet";
        const CollectionAttributionResult result =
            evaluateVerifiedReceiptAttribution(ctx, review);
        check(result.accepted() &&
                  result.m_eRule == CollectionAttributionRule::kAcceptedHold &&
                  result.m_jsDecisionEvent["credit_task_ref"].is_null() &&
                  result.m_jsDecisionEvent["verified_actual"].is_null(),
              "已核验纠正：无 verified binding 时 hold 可接受且不计");
    }
    {
        CollectionVerifiedReceiptContext ctx;
        ctx.m_strAuthenticatedProjectId = "project-1";
        ctx.m_strAuthenticatedCollectionTaskId = taskRef.m_strCollectionTaskId;
        CollectionAttributionReview review;
        review.m_eDecision = CollectionAttributionDecision::kNoCredit;
        review.m_strReason = "binding conflict, no credit";
        const CollectionAttributionResult result =
            evaluateVerifiedReceiptAttribution(ctx, review);
        check(result.accepted() &&
                  result.m_eRule == CollectionAttributionRule::kAcceptedNoCredit &&
                  result.m_jsDecisionEvent["credit_task_ref"].is_null(),
              "已核验纠正：无 verified binding 时 no_credit 可接受且不计");
    }
}

void testHoldNoCreditAndInvalidFacts() {
    {
        Fixture fixture = makeFixture();
        CollectionAttributionReview review;
        review.m_eDecision = CollectionAttributionDecision::kHold;
        review.m_strReason = "waiting for evidence";
        const CollectionAttributionResult result =
            evaluateCollectionAttribution(fixture.ctx, review);
        check(result.accepted() &&
                  result.m_eRule == CollectionAttributionRule::kAcceptedHold,
              "hold：接受但保持待定");
        check(result.m_jsDecisionEvent["resolved"].is_null() &&
                  result.m_jsDecisionEvent["credit_task_ref"].is_null(),
              "hold：不产生 resolved/credit 引用");
    }
    {
        Fixture fixture = makeFixture();
        CollectionAttributionFacts missing = fixture.ctx.m_facts;
        missing.m_reportedTaskRef = CollectionTaskFixedRef{};
        fixture.ctx.m_facts = missing;
        CollectionAttributionReview review;
        review.m_eDecision = CollectionAttributionDecision::kHold;
        review.m_strReason = "receipt reference missing";
        const CollectionAttributionResult result =
            evaluateCollectionAttribution(fixture.ctx, review);
        check(!result.accepted() &&
                  result.m_strCode == kCollectionAttributionCodeInvalidTaskRef &&
                  result.m_jsDecisionEvent.empty(),
              "hold：缺失 reported 引用仍失败关闭，不虚构 original facts");
    }
    {
        Fixture fixture = makeFixture();
        CollectionAttributionReview review;
        review.m_eDecision = CollectionAttributionDecision::kNoCredit;
        review.m_strReason = "duplicate source";
        const CollectionAttributionResult result =
            evaluateCollectionAttribution(fixture.ctx, review);
        check(result.accepted() &&
                  result.m_eRule == CollectionAttributionRule::kAcceptedNoCredit,
              "no_credit：接受");
        check(result.m_jsDecisionEvent["decision"] ==
                  kCollectionAttributionDecisionNoCredit,
              "no_credit：事件决定");
        check(result.m_jsDecisionEvent["credit_task_ref"].is_null(),
              "no_credit：不生成 credit 引用");
    }
    {
        Fixture fixture = makeFixture();
        fixture.ctx.m_facts.m_actual.m_strEpisodeId.clear();
        const CollectionAttributionResult result =
            evaluateCollectionAttribution(fixture.ctx, resolveReview(fixture.oldRef, std::nullopt));
        check(!result.accepted() &&
                  result.m_strCode == kCollectionAttributionCodeInvalidActual,
              "事实：缺少稳定 episode 身份拒绝");
    }
    {
        Fixture fixture = makeFixture();
        fixture.ctx.m_facts.m_actual.m_strSourceGroupId = "not-a-sha";
        const CollectionAttributionResult result =
            evaluateCollectionAttribution(fixture.ctx, resolveReview(fixture.oldRef, std::nullopt));
        check(!result.accepted() &&
                  result.m_strCode == kCollectionAttributionCodeInvalidActual,
              "事实：非法同源摘要拒绝");
    }
    {
        Fixture fixture = makeFixture();
        fixture.ctx.m_facts.m_actual.m_artifact.m_strSha256 = "bad";
        const CollectionAttributionResult result =
            evaluateCollectionAttribution(fixture.ctx, resolveReview(fixture.oldRef, std::nullopt));
        check(!result.accepted() &&
                  result.m_strCode == kCollectionAttributionCodeInvalidArtifactRef,
              "证据：非法 artifact 摘要拒绝");
    }
    {
        Fixture fixture = makeFixture();
        fixture.ctx.m_facts.m_actual.m_strStartedAt = "not-a-time";
        const CollectionAttributionResult result =
            evaluateCollectionAttribution(fixture.ctx, resolveReview(fixture.oldRef, std::nullopt));
        check(!result.accepted() &&
                  result.m_strCode == kCollectionAttributionCodeInvalidTime,
              "时间：非法开始时间拒绝");
    }
    {
        Fixture fixture = makeFixture();
        fixture.ctx.m_facts.m_bOriginalAttributionPresent = true;
        fixture.ctx.m_facts.m_originalTaskRef = makeTaskRef('c', 0, '5');
        fixture.ctx.m_facts.m_originalOrderRef = makeOrderRef('d', 1, '6');
        const CollectionAttributionResult result =
            evaluateCollectionAttribution(fixture.ctx, resolveReview(fixture.oldRef, std::nullopt));
        check(!result.accepted() &&
                  result.m_strCode == kCollectionAttributionCodeInvalidOriginal,
              "事实：非法 original 归属拒绝");
    }
}

void testBindingMismatchAndNoMutation() {
    {
        Fixture fixture = makeFixture();
        CollectionAttributionContext changed = fixture.ctx;
        changed.m_reportedOrder.m_taskRef = fixture.newRef;
        const CollectionAttributionResult result =
            evaluateCollectionAttribution(changed, resolveReview(fixture.oldRef, std::nullopt));
        check(!result.accepted() &&
                  result.m_strCode == kCollectionAttributionCodeOrderTaskMismatch,
              "绑定：执行单未绑定 reported 任务版本拒绝");
    }
    {
        Fixture fixture = makeFixture();
        CollectionAttributionContext changed = fixture.ctx;
        changed.m_facts.m_actual.m_strSceneId = "other_scene";
        const CollectionAttributionResult result =
            evaluateCollectionAttribution(changed, resolveReview(fixture.oldRef, std::nullopt));
        check(!result.accepted() &&
                  result.m_strCode == kCollectionAttributionCodeActualScopeMismatch,
              "绑定：实际场景与任务范围不一致拒绝");
    }
    {
        Fixture fixture = makeFixture();
        const std::string strEpisodeBefore = fixture.ctx.m_facts.m_actual.m_strEpisodeId;
        const std::string strStartedBefore = fixture.ctx.m_facts.m_actual.m_strStartedAt;
        (void)evaluateCollectionAttribution(fixture.ctx,
                                            resolveReview(fixture.newRef, std::nullopt));
        check(fixture.ctx.m_facts.m_actual.m_strEpisodeId == strEpisodeBefore &&
                  fixture.ctx.m_facts.m_actual.m_strStartedAt == strStartedBefore,
              "纯 helper：不修改输入实际事实");
    }
}

}  // namespace

int main() {
    testCanonicalRefsAndClosedReview();
    testScopeEquivalenceRules();
    testResolveCrossVersionAndEventSeparation();
    testManagementOnlyCreditAndOriginal();
    testRejectMatrixThroughEvaluation();
    testRobotIdentityAndTiming();
    testCrossVersionTimingAndTargetConfirmation();
    testVerifiedReceiptCorrectionPath();
    testHoldNoCreditAndInvalidFacts();
    testBindingMismatchAndNoMutation();

    std::cout << "采集任务归属规则：" << g_nChecks << " 项检查，失败 " << g_nFailures
              << " 项\n";
    return g_nFailures == 0 ? 0 : 1;
}
