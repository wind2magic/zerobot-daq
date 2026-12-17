/**
 * @file recollection_rules_unit.cpp
 * @brief 复采预览纯规则核心的确定性 / 保守性单测。
 *
 * 用例使用与 `recollection_evidence.cpp` 相同的归一化形状：来源/批次字段是 ID 数组，
 * 案例带稳定 locator，消费条目带正抽样暴露。不启动引擎、不访问网络/时钟。
 */

#include <cstddef>
#include <cstdint>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

#include "common/jsonutil.h"
#include "engine/recollection_rules.h"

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

std::string hexDigest(char chFill) { return std::string(64, chFill); }

Json evalConfig(char chFill = 'a') {
    return {{"package_id", "eval-config"},
            {"version", 1},
            {"manifest_digest", hexDigest('d')},
            {"path", "evaluation-config.json"},
            {"sha256", hexDigest(chFill)}};
}

Json ids(const std::string &strPrefix, std::size_t nCount) {
    Json jsOut = Json::array();
    for (std::size_t nIndex = 0; nIndex < nCount; ++nIndex) {
        jsOut.push_back(strPrefix + "-" + std::to_string(nIndex));
    }
    return jsOut;
}

Json stringArray(const std::vector<std::string> &vValues) {
    Json jsOut = Json::array();
    for (const std::string &strValue : vValues) jsOut.push_back(strValue);
    return jsOut;
}

Json evidenceRef(const std::string &strId, const std::string &strKind) {
    return {{"path", "evidence/" + strId + ".json"},
            {"sha256", hexDigest('e')},
            {"kind", strKind},
            {"byte_validation", "passed"}};
}

Json caseJson(const std::string &strCaseId, const std::string &strSource,
              const std::string &strResult) {
    return {{"case_id", strCaseId},
            {"episode_id", "ep-" + strSource},
            {"source_group_id", strSource},
            {"collection_batch_id", "batch-" + strSource},
            {"result", strResult},
            {"reason", ""},
            {"failure_codes", strResult == "fail" ? Json::array({"grasp_miss"})
                                                   : Json::array()},
            {"metrics", Json::object()},
            {"locator", {{"kind", "episode_window"}, {"start_us", 0}, {"end_us", 1000}}},
            {"evidence_refs", Json::array({evidenceRef(strCaseId, "evaluation_case_evidence")})}};
}

Json consumed(const std::string &strSource, std::uint64_t u64Exposures = 1) {
    return {{"episode_id", "ep-" + strSource},
            {"source_group_id", strSource},
            {"collection_batch_id", "batch-" + strSource},
            {"episode_ref", {{"episode_id", "ep-" + strSource}}},
            {"input_roles", Json::array({"ACTION_TARGET"})},
            {"sampling_exposures", u64Exposures},
            {"annotation_ref", {{"annotation_id", "ann-" + strSource}}},
            {"windows", Json::array()}};
}

Json evidenceGroup(const std::string &strTaskId, const std::string &strSceneId,
                   std::size_t nExpected, std::size_t nValid, std::size_t nFailed,
                   std::size_t nBatches, const std::vector<std::string> &vConsumed,
                   bool bSamplingIssues = false) {
    Json jsConsumed = Json::array();
    for (const std::string &strSource : vConsumed) {
        jsConsumed.push_back(consumed(strSource));
    }
    Json jsCases = Json::array({caseJson("case-1", "expected-0", "fail"),
                                caseJson("case-2", "expected-1", "pass")});
    return {{"task_id", strTaskId},
            {"scene_id", strSceneId},
            {"expected_sources", ids("expected", nExpected)},
            {"valid_sources", ids("expected", nValid)},
            {"failed_sources", ids("expected", nFailed)},
            {"valid_batches", ids("batch", nBatches)},
            {"case_ids", Json::array({"case-1", "case-2"})},
            {"failure_codes", Json::array({"grasp_miss"})},
            {"consumed", jsConsumed},
            {"sampling_issues", bSamplingIssues},
            {"cases", jsCases}};
}

Json evidence(bool bComplete, const std::vector<std::string> &vReasons,
              const Json &jsGroups) {
    return {{"complete", bComplete},
            {"reasons", stringArray(vReasons)},
            {"checkpoint_ref",
             {{"run_id", "run-1"}, {"attempt_id", "attempt-1"}, {"step", 1000}}},
            {"groups", jsGroups},
            {"evidence_refs",
             Json::array({evidenceRef("feedback", "evaluation_feedback"),
                          evidenceRef("config", "evaluation_config")})},
            {"evaluation",
             {{"evaluation_id", "eval-1"},
              {"dataset_role", "validation"},
              {"val_source_count", 20}}},
            {"training",
             {{"segment_count", 1}, {"consumed_source_group_count", 4}}},
            {"evaluation_config_ref", evalConfig()}};
}

Json policyGroup(const std::string &strTaskId, const std::string &strSceneId,
                 std::uint64_t u64MinSources = 20, std::uint64_t u64MinBatches = 5,
                 std::uint64_t u64CoverageBps = 10000,
                 std::uint64_t u64WeakBps = 2500,
                 std::uint64_t u64Target = 12, std::uint64_t u64MaxNew = 4,
                 const std::string &strInstruction = "采集完整成功示范",
                 const Json &jsConfig = evalConfig()) {
    return {{"task_id", strTaskId},
            {"scene_id", strSceneId},
            {"evaluation_config_ref", jsConfig},
            {"min_valid_sources", u64MinSources},
            {"min_valid_batches", u64MinBatches},
            {"min_conclusion_coverage_bps", u64CoverageBps},
            {"weak_failure_rate_bps", u64WeakBps},
            {"training_coverage_target", u64Target},
            {"max_new_qualified", u64MaxNew},
            {"instruction", strInstruction}};
}

Json policy(const Json &jsGroups) {
    return {{"schema_version", 1}, {"groups", jsGroups}};
}

Json inventoryCandidate(const std::string &strSource) {
    return {{"episode_id", "ep-" + strSource},
            {"source_group_id", strSource},
            {"collection_batch_id", "batch-" + strSource},
            {"usage_status", "not_used"},
            {"reason", "approved_unused_source_deduplicated"}};
}

Json inventoryGroup(const std::string &strTaskId, const std::string &strSceneId,
                    const std::string &strStatus,
                    const std::vector<std::string> &vSelected,
                    const std::vector<std::string> &vReuse,
                    bool bActiveRecollection = false,
                    const std::vector<std::string> &vExclusions = {}) {
    Json jsSelected = Json::array();
    for (const std::string &strSource : vSelected) {
        jsSelected.push_back(inventoryCandidate(strSource));
    }
    Json jsReuse = Json::array();
    for (const std::string &strSource : vReuse) {
        jsReuse.push_back(inventoryCandidate(strSource));
    }
    Json jsExclusions = Json::array();
    for (const std::string &strSource : vExclusions) {
        jsExclusions.push_back({{"source_group_id", strSource}, {"reason", "reserved"}});
    }
    return {{"task_id", strTaskId},
            {"scene_id", strSceneId},
            {"status", strStatus},
            {"selected", jsSelected},
            {"exclusions", jsExclusions},
            {"reuse_recommendations", jsReuse},
            {"active_recollection", bActiveRecollection}};
}

Json basis(const std::string &strProject = "project-a") {
    return {{"project_id", strProject},
            {"request_pins",
             {{"feedback_id", "feedback-1"}, {"revision", 1}, {"inventory_id", "inv-1"}}},
            {"inventory_guard_digest", hexDigest('1')},
            {"feedback_guard_digest", hexDigest('2')}};
}

const Json &firstGroup(const EngineResult &result) {
    static const Json jsEmpty = Json::object();
    if (!result.m_jsBody.contains("groups") || !result.m_jsBody["groups"].is_array() ||
        result.m_jsBody["groups"].empty()) {
        return jsEmpty;
    }
    return result.m_jsBody["groups"][0];
}

bool hasReason(const Json &jsGroup, const std::string &strReason) {
    if (!jsGroup.contains("reason_codes") || !jsGroup["reason_codes"].is_array()) return false;
    for (const Json &jsReason : jsGroup["reason_codes"]) {
        if (jsReason.is_string() && jsReason.get<std::string>() == strReason) return true;
    }
    return false;
}

std::uint64_t countOf(const Json &jsGroup, const std::string &strKey) {
    if (!jsGroup.contains("counts") || !jsGroup["counts"].is_object()) return 0;
    const Json &jsCounts = jsGroup["counts"];
    if (!jsCounts.contains(strKey) || !jsCounts[strKey].is_number_unsigned()) return 0;
    return jsCounts[strKey].get<std::uint64_t>();
}

std::string decisionOf(const Json &jsGroup) {
    if (!jsGroup.contains("decision") || !jsGroup["decision"].is_string()) return std::string();
    return jsGroup["decision"].get<std::string>();
}

void checkDocExampleRecollect() {
    const Json jsEvidence = evidence(
        true, {},
        Json::array({evidenceGroup("pick_cup", "table_01", 20, 20, 7, 5,
                                   {"src-used-1", "src-used-2", "src-used-3", "src-used-4"})}));
    const Json jsPolicy = policy(Json::array({policyGroup("pick_cup", "table_01")}));
    const Json jsInventory = Json::array(
        {inventoryGroup("pick_cup", "table_01", "complete", {},
                        {"src-reuse-1", "src-reuse-2", "src-reuse-3"})});

    const EngineResult result = buildRecollectionPreview(jsEvidence, jsPolicy, jsInventory, basis());
    check(result.m_nStatus == 200, "文档示例：返回 200");
    const Json &group = firstGroup(result);
    check(decisionOf(group) == "recollect_demo", "文档示例：建议新采");
    check(countOf(group, "expected_sources") == 20, "文档示例：分母来自 ID 数组");
    check(countOf(group, "consumed_sources") == 4, "文档示例：C=4");
    check(countOf(group, "reusable_sources") == 3, "文档示例：R=3");
    check(countOf(group, "coverage_gap") == 8, "文档示例：覆盖缺口 8");
    check(countOf(group, "coverage_gap_after_reuse") == 5, "文档示例：复用后缺口 5");
    check(countOf(group, "suggested_new_qualified_count") == 4, "文档示例：新采 4");
    check(countOf(group, "remaining_gap") == 1, "文档示例：剩余 1");
    check(countOf(group, "failure_rate_bps") == 3500, "文档示例：失败率 3500 bps");
    check(group.contains("acquisition_spec") && group["acquisition_spec"].is_object(),
          "文档示例：输出采集要求");
    check(group.contains("acceptance_spec") && group["acceptance_spec"].is_object(),
          "文档示例：输出验收标准");
    check(group.contains("cases") && group["cases"].is_array() &&
              group["cases"].size() == 2 && group["cases"][0].contains("locator"),
          "文档示例：保留逐案例 locator");
    check(group.contains("consumed") && group["consumed"].is_array() &&
              group["consumed"].size() == 4 &&
              group["consumed"][0].contains("episode_ref") &&
              group["consumed"][0].contains("annotation_ref") &&
              group["consumed"][0].contains("input_roles"),
          "文档示例：保留精确消费记录与标注/角色");
    check(group.contains("can_generate_request") &&
              group["can_generate_request"].get<bool>(),
          "文档示例：可生成请求布尔");
    check(group["inventory"]["reuse_recommendations"].is_array() &&
              group["inventory"]["reuse_recommendations"].size() == 3 &&
              group["inventory"]["reuse_recommendations"][0].contains("source_group_id"),
          "文档示例：复用候选保留精确来源");
    check(result.m_jsBody.contains("evidence_refs") &&
              result.m_jsBody["evidence_refs"][0].contains("kind"),
          "文档示例：固定证据 ref 保留 kind");
    check(result.m_jsBody.contains("evidence_status") &&
              result.m_jsBody["evidence_status"]["complete"].get<bool>() &&
              !result.m_jsBody.contains("complete"),
          "文档示例：单一 evidence_status 表示");
    check(result.m_jsBody.contains("evaluation") &&
              result.m_jsBody["evaluation"]["evaluation_id"] == "eval-1" &&
              result.m_jsBody.contains("training") &&
              result.m_jsBody["training"]["segment_count"] == 1,
          "文档示例：保留有界训练/评估摘要");
    check(result.m_jsBody.contains("basis") &&
              result.m_jsBody["basis"]["project_id"] == "project-a",
          "文档示例：暴露手动交接依据");
    check(group["proposal_id"].is_string() && !group["proposal_id"].get<std::string>().empty(),
          "文档示例：分组建议 ID");
    check(group["input_digest"] == result.m_jsBody["input_digest"],
          "文档示例：分组摘要包含固定输入");
    check(result.m_jsBody["input_digest"].get<std::string>().size() == 64,
          "文档示例：固定输入摘要");
    check(result.m_jsBody["observed_state_digest"].get<std::string>().size() == 64,
          "文档示例：状态摘要");
    check(result.m_jsBody["proposal_digest"].get<std::string>().size() == 64,
          "文档示例：建议摘要");
}

void checkNotWeakObserve() {
    const EngineResult result = buildRecollectionPreview(
        evidence(true, {},
                 Json::array({evidenceGroup("pick_cup", "table_01", 20, 20, 4, 5,
                                            {"src-used-1"})})),
        policy(Json::array({policyGroup("pick_cup", "table_01")})), Json::array(), basis());
    const Json &group = firstGroup(result);
    check(decisionOf(group) == "observe", "未触发阈值：只记录观察");
    check(hasReason(group, "not_weak"), "未触发阈值：not_weak");
    check(group["acquisition_spec"].is_null(), "未触发阈值：不生成采集要求");
    check(countOf(group, "failure_rate_bps") == 2000, "未触发阈值：失败率 2000 bps");

    const EngineResult allPassed = buildRecollectionPreview(
        evidence(true, {}, Json::array({evidenceGroup("pick_cup", "table_01", 20, 20, 0, 5,
                                                      {"src-used-1"})})),
        policy(Json::array({policyGroup("pick_cup", "table_01", 20, 1, 10000, 0)})),
        Json::array(), basis());
    check(decisionOf(firstGroup(allPassed)) == "observe", "全部通过：零门槛仍不触发复采");
}

void checkEvidenceGates() {
    {
        const EngineResult result = buildRecollectionPreview(
            evidence(false, {"evaluation_case_evidence_ref_invalid"},
                     Json::array({evidenceGroup("pick_cup", "table_01", 20, 20, 7, 5,
                                                {"src-used-1"})})),
            policy(Json::array({policyGroup("pick_cup", "table_01")})), Json::array(),
            basis());
        const Json &group = firstGroup(result);
        check(decisionOf(group) == "request_evidence", "证据不完整：要求补证");
        check(hasReason(group, "evidence_incomplete"), "证据不完整：evidence_incomplete");
        check(group["acquisition_spec"].is_null(), "证据不完整：不生成采集要求");
    }
    {
        const EngineResult result = buildRecollectionPreview(
            evidence(false, {"label_conflict"},
                     Json::array({evidenceGroup("pick_cup", "table_01", 20, 20, 7, 5,
                                                {"src-used-1"})})),
            policy(Json::array({policyGroup("pick_cup", "table_01")})), Json::array(),
            basis());
        const Json &group = firstGroup(result);
        check(decisionOf(group) == "repair_or_diagnose",
              "不完整证据中的明确修复信号：repair_or_diagnose 可达");
        check(hasReason(group, "label_conflict"), "不完整证据：保留修复原因");
        check(result.m_jsBody["evidence_status"]["complete"] == false &&
                  result.m_jsBody["evidence_status"]["reasons"][0] == "label_conflict",
              "不完整证据：修复原因同时进入 evidence_status");
    }
    {
        const EngineResult result = buildRecollectionPreview(
            evidence(true, {}, Json::array({evidenceGroup("pick_cup", "table_01", 20, 20, 7, 5,
                                                          {"src-used-1"})})),
            policy(Json::array({policyGroup("pick_cup", "table_01", 20, 5, 10000, 2500, 12,
                                            4, "x", evalConfig('b'))})),
            Json::array(), basis());
        const Json &group = firstGroup(result);
        check(decisionOf(group) == "request_evidence", "配置不一致：要求补证");
        check(hasReason(group, "evaluation_config_mismatch"),
              "配置不一致：evaluation_config_mismatch");
    }
    {
        const EngineResult result = buildRecollectionPreview(
            evidence(true, {},
                     Json::array({evidenceGroup("pick_cup", "table_01", 0, 0, 0, 0, {})})),
            policy(Json::array({policyGroup("pick_cup", "table_01", 0, 0, 0, 2500, 12, 4)})),
            Json::array(), basis());
        const Json &group = firstGroup(result);
        check(decisionOf(group) == "request_evidence", "空分母：要求补证");
        check(hasReason(group, "empty_denominator"), "空分母：empty_denominator");
    }
}

void checkInsufficientSamples() {
    {
        const EngineResult result = buildRecollectionPreview(
            evidence(true, {}, Json::array({evidenceGroup("pick_cup", "table_01", 20, 10, 7, 5,
                                                          {"src-used-1"})})),
            policy(Json::array({policyGroup("pick_cup", "table_01", 20, 5, 10000, 2500, 12, 4)})),
            Json::array(), basis());
        const Json &group = firstGroup(result);
        check(decisionOf(group) == "request_evidence", "样本不足：要求补证");
        check(hasReason(group, "insufficient_valid_sources"), "样本不足：来源门槛");
    }
    {
        const EngineResult result = buildRecollectionPreview(
            evidence(true, {}, Json::array({evidenceGroup("pick_cup", "table_01", 20, 10, 7, 5,
                                                          {"src-used-1"})})),
            policy(Json::array({policyGroup("pick_cup", "table_01", 5, 5, 10000, 2500, 12, 4)})),
            Json::array(), basis());
        const Json &group = firstGroup(result);
        check(decisionOf(group) == "request_evidence", "覆盖率不足：要求补证");
        check(hasReason(group, "insufficient_conclusion_coverage"), "覆盖率不足：覆盖门槛");
    }
}

void checkSamplingAndRepairRules() {
    {
        const EngineResult result = buildRecollectionPreview(
            evidence(true, {},
                     Json::array({evidenceGroup("pick_cup", "table_01", 20, 20, 7, 5,
                                                {"src-used-1"}, true)})),
            policy(Json::array({policyGroup("pick_cup", "table_01")})), Json::array(),
            basis());
        const Json &group = firstGroup(result);
        check(decisionOf(group) == "review_sampling", "采样问题：先核查采样");
        check(hasReason(group, "sampling_issue"), "采样问题：sampling_issue");
        check(group["acquisition_spec"].is_null(), "采样问题：不生成采集要求");
    }
    {
        const EngineResult result = buildRecollectionPreview(
            evidence(true, {"label_conflict"},
                     Json::array({evidenceGroup("pick_cup", "table_01", 20, 20, 7, 5,
                                                {"src-used-1"})})),
            policy(Json::array({policyGroup("pick_cup", "table_01")})), Json::array(),
            basis());
        const Json &group = firstGroup(result);
        check(decisionOf(group) == "repair_or_diagnose", "标签冲突：先修复/诊断");
        check(hasReason(group, "label_conflict"), "标签冲突：保留原因码");
        check(group["acquisition_spec"].is_null(), "标签冲突：不生成采集要求");
    }
}

void checkInventoryRules() {
    {
        const EngineResult result = buildRecollectionPreview(
            evidence(true, {}, Json::array({evidenceGroup("pick_cup", "table_01", 20, 20, 7, 5,
                                                          {"src-used-1", "src-used-2",
                                                           "src-used-3", "src-used-4"})})),
            policy(Json::array({policyGroup("pick_cup", "table_01")})),
            Json::array({inventoryGroup("pick_cup", "table_01", "complete", {},
                                        {"r1", "r2", "r3", "r4", "r5", "r6", "r7", "r8"})}),
            basis());
        const Json &group = firstGroup(result);
        check(decisionOf(group) == "reuse_existing", "复用充足：建议复用");
        check(countOf(group, "reusable_sources") == 8, "复用充足：R=8");
        check(countOf(group, "suggested_new_qualified_count") == 0, "复用充足：新采 0");
        check(group["acquisition_spec"].is_null(), "复用充足：不生成新采要求");
    }
    {
        const EngineResult result = buildRecollectionPreview(
            evidence(true, {}, Json::array({evidenceGroup("pick_cup", "table_01", 20, 20, 7, 5,
                                                          {"src-used-1", "src-used-2",
                                                           "src-used-3", "src-used-4"})})),
            policy(Json::array({policyGroup("pick_cup", "table_01")})),
            Json::array({inventoryGroup("pick_cup", "table_01", "complete",
                                        {"p1", "p2", "p3"}, {"r1", "r2"})}),
            basis());
        const Json &group = firstGroup(result);
        check(decisionOf(group) == "annotate_existing", "待标注库存：先标注/QC");
        check(countOf(group, "pending_annotation_sources") == 3, "待标注库存：P=3");
        check(countOf(group, "reusable_sources") == 2, "待标注库存：R=2");
        check(countOf(group, "suggested_new_qualified_count") == 0, "待标注库存：新采 0");
        check(countOf(group, "remaining_gap") == 6, "待标注库存：不抵扣缺口");
        check(group["acquisition_spec"].is_null(), "待标注库存：不生成新采要求");
    }
    {
        const EngineResult result = buildRecollectionPreview(
            evidence(true, {}, Json::array({evidenceGroup("pick_cup", "table_01", 20, 20, 7, 5,
                                                          {"src-used-1", "src-used-2",
                                                           "src-used-3", "src-used-4"})})),
            policy(Json::array({policyGroup("pick_cup", "table_01")})),
            Json::array({inventoryGroup("pick_cup", "table_01", "complete", {}, {}, true)}),
            basis());
        const Json &group = firstGroup(result);
        check(decisionOf(group) == "active_recollection_pending",
              "执行中承诺：新草稿待合并");
        check(countOf(group, "suggested_new_qualified_count") == 0,
              "执行中承诺：不生成新数量");
        check(group["acquisition_spec"].is_null(), "执行中承诺：不生成采集要求");
    }
    {
        const EngineResult result = buildRecollectionPreview(
            evidence(true, {}, Json::array({evidenceGroup("pick_cup", "table_01", 20, 20, 7, 5,
                                                          {"src-used-1"})})),
            policy(Json::array({policyGroup("pick_cup", "table_01")})),
            Json::array({inventoryGroup("pick_cup", "table_01", "inventory_scope_incomplete",
                                        {}, {})}),
            basis());
        const Json &group = firstGroup(result);
        check(decisionOf(group) == "request_evidence", "库存不完整：要求补证");
        check(hasReason(group, "inventory_scope_incomplete"), "库存不完整：原因码");
        check(countOf(group, "reusable_sources") == 0, "库存不完整：R 不伪造");
    }
    {
        const EngineResult result = buildRecollectionPreview(
            evidence(true, {}, Json::array({evidenceGroup("pick_cup", "table_01", 20, 20, 7, 5,
                                                          {"src-used-1", "src-used-2",
                                                           "src-used-3", "src-used-4"})})),
            policy(Json::array({policyGroup("pick_cup", "table_01")})),
            Json::array({inventoryGroup("pick_cup", "table_01", "complete", {},
                                        {"src-used-1", "src-reuse-2"})}),
            basis());
        const Json &group = firstGroup(result);
        check(countOf(group, "reusable_sources") == 1, "已消费来源：不得计入 R");
        check(countOf(group, "suggested_new_qualified_count") == 4,
              "已消费来源：不能按错误 R 减少新采");
        check(group["inventory"]["used_source_conflicts"].size() == 1,
              "已消费来源：单列 conflict");
    }
    {
        const EngineResult result = buildRecollectionPreview(
            evidence(true, {}, Json::array({evidenceGroup("pick_cup", "table_01", 20, 20, 7, 5,
                                                          {"src-used-1"})})),
            policy(Json::array({policyGroup("pick_cup", "table_01")})), Json::array(),
            basis());
        const Json &group = firstGroup(result);
        check(decisionOf(group) == "request_evidence", "库存缺失：要求补证");
        check(hasReason(group, "inventory_missing"), "库存缺失：inventory_missing");
    }
}

void checkCoverageMetInvestigate() {
    std::vector<std::string> vSources;
    for (std::uint64_t u64Index = 0; u64Index < 12; ++u64Index) {
        vSources.push_back("used-" + std::to_string(u64Index));
    }
    const EngineResult result = buildRecollectionPreview(
        evidence(true, {}, Json::array({evidenceGroup("pick_cup", "table_01", 20, 20, 7, 5,
                                                      vSources)})),
        policy(Json::array({policyGroup("pick_cup", "table_01")})), Json::array(), basis());
    const Json &group = firstGroup(result);
    check(decisionOf(group) == "investigate", "覆盖达标仍弱：调查");
    check(hasReason(group, "coverage_target_met"), "覆盖达标：coverage_target_met");
    check(group["acquisition_spec"].is_null(), "覆盖达标：不生成采集要求");
}

void checkDataConsistency() {
    {
        const EngineResult result = buildRecollectionPreview(
            evidence(true, {}, Json::array({evidenceGroup("pick_cup", "table_01", 20, 5, 9, 5,
                                                          {"src-used-1"})})),
            policy(Json::array({policyGroup("pick_cup", "table_01", 1, 1, 0, 2500, 12, 4)})),
            Json::array(), basis());
        const Json &group = firstGroup(result);
        check(decisionOf(group) == "request_evidence", "失败数超分母：要求补证");
        check(hasReason(group, "evidence_inconsistent"), "失败数超分母：inconsistent");
    }
    {
        const EngineResult result = buildRecollectionPreview(
            evidence(true, {}, Json::array({evidenceGroup("pick_cup", "table_01", 20, 20, 7, 5,
                                                          {"src-used-1"})})),
            policy(Json::array({policyGroup("pick_cup", "table_01")})), Json::array(),
            basis("project-b"));
        check(result.m_nStatus == 200, "项目作用域本身不参与规则拒绝");
        check(firstGroup(result)["decision"] == "recollect_demo" ||
                  firstGroup(result)["decision"] == "request_evidence",
              "项目作用域：规则仍确定性输出");
    }
}

void checkConsumedDedupAndDeterminism() {
    Json jsGroup = evidenceGroup("pick_cup", "table_01", 20, 20, 7, 5, {});
    jsGroup["consumed"] = Json::array({consumed("src-one", 1), consumed("src-one", 7)});
    const Json jsEvidence = evidence(true, {}, Json::array({jsGroup}));
    const Json jsPolicy = policy(Json::array({policyGroup("pick_cup", "table_01")}));

    const EngineResult first =
        buildRecollectionPreview(jsEvidence, jsPolicy, Json::array(), basis());
    const EngineResult second =
        buildRecollectionPreview(jsEvidence, jsPolicy, Json::array(), basis());
    check(countOf(firstGroup(first), "consumed_sources") == 1,
          "消费去重：同一源组只计 C=1");
    check(first.m_jsBody["input_digest"] == second.m_jsBody["input_digest"],
          "重放：input_digest 稳定");
    check(first.m_jsBody["proposal_digest"] == second.m_jsBody["proposal_digest"],
          "重放：proposal_digest 稳定");

    Json jsBasisOther = basis();
    jsBasisOther["request_id"] = "call-2";
    jsBasisOther["request_time"] = "2026-12-05T00:00:00Z";
    const EngineResult third =
        buildRecollectionPreview(jsEvidence, jsPolicy, Json::array(), jsBasisOther);
    check(first.m_jsBody["input_digest"] == third.m_jsBody["input_digest"],
          "请求 ID/时间不改变固定输入摘要");

    // 只改证据摘要、数字结果相同：分组建议 ID 仍必须随固定输入变化。
    Json jsEvidenceOther = jsEvidence;
    jsEvidenceOther["training"]["segment_count"] = 2;
    const EngineResult fourth =
        buildRecollectionPreview(jsEvidenceOther, jsPolicy, Json::array(), basis());
    check(first.m_jsBody["input_digest"] != fourth.m_jsBody["input_digest"],
          "不同证据输入：input_digest 变化");
    check(firstGroup(first)["proposal_id"] != firstGroup(fourth)["proposal_id"],
          "不同证据输入：不能复用同一分组 proposal_id");
}

void checkBoundsAndValidation() {
    {
        Json jsGroups = Json::array();
        for (std::uint64_t u64Index = 0; u64Index < 65; ++u64Index) {
            jsGroups.push_back(policyGroup("task-" + std::to_string(u64Index), "scene"));
        }
        const EngineResult result = buildRecollectionPreview(
            evidence(true, {}, Json::array({evidenceGroup("pick_cup", "table_01", 20, 20, 7, 5,
                                                          {"src-used-1"})})),
            policy(jsGroups), Json::array(), basis());
        check(result.m_nStatus == 422, "策略组上限：拒绝");
    }
    {
        const EngineResult result = buildRecollectionPreview(
            evidence(true, {}, Json::array({evidenceGroup("pick_cup", "table_01", 20, 20, 7, 5,
                                                          {"src-used-1"})})),
            policy(Json::array(
                {policyGroup("pick_cup", "table_01", 20, 5, 10000, 2500, 12, 4, "")})),
            Json::array(), basis());
        check(result.m_nStatus == 422, "空 instruction：拒绝");
    }
    {
        const EngineResult result = buildRecollectionPreview(
            evidence(true, {}, Json::array({evidenceGroup("pick_cup", "table_01", 20, 20, 7, 5,
                                                          {"src-used-1"})})),
            policy(Json::array({policyGroup("pick_cup", "table_01"),
                                policyGroup("pick_cup", "table_01")})),
            Json::array(), basis());
        check(result.m_nStatus == 422, "策略分组重复：拒绝");
    }
    {
        Json jsEvidence = evidence(
            true, {},
            Json::array({evidenceGroup("pick_cup", "table_01", 20, 20, 7, 5, {"src-used-1"}),
                         evidenceGroup("pick_cup", "table_01", 20, 20, 7, 5, {"src-used-2"})}));
        const EngineResult result = buildRecollectionPreview(
            jsEvidence, policy(Json::array({policyGroup("pick_cup", "table_01")})),
            Json::array(), basis());
        check(result.m_nStatus == 422, "证据分组重复：拒绝");
    }
}

void checkMissingGroups() {
    {
        const EngineResult result = buildRecollectionPreview(
            evidence(true, {}, Json::array()),
            policy(Json::array({policyGroup("pick_cup", "table_01")})), Json::array(),
            basis());
        const Json &group = firstGroup(result);
        check(decisionOf(group) == "request_evidence", "证据缺组：补证");
        check(hasReason(group, "evidence_group_missing"), "证据缺组：原因码");
    }
    {
        const EngineResult result = buildRecollectionPreview(
            evidence(true, {}, Json::array({evidenceGroup("pick_cup", "table_01", 20, 20, 7, 5,
                                                          {"src-used-1"})})),
            policy(Json::array()), Json::array(), basis());
        const Json &group = firstGroup(result);
        check(decisionOf(group) == "request_evidence", "策略缺组：补证");
        check(hasReason(group, "policy_group_missing"), "策略缺组：原因码");
    }
}

void checkSelectedPendingDedup() {
    const EngineResult result = buildRecollectionPreview(
        evidence(true, {}, Json::array({evidenceGroup("pick_cup", "table_01", 20, 20, 7, 5,
                                                      {"src-used-1"})})),
        policy(Json::array({policyGroup("pick_cup", "table_01")})),
        Json::array({inventoryGroup("pick_cup", "table_01", "complete",
                                    {"pending-1", "pending-1", "src-used-1"}, {})}),
        basis());
    const Json &group = firstGroup(result);
    check(countOf(group, "pending_annotation_sources") == 1,
          "待标注候选：按源组去重且排除已消费");
    check(decisionOf(group) == "annotate_existing", "待标注候选：优先标注/QC");

    const EngineResult onlyUsed = buildRecollectionPreview(
        evidence(true, {}, Json::array({evidenceGroup("pick_cup", "table_01", 20, 20, 7, 5,
                                                      {"src-used-1"})})),
        policy(Json::array({policyGroup("pick_cup", "table_01")})),
        Json::array({inventoryGroup("pick_cup", "table_01", "complete", {"src-used-1"}, {})}),
        basis());
    check(countOf(firstGroup(onlyUsed), "pending_annotation_sources") == 0,
          "已消费待标注候选：不冒充可用库存");
    check(decisionOf(firstGroup(onlyUsed)) == "recollect_demo",
          "已消费待标注候选：不阻断新采建议");

    Json jsInventory = inventoryGroup("pick_cup", "table_01", "complete", {}, {"unused"});
    jsInventory["exclusions"].push_back(
        {{"source_group_id", "unused"}, {"reason", "reuse_source_deduplicated"}});
    const EngineResult duplicateAlias = buildRecollectionPreview(
        evidence(true, {}, Json::array({evidenceGroup("pick_cup", "table_01", 20, 20, 7, 5,
                                                      {"src-used-1"})})),
        policy(Json::array({policyGroup("pick_cup", "table_01")})),
        Json::array({jsInventory}), basis());
    check(countOf(firstGroup(duplicateAlias), "reusable_sources") == 1,
          "同源别名被去重时保留可复用的规范来源");

    jsInventory["exclusions"][0]["reason"] = "protected_membership";
    const EngineResult protectedConflict = buildRecollectionPreview(
        evidence(true, {}, Json::array({evidenceGroup("pick_cup", "table_01", 20, 20, 7, 5,
                                                      {"src-used-1"})})),
        policy(Json::array({policyGroup("pick_cup", "table_01")})),
        Json::array({jsInventory}), basis());
    check(hasReason(firstGroup(protectedConflict), "inventory_candidate_conflict"),
          "保护名单与可复用证据冲突时要求补证");
}

}  // namespace

int main() {
    checkDocExampleRecollect();
    checkNotWeakObserve();
    checkEvidenceGates();
    checkInsufficientSamples();
    checkSamplingAndRepairRules();
    checkInventoryRules();
    checkCoverageMetInvestigate();
    checkDataConsistency();
    checkConsumedDedupAndDeterminism();
    checkBoundsAndValidation();
    checkMissingGroups();
    checkSelectedPendingDedup();

    std::cout << "复采预览规则：" << g_nChecks << " 项检查，失败 " << g_nFailures << " 项\n";
    return g_nFailures == 0 ? 0 : 1;
}
