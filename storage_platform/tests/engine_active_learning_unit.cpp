// 主动学习人工工作流的确定性引擎回归：
//   - cv=14 命令的 apply 状态机（计划草稿/确认/占用/追加/取消/导出）；
//   - 幂等、预期版本与工作占用冲突；
//   - 历史已确认版本仍可追加自己的交接/结果并导出固定证据；
//   - 交接条目必须携带原始/派生/来源证据闭包。
//
// 真实 Blob 解析与集群成员能力由证据/传输实现单元覆盖；这里通过测试缝注入确定性证据，
// 只验证状态机与命令契约。

#include "support/engine_unit_fixtures.h"
#include "common/crypto.h"
#include "common/jsonutil.h"
#include "engine/collection_plan_feedback.h"
#include "engine/collection_plan_source.h"
#include "engine/command.h"
#include "engine/distributed_engine.h"
#include "engine/engine_internal.h"
#include "engine/keycodec.h"

#include <functional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace sp::engine {
bool activeLearningWorkflowEnabledForTest(DistributedEngine &engine);
}  // namespace sp::engine

namespace {

using sp::engine::EngineResult;

const std::string kAlProject = "al-project";
const std::string kAlFeedbackId = "fb-dr02-001";
bool g_bFakeUnprovenMembership = false;
bool g_bFakeUsageIncomplete = false;

std::string hex64(char chFill) { return std::string(64, chFill); }

sp::Config alConfig(const fs::path &pathRoot) {
    sp::Config config = makeEngineConfig(pathRoot);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    return config;
}

sp::Json alArtifact(char chDigest) {
    return {{"package_id", "pkg-report"},
            {"version", 1},
            {"manifest_digest", hex64(chDigest)},
            {"path", "evaluation-feedback.json"},
            {"sha256", hex64(chDigest)}};
}

sp::Json alEpisode(const std::string &strEpisodeId, const std::string &strBatch,
                   const std::string &strSource, const std::string &strStartedAt,
                   char chDigest, uint64_t u64EpisodeIndex) {
    return {{"episode_id", strEpisodeId},
            {"task_id", "task-1"},
            {"scene_id", "scene-1"},
            {"collection_batch_id", strBatch},
            {"source_group_id", strSource},
            {"started_at", strStartedAt},
            {"original",
             {{"package_id", "pkg-derived"},
              {"version", 1},
              {"manifest_digest", hex64(chDigest)}}},
            {"derived",
             {{"package_id", "pkg-derived"},
              {"version", 1},
              {"manifest_digest", hex64(chDigest)},
              {"episode_index", u64EpisodeIndex}}},
            {"source_evidence",
             {{"path", "source/" + strEpisodeId + ".json"},
              {"sha256", hex64(chDigest)}}},
            {"review_eligibility", "awaiting_annotation"}};
}

sp::Json alFeedbackRecord(const sp::Json &jsArtifact) {
    const std::string strMembersDigest = hex64(g_bFakeUnprovenMembership ? '7' : '9');
    sp::Json jsFeedback = {
        {"feedback_id", kAlFeedbackId},
        {"revision", 1},
        {"source_kind", "offline_validation"},
        {"dataset_role", "validation"},
        {"produced_by", "offline-evaluator"},
        {"produced_at", "2026-11-20T00:00:00Z"},
        {"model_ref", {{"kind", "native_checkpoint"}, {"run_id", "run-dr02"}}},
        {"data_ref",
         {{"members_ref",
           {{"package_id", "pkg-members"},
            {"version", 1},
            {"manifest_digest", strMembersDigest},
            {"path", "source/members.json"},
            {"sha256", strMembersDigest}}}}}};
    sp::Json jsMetrics = sp::Json::array(
        {{{"name", "mae"},
          {"unit", "rad"},
          {"direction", "lower_is_better"},
          {"counting_unit", "episode"},
          {"numerator", nullptr},
          {"denominator", nullptr}}});
    sp::Json jsGroup = {{"task_id", "task-1"},
                        {"scene_id", "scene-1"},
                        {"sample_counts", {{"episode", 4}}},
                        {"source_conclusion", "weak"},
                        {"raw_metrics", jsMetrics}};
    return {{"feedback", jsFeedback},
            {"plannable", true},
            {"groups", sp::Json::array({jsGroup})},
            {"gaps", sp::Json::array()},
            {"exclusions", sp::Json::array()},
            {"context_mapping_ref", {{"mapping_id", "mapping-1"}}},
            {"artifact", jsArtifact}};
}

sp::Json alInventoryRecord(const sp::Json &jsArtifact) {
    return {{"reference_model_ref", {{"kind", "native_checkpoint"}, {"run_id", "run-dr02"}}},
            {"context_mapping_ref", {{"mapping_id", "mapping-1"}}},
            {"isolation",
             {{"datasets",
               sp::Json::array({{{"dataset_id", "ds-eval"},
                                 {"dataset_ref",
                                  {{"package_id", "pkg-members"},
                                   {"version", 1},
                                   {"manifest_digest", hex64('9')},
                                   {"path", "source/members.json"},
                                   {"sha256", hex64('9')}}}}})}}},
            {"scope", {{"observed_at", "2026-11-25T00:00:00Z"},
                       {"description", "fixed inventory"}}},
            {"watermark", {{"lineage_index", 10}}},
            {"plannable", true},
            {"selection_input",
             {{"episodes",
               sp::Json::array(
                    {alEpisode("ep-1", "batch-1", hex64('1'), "2026-11-01T00:00:00Z", 'a', 0),
                     alEpisode("ep-2", "batch-2", hex64('2'), "2026-11-02T00:00:00Z", 'b', 0),
                     alEpisode("ep-3", "batch-1", hex64('3'), "2026-11-03T00:00:00Z", 'c', 0),
                     alEpisode("ep-4", "batch-2", hex64('4'), "2026-11-04T00:00:00Z", 'd', 0)})},
              {"protected_episodes", sp::Json::array()},
              {"consumed_episode_ids", sp::Json::array()},
              {"consumed_source_group_ids", sp::Json::array()},
              {"inventory_complete", true},
              {"isolation_complete", true},
              {"usage_complete", !g_bFakeUsageIncomplete}}},
            {"artifact", jsArtifact}};
}

// 测试缝：按 kind 返回固定归一化证据；守卫只看 artifact 摘要，保证确认前重读一致。
std::string g_strFakeRecordPlanId;
uint64_t g_u64FakeRecordPlanRevision = 1;
std::string g_strFakeResultId;
uint64_t g_u64FakeResultRevision = 1;
sp::Json g_jsFakeRecordEpisodes = sp::Json::array();
std::string g_strFakeRecheckPlanId;
uint64_t g_u64FakeRecheckPlanRevision = 1;
sp::Json g_jsFakeRecheckEpisodes = sp::Json::array();
EngineResult fakePrepare(const std::string &, const std::string &strKind,
                             const sp::Json &jsArtifact) {
    sp::Json jsRecord;
    if (strKind == "feedback") {
        jsRecord = alFeedbackRecord(jsArtifact);
    } else if (strKind == "inventory") {
        jsRecord = alInventoryRecord(jsArtifact);
    } else if (strKind == "record:recollection_recheck") {
        jsRecord = {{"kind", "recollection_recheck"},
                    {"plan_id", g_strFakeRecheckPlanId},
                    {"plan_revision", g_u64FakeRecheckPlanRevision},
                    {"artifact", jsArtifact},
                    {"episodes", g_jsFakeRecheckEpisodes}};
    } else {
        jsRecord = {{"kind", "receipt"},
                    {"note", "external execution evidence"},
                    {"plan_id", g_strFakeRecordPlanId},
                    {"plan_revision", g_u64FakeRecordPlanRevision},
                    {"result_id", g_strFakeResultId},
                    {"revision", g_u64FakeResultRevision},
                    {"episodes", g_jsFakeRecordEpisodes},
                    {"package_id", jsArtifact.value("package_id", "")}};
    }
    sp::Json jsGuards = {{"artifact_sha256", jsArtifact.value("sha256", "")}};
    if (strKind == "record:recollection_recheck") {
        jsGuards["complete"] = true;
        jsGuards["strict_fixed_pins"] = true;
    }
    return {200, {{"record", jsRecord}, {"guards", jsGuards}}};
}

std::string alKey(const std::string &strPrefix, const std::string &strProject,
                  const std::string &strTail) {
    return strPrefix + sp::engine::encodeSegment(strProject) + "/" + strTail;
}

struct AlFixture {
    DistributedEngine m_engine;
    MetaState *m_pMeta = nullptr;
    std::string m_strUser;
    std::string m_strSession;

    explicit AlFixture(const fs::path &pathRoot)
        : m_engine(alConfig(pathRoot), manualMetricsComponentsForTest()) {
        check(m_engine.start(), "主动学习夹具：引擎启动");
        waitEngineLeader(m_engine, "主动学习夹具");
        m_pMeta = metaStateForTest(m_engine);
        check(m_pMeta->putProject(kAlProject, sp::dumpJson(
                  {{"project_id", kAlProject}, {"project_name", "active learning"}})),
              "主动学习夹具：项目");
        const int64_t i64Now = sp::engine::epochMsNow();
        std::tie(m_strUser, m_strSession) = seedAdminAndSession(
            m_engine, "al-admin", "al-admin", i64Now, i64Now + 3600000);
        setActiveLearningEvidenceHooksForTest(m_engine, fakePrepare,
                                              [](const std::string &,
                                                 const sp::Json &jsGuards) {
                                                  return jsGuards.is_object();
                                              });
    }

    EngineResult request(const std::string &strOperation, const sp::Json &jsInput,
                             const std::string &strIdempotencyKey) {
        return m_engine.activeLearningRequest(kAlProject, m_strUser, m_strSession,
                                              strOperation, jsInput, strIdempotencyKey);
    }
};

std::string alPad20(uint64_t u64Value) {
    std::string strText = std::to_string(u64Value);
    if (strText.size() < 20) strText.insert(0, 20 - strText.size(), '0');
    return strText;
}

int64_t alEpochMs(const std::string &strRfc3339) {
    const auto optTime = sp::parseRfc3339(strRfc3339);
    if (!optTime.has_value()) return 0;
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               optTime->time_since_epoch())
        .count();
}

// 测试注入受控的历史确认时刻：信用校验读取不可变确认事件的 at，借此构造确定性的
// “确认后采集”时间，而不依赖真实当前时间。
void alSetConfirmationTime(AlFixture &fixture, const std::string &strPlanId,
                           const std::string &strAt) {
    const std::string strStateKey =
        alKey("active-learning/plan-state/", kAlProject,
              sp::engine::encodeSegment(strPlanId));
    const auto optState = fixture.m_pMeta->getGeneric(MetaState::cfMeta(), strStateKey);
    check(optState.has_value(), "计时夹具：计划状态可读");
    if (!optState.has_value()) return;
    const sp::Json jsState = sp::parseJsonStrict(*optState, "plan state");
    const uint64_t u64Seq = jsState.value("event_seq", uint64_t{0});
    const std::string strEventKey =
        alKey("active-learning/plan-event/", kAlProject,
              sp::engine::encodeSegment(strPlanId) + "/" + alPad20(u64Seq));
    const auto optEvent = fixture.m_pMeta->getGeneric(MetaState::cfMeta(), strEventKey);
    check(optEvent.has_value(), "计时夹具：确认事件可读");
    if (!optEvent.has_value()) return;
    sp::Json jsEvent = sp::parseJsonStrict(*optEvent, "plan event");
    jsEvent["event"]["at"] = strAt;
    check(fixture.m_pMeta->putGeneric(MetaState::cfMeta(), strEventKey,
                                      sp::dumpJson(jsEvent)),
          "计时夹具：改写为受控确认时刻");
}

sp::Json alGroupRequest() {
    return sp::Json::array(
        {{{"task_id", "task-1"},
          {"scene_id", "scene-1"},
          {"assessment", {{"kind", "weak"}, {"reason", "offline MAE regression on pick"}}},
          {"priority_order", 1},
          {"annotation_quota", 2},
          {"recollection_target", 0}}});
}

sp::Json alRecollectionGroupRequest(uint64_t u64Target) {
    return sp::Json::array(
        {{{"task_id", "task-1"},
          {"scene_id", "scene-1"},
          {"assessment", {{"kind", "weak"}, {"reason", "recollection target on pick"}}},
          {"priority_order", 1},
          {"annotation_quota", 0},
          {"recollection_target", u64Target}}});
}

sp::engine::CollectionFeedbackOrigin alCtOrigin(const std::string &strClosureId,
                                                const std::string &strBatchId) {
    sp::engine::CollectionFeedbackOrigin origin;
    origin.m_strCollectionTaskId = "ct-task-1";
    origin.m_u64CollectionTaskRevision = 1;
    origin.m_strClosureId = strClosureId;
    origin.m_strCollectionBatchId = strBatchId;
    return origin;
}

sp::Json alCtQualifiedEpisode(const std::string &strEpisodeId,
                              const std::string &strSourceId,
                              const std::string &strBatchId,
                              const std::string &strTaskId,
                              const std::string &strSceneId,
                              const std::string &strStartedAt) {
    return {{"episode_id", strEpisodeId},
            {"qualified_evidence",
             {{"episode_id", strEpisodeId},
              {"source_group_id", strSourceId},
              {"collection_batch_id", strBatchId},
              {"task_id", strTaskId},
              {"scene_id", strSceneId},
              {"started_at", strStartedAt}}}};
}

sp::Json alCtFeedbackRecord(const std::string &strPlanId, uint64_t u64PlanRevision,
                            const std::string &strResultId, uint64_t u64ResultRevision,
                            const std::string &strBatchId, const std::string &strTaskId,
                            const std::string &strSceneId, const sp::Json &jsEpisodes) {
    return {{"plan_id", strPlanId},
            {"plan_revision", u64PlanRevision},
            {"result_id", strResultId},
            {"revision", u64ResultRevision},
            {"task_id", strTaskId},
            {"scene_id", strSceneId},
            {"collection_batch_id", strBatchId},
            {"episodes", jsEpisodes}};
}

void testActiveLearningWorkflow(const fs::path &pathRoot) {
    AlFixture fixture(pathRoot / "workflow");
    check(sp::engine::activeLearningWorkflowEnabledForTest(fixture.m_engine),
          "能力：单节点在 cv=14 就绪后报告完整工作流可用");

    const EngineResult fb = fixture.request(
        "feedback-register",
        {{"artifact", alArtifact('a')}, {"review_reason", "reviewed original report"}},
        "idem-feedback-1");
    check(fb.m_nStatus == 201 && fb.m_jsBody.value("plannable", false),
          "登记：可规划反馈返回 201 与 plannable=true");
    const std::string strFeedbackId = fb.m_jsBody.value("feedback_id", "");
    check(strFeedbackId == kAlFeedbackId &&
              fb.m_jsBody.value("revision", uint64_t{0}) == 1,
          "登记：身份为 feedback_id + revision");
    check(fb.m_jsBody.contains("review") &&
              fb.m_jsBody["review"].value("reason", "") == "reviewed original report",
          "登记：保留人工 review_reason");

    const EngineResult fbReplay = fixture.request(
        "feedback-register",
        {{"artifact", alArtifact('a')}, {"review_reason", "reviewed original report"}},
        "idem-feedback-2");
    check(fbReplay.m_nStatus == 201 &&
              fbReplay.m_jsBody.value("evidence_digest", "") ==
                  fb.m_jsBody.value("evidence_digest", ""),
          "登记：同身份同摘要换幂等键重放返回首次修订，不新增版本");

    const EngineResult fbConflict = fixture.request(
        "feedback-register",
        {{"artifact", alArtifact('a')}, {"review_reason", "different review text"}},
        "idem-feedback-1");
    check(fbConflict.m_nStatus == 409 &&
              fbConflict.m_jsBody["error"].value("code", "") == "idempotency_conflict",
          "登记：同幂等键不同请求正文 409");

    const EngineResult inv = fixture.request(
        "inventory-freeze",
        {{"artifact", alArtifact('e')}, {"review_reason", "fixed inventory reviewed"}},
        "idem-inventory-1");
    check(inv.m_nStatus == 201, "库存：冻结返回 201");
    const std::string strInventoryId = inv.m_jsBody.value("inventory_id", "");
    check(strInventoryId.size() == 32, "库存：inventory_id 为 32 位不透明标识");
    check(inv.m_jsBody.contains("selection_input") &&
              inv.m_jsBody["selection_input"].value("inventory_complete", false),
          "库存：保留归一化选择输入与覆盖声明");

    const sp::Json jsFeedbackRefs = sp::Json::array(
        {{{"feedback_id", strFeedbackId}, {"revision", 1}}});
    const EngineResult plan1 = fixture.request(
        "plan-create",
        {{"expected_revision", 0},
         {"inventory_id", strInventoryId},
         {"feedback_refs", jsFeedbackRefs},
         {"groups", alGroupRequest()}},
        "idem-plan-1");
    check(plan1.m_nStatus == 201 && plan1.m_jsBody.value("revision", uint64_t{0}) == 1 &&
              plan1.m_jsBody.value("status", "") == "draft",
          "计划：创建第 1 版草稿");
    const std::string strPlan1 = plan1.m_jsBody.value("plan_id", "");
    check(strPlan1.size() == 32, "计划：plan_id 为 32 位不透明标识");
    const sp::Json jsGroups = plan1.m_jsBody.value("groups", sp::Json::array());
    check(jsGroups.size() == 1 && jsGroups[0].value("selected_count", 0ULL) == 2,
          "计划：按额度生成系统名单");
    if (jsGroups.size() != 1) {
        std::cerr << "plan-create status=" << plan1.m_nStatus << ": " << plan1.m_jsBody.dump() << '\n';
        return;
    }
    check(jsGroups[0].value("annotation_shortfall", uint64_t{1}) == 0,
          "计划：完整范围下 2 个额度全部满足，短缺为 0");
    const sp::Json jsSelected = jsGroups[0].value("selected", sp::Json::array());
    check(jsSelected.size() == 2 && jsSelected[0].contains("evidence") &&
              jsSelected[0]["evidence"].contains("original") &&
              jsSelected[0]["evidence"].contains("derived") &&
              jsSelected[0]["evidence"].contains("source_evidence"),
          "计划：名单逐条携带原始/派生/来源证据闭包");
    check(jsGroups[0].contains("exclusions") &&
              jsGroups[0]["exclusions"].is_array(),
          "计划：逐项保留排除原因");

    // 第二份草稿在确认前创建，用来证明确认时的占用冲突不会被静默替换。
    const EngineResult plan2 = fixture.request(
        "plan-create",
        {{"expected_revision", 0},
         {"inventory_id", strInventoryId},
         {"feedback_refs", jsFeedbackRefs},
         {"groups", alGroupRequest()}},
        "idem-plan-2");
    check(plan2.m_nStatus == 201, "计划：第二份草稿创建");
    const std::string strPlan2 = plan2.m_jsBody.value("plan_id", "");

    const EngineResult confirm1 = fixture.request(
        "plan-confirm",
        {{"plan_id", strPlan1}, {"expected_revision", 1}, {"reason", "manager confirmed"}},
        "idem-confirm-1");
    check(confirm1.m_nStatus == 200 &&
              confirm1.m_jsBody.value("status", "") == "confirmed" &&
              confirm1.m_jsBody.value("confirmed_revision", 0ULL) == 1,
          "确认：草稿冻结为已确认版本");
    check(confirm1.m_jsBody.contains("confirmation") &&
              confirm1.m_jsBody["confirmation"].value("revision", 0ULL) == 1 &&
              confirm1.m_jsBody.contains("reservations"),
          "确认：独立事件与工作占用同批返回");
    const EngineResult confirm1Replay = fixture.request(
        "plan-confirm",
        {{"plan_id", strPlan1}, {"expected_revision", 1}, {"reason", "manager confirmed"}},
        "idem-confirm-1");
    check(confirm1Replay.m_nStatus == 200 &&
              confirm1Replay.m_jsBody.value("status", "") == "confirmed",
          "确认：同键重试返回首次结果，不因状态已变为 confirmed 而 409");
    const EngineResult confirm1Conflict = fixture.request(
        "plan-confirm",
        {{"plan_id", strPlan1}, {"expected_revision", 1}, {"reason", "different body"}},
        "idem-confirm-1");
    check(confirm1Conflict.m_nStatus == 409 &&
              confirm1Conflict.m_jsBody["error"].value("code", "") == "idempotency_conflict",
          "确认：同键不同请求正文仍 409");
    check(fixture.m_pMeta
              ->getGeneric(MetaState::cfMeta(),
                           alKey("active-learning/reservation/", kAlProject,
                                 "episode/" + sp::engine::encodeSegment("ep-1")))
              .has_value(),
          "确认：选中工作项已落盘预留");

    const std::string strSelectionDigest =
        confirm1.m_jsBody.value("selection_digest", "");
    const EngineResult handover = fixture.request(
        "plan-record",
        {{"plan_id", strPlan1},
         {"expected_revision", 1},
         {"kind", "handover"},
         {"reason", "handed to annotation team"},
         {"handover",
          {{"work_type", "annotation"},
           {"recipient", "annotation-team-a"},
           {"manifest_sha256", strSelectionDigest}}}},
        "idem-handover-1");
    check(handover.m_nStatus == 200 &&
              handover.m_jsBody.value("counts_toward_target", true) == false &&
              handover.m_jsBody["handover"].value("recipient", "") == "annotation-team-a",
          "交接：无外部固定文件的人工 handover 绑定确认名单摘要并记录操作者/时间");

    const EngineResult handoverWrongDigest = fixture.request(
        "plan-record",
        {{"plan_id", strPlan1},
         {"expected_revision", 1},
         {"kind", "handover"},
         {"reason", "wrong roster"},
         {"handover",
          {{"work_type", "annotation"},
           {"recipient", "annotation-team-a"},
           {"manifest_sha256", std::string(64, '0')}}}},
        "idem-handover-2");
    check(handoverWrongDigest.m_nStatus == 409 &&
              handoverWrongDigest.m_jsBody["error"].value("code", "") == "evidence_changed",
          "交接：名单摘要与该确认版本不一致时 409，不写入");

    const EngineResult handoverUnknownField = fixture.request(
        "plan-record",
        {{"plan_id", strPlan1},
         {"expected_revision", 1},
         {"kind", "handover"},
         {"reason", "unknown field"},
         {"handover",
          {{"work_type", "annotation"},
           {"recipient", "annotation-team-a"},
           {"manifest_sha256", strSelectionDigest},
           {"extra", "not allowed"}}}},
        "idem-handover-3");
    check(handoverUnknownField.m_nStatus == 400,
          "交接：未知字段被拒绝，正文必须规范");

    const EngineResult confirm2 = fixture.request(
        "plan-confirm",
        {{"plan_id", strPlan2}, {"expected_revision", 1}, {"reason", "manager confirmed"}},
        "idem-confirm-2");
    check(confirm2.m_nStatus == 409 &&
              confirm2.m_jsBody["error"].value("code", "") == "work_conflict",
          "确认：同一工作项被其他确认计划占用时 409，不替换名单");

    const EngineResult reviseConfirmed = fixture.request(
        "plan-revise",
        {{"plan_id", strPlan1},
         {"expected_revision", 1},
         {"change_reason", "reconfirm with frozen previous work"}},
        "idem-revise-1");
    check(reviseConfirmed.m_nStatus == 200 &&
              reviseConfirmed.m_jsBody.value("status", "") == "draft" &&
              reviseConfirmed.m_jsBody.value("revision", 0ULL) == 2 &&
              reviseConfirmed.m_jsBody.value("confirmed_revision", 0ULL) == 1,
          "修订：已确认版本可生成新草稿，保留 confirmed_revision");
    std::set<std::string> setPriorSelected;
    for (const sp::Json &jsPriorSelected :
         plan1.m_jsBody.value("groups", sp::Json::array())[0]
             .value("selected", sp::Json::array())) {
        setPriorSelected.insert(jsPriorSelected.value("episode_id", ""));
    }
    const sp::Json jsRevisedSelected =
        reviseConfirmed.m_jsBody.value("groups", sp::Json::array())[0]
            .value("selected", sp::Json::array());
    bool bNoReservedReused = true;
    for (const sp::Json &jsRevisedEntry : jsRevisedSelected) {
        if (setPriorSelected.contains(jsRevisedEntry.value("episode_id", ""))) {
            bNoReservedReused = false;
        }
    }
    check(!jsRevisedSelected.empty() && bNoReservedReused,
          "修订：重新生成名单排除同一计划已占用的工作");

    g_strFakeRecordPlanId = strPlan1;
    g_u64FakeRecordPlanRevision = 1;
    const EngineResult record1 = fixture.request(
        "plan-record",
        {{"plan_id", strPlan1},
         {"expected_revision", 1},
         {"kind", "receipt"},
         {"reason", "external receipt"},
         {"artifact", alArtifact('f')},
         {"declared", {{"qualified_count", 2}}}},
        "idem-record-1");
    check(record1.m_nStatus == 200 &&
              record1.m_jsBody.value("counts_toward_target", true) == false,
          "追加：外部自报合格数不计入合格示范");

    g_strFakeRecordPlanId = strPlan2;
    const EngineResult mismatchRecord = fixture.request(
        "plan-record",
        {{"plan_id", strPlan1},
         {"expected_revision", 1},
         {"kind", "receipt"},
         {"reason", "result belongs to another plan"},
         {"artifact", alArtifact('2')}},
        "idem-record-mismatch");
    check(mismatchRecord.m_nStatus == 422 &&
              mismatchRecord.m_jsBody["error"].value("code", "") == "invalid_evidence",
          "追加：归一化结果声明了别的计划时拒绝");
    g_strFakeRecordPlanId = strPlan1;

    const EngineResult cancel1 = fixture.request(
        "plan-cancel",
        {{"plan_id", strPlan1}, {"expected_revision", 2}, {"reason", "superseded"}},
        "idem-cancel-1");
    check(cancel1.m_nStatus == 200 &&
              cancel1.m_jsBody.value("status", "") == "cancelled",
          "取消：追加独立取消事件");
    check(fixture.m_pMeta
              ->getGeneric(MetaState::cfMeta(),
                           alKey("active-learning/reservation/", kAlProject,
                                 "episode/" + sp::engine::encodeSegment("ep-1")))
              .has_value(),
          "取消：已占用的工作不自动释放");
    const EngineResult reviseCancelled = fixture.request(
        "plan-revise",
        {{"plan_id", strPlan1},
         {"expected_revision", 2},
         {"change_reason", "cancelled plan must stay closed"}},
        "idem-revise-cancelled");
    check(reviseCancelled.m_nStatus == 409 &&
              reviseCancelled.m_jsBody["error"].value("code", "") == "invalid_state",
          "修订：取消后的计划保持关闭");

    const EngineResult recordAfterCancel = fixture.request(
        "plan-record",
        {{"plan_id", strPlan1},
         {"expected_revision", 1},
         {"kind", "issue"},
         {"reason", "post-cancel evidence"},
         {"artifact", alArtifact('0')}},
        "idem-record-2");
    check(recordAfterCancel.m_nStatus == 200,
          "追加：取消后的已确认版本仍可追加其实际执行结果");

    g_strFakeRecordPlanId = strPlan2;
    g_u64FakeRecordPlanRevision = 1;
    const EngineResult recordDraft = fixture.request(
        "plan-record",
        {{"plan_id", strPlan2},
         {"expected_revision", 1},
         {"kind", "receipt"},
         {"reason", "draft is not confirmed"},
         {"artifact", alArtifact('1')}},
        "idem-record-draft");
    check(recordDraft.m_nStatus == 409 &&
              recordDraft.m_jsBody["error"].value("code", "") == "invalid_state",
          "追加：未确认草稿不能追加执行结果");

    const EngineResult exported = fixture.request(
        "plan-export", {{"plan_id", strPlan1}, {"revision", 1}}, "");
    check(exported.m_nStatus == 200 &&
              exported.m_jsBody.value("export_version", 0) == 1 &&
              exported.m_jsBody.contains("plan") &&
              exported.m_jsBody["plan"].value("selection_digest", "").size() == 64,
          "导出：返回离线可传递的固定计划与摘要");
    const sp::Json jsExportPlan = exported.m_jsBody.value("plan", sp::Json::object());
    check(jsExportPlan.value("groups", sp::Json::array())[0]
                  .value("selected", sp::Json::array())[0]
                  .contains("evidence") &&
              exported.m_jsBody.value("records", sp::Json::array()).size() >= 1,
          "导出：携带逐条固定版本证据与独立登记的结果记录");
}

// 正额度但实际使用证据范围不完整：草稿可保留为待补证，确认必须 409 且不产生数字短缺。
void testIncompleteUsageBlocksConfirm(const fs::path &pathRoot) {
    AlFixture fixture(pathRoot / "incomplete-usage");
    g_bFakeUsageIncomplete = true;
    const EngineResult fb = fixture.request(
        "feedback-register",
        {{"artifact", alArtifact('4')}, {"review_reason", "feedback"}},
        "incomplete-feedback");
    const std::string strFeedbackId = fb.m_jsBody.value("feedback_id", "");
    const EngineResult inv = fixture.request(
        "inventory-freeze",
        {{"artifact", alArtifact('5')}, {"review_reason", "inventory"}},
        "incomplete-inventory");
    const std::string strInventoryId = inv.m_jsBody.value("inventory_id", "");
    const EngineResult plan = fixture.request(
        "plan-create",
        {{"expected_revision", 0},
         {"inventory_id", strInventoryId},
         {"feedback_refs",
          sp::Json::array({{{"feedback_id", strFeedbackId}, {"revision", 1}}})},
         {"groups", alGroupRequest()}},
        "incomplete-plan");
    check(plan.m_nStatus == 201, "使用范围：不完整证据仍可保存待补证草稿");
    const sp::Json jsGroup = plan.m_jsBody.value("groups", sp::Json::array())[0];
    check(jsGroup.value("status", "") != "complete" &&
              jsGroup["annotation_shortfall"].is_null(),
          "使用范围：不完整时不给出确定性名单或数字短缺");
    const std::string strPlanId = plan.m_jsBody.value("plan_id", "");
    const EngineResult confirm = fixture.request(
        "plan-confirm",
        {{"plan_id", strPlanId}, {"expected_revision", 1}, {"reason", "confirm"}},
        "incomplete-confirm");
    check(confirm.m_nStatus == 409 &&
              confirm.m_jsBody["error"].value("code", "") == "evidence_unavailable",
          "使用范围：正额度分组不完整时确认 409");
    g_bFakeUsageIncomplete = false;
}

// 正额度但报告固定成员表未被库存隔离声明精确覆盖：草稿创建被阻断；零额度可保存草稿。
void testUnprovenIsolationBlocksPositiveQuota(const fs::path &pathRoot) {
    AlFixture fixture(pathRoot / "unproven-isolation");
    g_bFakeUnprovenMembership = true;
    const EngineResult fb = fixture.request(
        "feedback-register",
        {{"artifact", alArtifact('8')}, {"review_reason", "membership mismatch"}},
        "unproven-feedback");
    const std::string strFeedbackId = fb.m_jsBody.value("feedback_id", "");
    const EngineResult inv = fixture.request(
        "inventory-freeze",
        {{"artifact", alArtifact('9')}, {"review_reason", "inventory"}},
        "unproven-inventory");
    const std::string strInventoryId = inv.m_jsBody.value("inventory_id", "");
    const EngineResult blocked = fixture.request(
        "plan-create",
        {{"expected_revision", 0},
         {"inventory_id", strInventoryId},
         {"feedback_refs",
          sp::Json::array({{{"feedback_id", strFeedbackId}, {"revision", 1}}})},
         {"groups", alGroupRequest()}},
        "unproven-plan-positive");
    check(blocked.m_nStatus == 409 &&
              blocked.m_jsBody["error"].value("code", "") == "isolation_unproven",
          "隔离：正额度计划缺少精确覆盖的固定成员表时 409，不生成名单/短缺");

    sp::Json jsZero = alGroupRequest();
    jsZero[0]["annotation_quota"] = uint64_t{0};
    const EngineResult zeroQuota = fixture.request(
        "plan-create",
        {{"expected_revision", 0},
         {"inventory_id", strInventoryId},
         {"feedback_refs",
          sp::Json::array({{{"feedback_id", strFeedbackId}, {"revision", 1}}})},
         {"groups", jsZero}},
        "unproven-plan-zero");
    check(zeroQuota.m_nStatus == 201 &&
              zeroQuota.m_jsBody.value("groups", sp::Json::array())[0]
                      .value("selected_count", 0ULL) == 0,
          "隔离：零额度草稿可保存且不生成选择名单");
    g_bFakeUnprovenMembership = false;
}

// 实际复采结果只在精确历史确认后、证据已核验且未被占用/隔离时才计数。
void testRecollectionCredit(const fs::path &pathRoot) {
    AlFixture fixture(pathRoot / "recollection-credit");
    g_bFakeUnprovenMembership = false;
    g_bFakeUsageIncomplete = false;
    const EngineResult fb = fixture.request(
        "feedback-register",
        {{"artifact", alArtifact('a')}, {"review_reason", "feedback"}},
        "credit-feedback");
    const std::string strFeedbackId = fb.m_jsBody.value("feedback_id", "");
    const EngineResult inv = fixture.request(
        "inventory-freeze",
        {{"artifact", alArtifact('b')}, {"review_reason", "inventory"}},
        "credit-inventory");
    const std::string strInventoryId = inv.m_jsBody.value("inventory_id", "");
    sp::Json jsGroup = alGroupRequest();
    jsGroup[0]["annotation_quota"] = uint64_t{0};
    jsGroup[0]["recollection_target"] = uint64_t{1};
    const EngineResult plan = fixture.request(
        "plan-create",
        {{"expected_revision", 0},
         {"inventory_id", strInventoryId},
         {"feedback_refs",
          sp::Json::array({{{"feedback_id", strFeedbackId}, {"revision", 1}}})},
         {"groups", jsGroup}},
        "credit-plan");
    check(plan.m_nStatus == 201, "复采计数：创建正复采目标计划");
    const std::string strPlanId = plan.m_jsBody.value("plan_id", "");
    const EngineResult confirm = fixture.request(
        "plan-confirm",
        {{"plan_id", strPlanId}, {"expected_revision", 1}, {"reason", "confirmed"}},
        "credit-confirm");
    check(confirm.m_nStatus == 200, "复采计数：确认计划");
    alSetConfirmationTime(fixture, strPlanId, "2020-01-01T00:00:00Z");

    const auto fnEpisode = [](const std::string &strEpisode,
                              const std::string &strSource,
                              const std::string &strBatch,
                              const std::string &strTask,
                              const std::string &strScene,
                              const std::string &strStartedAt) {
        return sp::Json{{"episode_id", strEpisode},
                        {"qualified_evidence",
                         {{"episode_id", strEpisode},
                          {"source_group_id", strSource},
                          {"collection_batch_id", strBatch},
                          {"task_id", strTask},
                          {"scene_id", strScene},
                          {"started_at", strStartedAt}}}};
    };
    g_strFakeRecordPlanId = strPlanId;
    g_u64FakeRecordPlanRevision = 1;
    g_strFakeResultId = "result-1";
    g_u64FakeResultRevision = 1;
    g_jsFakeRecordEpisodes = sp::Json::array(
        {fnEpisode("new-ep-1", hex64('5'), "new-batch-1", "task-1", "scene-1",
                   "2020-02-01T00:00:00Z")});
    const EngineResult positive = fixture.request(
        "plan-record",
        {{"plan_id", strPlanId},
         {"expected_revision", 1},
         {"kind", "recollection"},
         {"reason", "verified recollection delivery"},
         {"artifact", alArtifact('6')}},
        "credit-record-1");
    check(positive.m_nStatus == 200 &&
              positive.m_jsBody.value("counts_toward_target", false) &&
              positive.m_jsBody["credit"].value("credited", sp::Json::array()).size() == 1 &&
              positive.m_jsBody["recollection_progress"][0]
                      .value("qualified_count", 0ULL) == 1,
          "复采计数：核验通过的新增结果计入分组进度");

    const EngineResult duplicate = fixture.request(
        "plan-record",
        {{"plan_id", strPlanId},
         {"expected_revision", 1},
         {"kind", "recollection"},
         {"reason", "verified recollection delivery"},
         {"artifact", alArtifact('6')}},
        "credit-record-1b");
    check(duplicate.m_nStatus == 200 &&
              duplicate.m_jsBody["recollection_progress"][0]
                      .value("qualified_count", 0ULL) == 1,
          "复采计数：同一 result_id/revision 同内容重放不重复计数");

    const std::string strHeldBatch = "new-batch-held";
    const std::string strHeldSource = hex64('d');
    check(fixture.m_pMeta->putGeneric(
              MetaState::cfMeta(),
              "training/split/" + sp::engine::encodeSegment(kAlProject) +
                  sp::engine::encodeSegment(strHeldBatch),
              sp::dumpJson({{"split", "val"}})),
          "复采计数：种入批次 val 归属");
    check(fixture.m_pMeta->putGeneric(
              MetaState::cfMeta(),
              "training/source-split/" + sp::engine::encodeSegment(kAlProject) +
                  sp::engine::encodeSegment(strHeldSource),
              sp::dumpJson({{"split", "test"}})),
          "复采计数：种入来源 test 归属");
    g_strFakeResultId = "result-held";
    g_jsFakeRecordEpisodes = sp::Json::array(
        {fnEpisode("new-ep-held", strHeldSource, strHeldBatch, "task-1", "scene-1",
                   "2020-04-01T00:00:00Z")});
    const EngineResult held = fixture.request(
        "plan-record",
        {{"plan_id", strPlanId},
         {"expected_revision", 1},
         {"kind", "recollection"},
         {"reason", "current split holds new batch/source"},
         {"artifact", alArtifact('1')}},
        "credit-record-held");
    check(held.m_nStatus == 200 &&
              !held.m_jsBody.value("counts_toward_target", true) &&
              held.m_jsBody["recollection_progress"][0]
                      .value("qualified_count", 0ULL) == 1,
          "复采计数：当前批次/来源已有 val/test 归属时拒绝计数");
    g_strFakeResultId = "result-held-source";
    g_jsFakeRecordEpisodes = sp::Json::array(
        {fnEpisode("new-ep-held-source", strHeldSource, "new-batch-held-source", "task-1",
                   "scene-1", "2020-04-02T00:00:00Z")});
    const EngineResult heldSource = fixture.request(
        "plan-record",
        {{"plan_id", strPlanId},
         {"expected_revision", 1},
         {"kind", "recollection"},
         {"reason", "current source split hold"},
         {"artifact", alArtifact('3')}},
        "credit-record-held-source");
    check(heldSource.m_nStatus == 200 &&
              !heldSource.m_jsBody.value("counts_toward_target", true) &&
              heldSource.m_jsBody["recollection_progress"][0]
                      .value("qualified_count", 0ULL) == 1,
          "复采计数：仅来源被 val/test 持有时同样拒绝计数");

    g_strFakeResultId = "result-2";
    g_u64FakeResultRevision = 1;
    g_jsFakeRecordEpisodes = sp::Json::array(
        {fnEpisode("new-ep-2", hex64('6'), "new-batch-2", "task-2", "scene-2",
                   "2020-03-01T00:00:00Z")});
    const EngineResult wrongGroup = fixture.request(
        "plan-record",
        {{"plan_id", strPlanId},
         {"expected_revision", 1},
         {"kind", "recollection"},
         {"reason", "wrong group result"},
         {"artifact", alArtifact('7')}},
        "credit-record-2");
    check(wrongGroup.m_nStatus == 200 &&
              !wrongGroup.m_jsBody.value("counts_toward_target", true) &&
              wrongGroup.m_jsBody["recollection_progress"][0]
                      .value("qualified_count", 0ULL) == 1,
          "复采计数：不属于计划分组的证据不计数");

    g_strFakeResultId = "result-3";
    g_jsFakeRecordEpisodes = sp::Json::array(
        {fnEpisode("new-ep-3", hex64('7'), "new-batch-3", "task-1", "scene-1",
                   "2000-01-01T00:00:00Z")});
    const EngineResult stale = fixture.request(
        "plan-record",
        {{"plan_id", strPlanId},
         {"expected_revision", 1},
         {"kind", "recollection"},
         {"reason", "stale result"},
         {"artifact", alArtifact('8')}},
        "credit-record-3");
    check(stale.m_nStatus == 200 &&
              !stale.m_jsBody.value("counts_toward_target", true),
          "复采计数：确认前的采集时间不计数");

    g_strFakeResultId = "result-4";
    g_jsFakeRecordEpisodes = sp::Json::array(
        {fnEpisode("new-ep-1", hex64('8'), "new-batch-4", "task-1", "scene-1",
                   "2021-01-01T00:00:00Z")});
    const EngineResult duplicateEpisode = fixture.request(
        "plan-record",
        {{"plan_id", strPlanId},
         {"expected_revision", 1},
         {"kind", "recollection"},
         {"reason", "duplicate episode"},
         {"artifact", alArtifact('9')}},
        "credit-record-4");
    check(duplicateEpisode.m_nStatus == 200 &&
              !duplicateEpisode.m_jsBody.value("counts_toward_target", true),
          "复采计数：跨交付同一 episode 不重复计数");

    g_strFakeResultId = "result-future";
    g_jsFakeRecordEpisodes = sp::Json::array(
        {fnEpisode("new-ep-future", hex64('b'), "new-batch-future", "task-1", "scene-1",
                   "2099-01-01T00:00:00Z")});
    const EngineResult future = fixture.request(
        "plan-record",
        {{"plan_id", strPlanId},
         {"expected_revision", 1},
         {"kind", "recollection"},
         {"reason", "future capture time"},
         {"artifact", alArtifact('3')}},
        "credit-record-future");
    check(future.m_nStatus == 200 &&
              !future.m_jsBody.value("counts_toward_target", true) &&
              future.m_jsBody["recollection_progress"][0]
                      .value("qualified_count", 0ULL) == 1,
          "复采计数：晚于命令记录时间的采集时间不计数，已匹配计数保持不变");

    // 同一秒歧义：直接 apply 固定命令时间，采集秒与命令秒完全相同 → 保守不计数。
    const std::string strSameSecondAt = "2020-02-01T00:00:00Z";
    sp::Json jsSameRecord = {{"kind", "record"},
                             {"plan_id", strPlanId},
                             {"plan_revision", 1},
                             {"result_id", "result-same-second"},
                             {"revision", 1},
                             {"episodes",
                              sp::Json::array(
                                  {fnEpisode("new-ep-same-second", hex64('e'),
                                             "new-batch-same-second", "task-1", "scene-1",
                                             strSameSecondAt)})}};
    const int64_t i64SameSecondMs = alEpochMs(strSameSecondAt);
    sp::Json jsSameCommand = {
        {"op", cmd::kActiveLearningV1},
        {"cv", cmd::kActiveLearningCommandVersion},
        {"operation", "plan-record"},
        {"project_id", kAlProject},
        {"actor_id", fixture.m_strUser},
        {"session_digest", fixture.m_strSession},
        {"permission", "data.manage"},
        {"now_ms", i64SameSecondMs},
        {"created_at", strSameSecondAt},
        {"idempotency_tenant", kAlProject},
        {"idempotency_key", "same-second-credit-key"},
        {"idempotency_fingerprint", sp::sha256Hex("same-second-credit")},
        {"idempotency_status", 200},
        {"idempotency_created_at_ms", i64SameSecondMs},
        {"input",
         {{"plan_id", strPlanId},
          {"expected_revision", 1},
          {"kind", "recollection"},
          {"reason", "same second capture"},
          {"artifact", alArtifact('2')},
          {"prepared", {{"record", jsSameRecord}, {"guards", sp::Json::object()}}},
          {"evidence_digest", sp::sha256Hex(sp::canonicalJson(jsSameRecord))}}}};
    const sp::Json jsSameApplied = sp::parseJsonStrict(
        applyCommandForTest(fixture.m_engine, sp::dumpJson(jsSameCommand)),
        "same second credit");
    check(jsSameApplied.value("ok", false) &&
              !jsSameApplied.value("response", sp::Json::object())
                   .value("counts_toward_target", true) &&
              jsSameApplied.value("response", sp::Json::object())
                      ["recollection_progress"][0]
                      .value("qualified_count", 0ULL) == 1,
          "复采计数：采集秒与命令秒相同视为歧义，不计数");

    const std::string strInventoryKey =
        alKey("active-learning/inventory/", kAlProject,
              sp::engine::encodeSegment(strInventoryId));
    check(fixture.m_pMeta->applyBatch({MetaState::rawDelete(MetaState::cfMeta(),
                                                            strInventoryKey)}),
          "复采计数：删除固定库存以验证缺失时不计数");
    g_strFakeResultId = "result-no-inventory";
    g_jsFakeRecordEpisodes = sp::Json::array(
        {fnEpisode("new-ep-no-inventory", hex64('c'), "new-batch-no-inventory",
                   "task-1", "scene-1", "2020-02-02T00:00:00Z")});
    const EngineResult noInventory = fixture.request(
        "plan-record",
        {{"plan_id", strPlanId},
         {"expected_revision", 1},
         {"kind", "recollection"},
         {"reason", "inventory missing"},
         {"artifact", alArtifact('4')}},
        "credit-record-no-inventory");
    check(noInventory.m_nStatus == 200 &&
              !noInventory.m_jsBody.value("counts_toward_target", true) &&
              noInventory.m_jsBody["recollection_progress"][0]
                      .value("qualified_count", 0ULL) == 1,
          "复采计数：固定库存记录缺失时拒绝计数");

    g_strFakeResultId = "result-1";
    g_jsFakeRecordEpisodes = sp::Json::array(
        {fnEpisode("new-ep-1", hex64('a'), "different-batch", "task-1", "scene-1",
                   "2020-02-01T00:00:00Z")});
    const EngineResult conflict = fixture.request(
        "plan-record",
        {{"plan_id", strPlanId},
         {"expected_revision", 1},
         {"kind", "recollection"},
         {"reason", "same result id different content"},
         {"artifact", alArtifact('0')}},
        "credit-record-5");
    check(conflict.m_nStatus == 409 &&
              conflict.m_jsBody["error"].value("code", "") == "record_conflict",
          "复采计数：同一 result_id/revision 异内容 409");

    const EngineResult detail = fixture.request(
        "plan-get", {{"plan_id", strPlanId}, {"revision", 1}}, "");
    check(detail.m_nStatus == 200 &&
              detail.m_jsBody["recollection_progress"][0]
                      .value("qualified_count", 0ULL) == 1 &&
              detail.m_jsBody.value("records", sp::Json::array())[0].contains("credit"),
          "复采计数：详情暴露进度与逐条未核验/已核验来源");
    const EngineResult exported = fixture.request(
        "plan-export", {{"plan_id", strPlanId}, {"revision", 1}}, "");
    check(exported.m_nStatus == 200 &&
              exported.m_jsBody["recollection_progress"][0]
                      .value("qualified_count", 0ULL) == 1,
          "复采计数：导出携带分组进度");
    g_strFakeResultId.clear();
    g_jsFakeRecordEpisodes = sp::Json::array();
}

// 历史已确认版本被更新版本取代后，仍必须能追加自己的结果并导出固定身份。
void testHistoricalConfirmedRevision(const fs::path &pathRoot) {
    AlFixture fixture(pathRoot / "historical");
    const EngineResult inv = fixture.request(
        "inventory-freeze",
        {{"artifact", alArtifact('a')}, {"review_reason", "inventory"}},
        "hist-inventory");
    const std::string strInventoryId = inv.m_jsBody.value("inventory_id", "");
    const EngineResult fb = fixture.request(
        "feedback-register",
        {{"artifact", alArtifact('b')}, {"review_reason", "feedback"}},
        "hist-feedback");
    const std::string strFeedbackId = fb.m_jsBody.value("feedback_id", "");
    const EngineResult plan = fixture.request(
        "plan-create",
        {{"expected_revision", 0},
         {"inventory_id", strInventoryId},
         {"feedback_refs",
          sp::Json::array({{{"feedback_id", strFeedbackId}, {"revision", 1}}})},
         {"groups", alGroupRequest()}},
        "hist-plan");
    const std::string strPlanId = plan.m_jsBody.value("plan_id", "");
    const EngineResult confirm = fixture.request(
        "plan-confirm",
        {{"plan_id", strPlanId}, {"expected_revision", 1}, {"reason", "confirmed"}},
        "hist-confirm");
    check(confirm.m_nStatus == 200, "历史版本：第 1 版确认");

    // 模拟后续版本取代：写入第 2 版与确认事件，把 state 指向第 2 版；第 1 版正文保持不可变。
    const std::string strStateKey = alKey("active-learning/plan-state/", kAlProject,
                                          sp::engine::encodeSegment(strPlanId));
    const auto optState = fixture.m_pMeta->getGeneric(MetaState::cfMeta(), strStateKey);
    check(optState.has_value(), "历史版本：计划状态可读");
    if (!optState.has_value()) {
        std::cerr << "historical plan-create status=" << plan.m_nStatus << ": " << plan.m_jsBody.dump() << '\n';
        return;
    }
    sp::Json jsState = sp::parseJsonStrict(*optState, "state");
    sp::Json jsPlan2 = plan.m_jsBody;
    jsPlan2["revision"] = uint64_t{2};
    const std::string strRevision2Key =
        alKey("active-learning/plan/", kAlProject,
              sp::engine::encodeSegment(strPlanId) + "/" +
                  std::string(20 - std::to_string(2).size(), '0') + "2");
    check(fixture.m_pMeta->putGeneric(MetaState::cfMeta(), strRevision2Key,
                                      sp::dumpJson(jsPlan2)),
          "历史版本：写入第 2 版");
    const uint64_t u64EventSeq = jsState.value("event_seq", uint64_t{0}) + 1;
    const std::string strEventKey =
        alKey("active-learning/plan-event/", kAlProject,
              sp::engine::encodeSegment(strPlanId) + "/" +
                  std::string(20 - std::to_string(u64EventSeq).size(), '0') +
                  std::to_string(u64EventSeq));
    check(fixture.m_pMeta->putGeneric(
              MetaState::cfMeta(), strEventKey,
              sp::dumpJson({{"seq", u64EventSeq},
                            {"event",
                             {{"type", "confirmed"},
                              {"revision", uint64_t{2}},
                              {"reason", "new revision"},
                              {"by", "manager"},
                              {"at", "2026-11-25T01:00:00Z"}}}})),
          "历史版本：追加第 2 版确认事件");
    jsState["current_revision"] = uint64_t{2};
    jsState["confirmed_revision"] = uint64_t{2};
    jsState["event_seq"] = u64EventSeq;
    check(fixture.m_pMeta->putGeneric(MetaState::cfMeta(), strStateKey,
                                      sp::dumpJson(jsState)),
          "历史版本：状态指向第 2 版");

    g_strFakeRecordPlanId = strPlanId;
    g_u64FakeRecordPlanRevision = 1;
    const EngineResult historicalRecord = fixture.request(
        "plan-record",
        {{"plan_id", strPlanId},
         {"expected_revision", 1},
         {"kind", "handover"},
         {"reason", "handover against original confirmed revision"},
         {"artifact", alArtifact('c')}},
        "hist-record");
    check(historicalRecord.m_nStatus == 200 &&
              historicalRecord.m_jsBody.value("revision", 0ULL) == 1,
          "历史版本：被取代的第 1 版仍可追加自己的交接结果");

    const EngineResult historicalExport = fixture.request(
        "plan-export", {{"plan_id", strPlanId}, {"revision", 1}}, "");
    check(historicalExport.m_nStatus == 200 &&
              historicalExport.m_jsBody.value("revision", 0ULL) == 1,
          "历史版本：被取代的第 1 版仍可导出固定身份");
}

// 采集任务来源只读解析：只接受同项目已确认修订的正复采目标分组；精确摘要以计划正文
// 规范 SHA 为准，而不是 selection_digest；历史已确认版本可读但标记为非当前。
void testCollectionPlanSource(const fs::path &pathRoot) {
    AlFixture fixture(pathRoot / "collection-plan-source");
    const EngineResult fb = fixture.request(
        "feedback-register",
        {{"artifact", alArtifact('a')}, {"review_reason", "feedback"}},
        "cps-feedback");
    check(fb.m_nStatus == 201, "采集来源：反馈登记");
    const std::string strFeedbackId = fb.m_jsBody.value("feedback_id", "");
    const EngineResult inv = fixture.request(
        "inventory-freeze",
        {{"artifact", alArtifact('e')}, {"review_reason", "inventory"}},
        "cps-inventory");
    check(inv.m_nStatus == 201, "采集来源：库存冻结");
    const std::string strInventoryId = inv.m_jsBody.value("inventory_id", "");
    const sp::Json jsFeedbackRefs =
        sp::Json::array({{{"feedback_id", strFeedbackId}, {"revision", 1}}});

    const auto fnResolve = [&](const sp::Json &jsPlanRef, const std::string &strTaskId,
                               const std::string &strSceneId) {
        return sp::engine::resolveCollectionPlanSource(
            *fixture.m_pMeta, kAlProject, jsPlanRef, strTaskId, strSceneId);
    };

    // 零复采目标：即使已确认也不能作为采集来源。
    const EngineResult zeroPlan = fixture.request(
        "plan-create",
        {{"expected_revision", 0},
         {"inventory_id", strInventoryId},
         {"feedback_refs", jsFeedbackRefs},
         {"groups", alGroupRequest()}},
        "cps-plan-zero");
    check(zeroPlan.m_nStatus == 201, "采集来源：零目标计划创建");
    const std::string strZeroPlanId = zeroPlan.m_jsBody.value("plan_id", "");
    const EngineResult zeroConfirm = fixture.request(
        "plan-confirm",
        {{"plan_id", strZeroPlanId}, {"expected_revision", 1}, {"reason", "confirm zero"}},
        "cps-confirm-zero");
    check(zeroConfirm.m_nStatus == 200, "采集来源：零目标计划确认");
    const auto zeroSource =
        fnResolve({{"plan_id", strZeroPlanId}, {"revision", 1}}, "task-1", "scene-1");
    check(!zeroSource.m_bOk && zeroSource.m_strCode == "recollection_target_missing",
          "采集来源：零复采目标分组被拒绝");

    const EngineResult positivePlan = fixture.request(
        "plan-create",
        {{"expected_revision", 0},
         {"inventory_id", strInventoryId},
         {"feedback_refs", jsFeedbackRefs},
         {"groups", alRecollectionGroupRequest(2)}},
        "cps-plan-positive");
    check(positivePlan.m_nStatus == 201, "采集来源：正复采目标计划创建");
    const std::string strPlanId = positivePlan.m_jsBody.value("plan_id", "");
    const sp::Json jsDraftRef = {{"plan_id", strPlanId}, {"revision", 1}};

    const auto draftSource = fnResolve(jsDraftRef, "task-1", "scene-1");
    check(!draftSource.m_bOk && draftSource.m_strCode == "revision_not_confirmed",
          "采集来源：草稿修订被拒绝");
    const EngineResult draftDetail = fixture.request(
        "plan-get", {{"plan_id", strPlanId}}, "");
    check(draftDetail.m_nStatus == 200 && !draftDetail.m_jsBody.contains("plan_ref"),
          "采集来源：草稿只读详情不暴露 plan_ref");

    const EngineResult confirm = fixture.request(
        "plan-confirm",
        {{"plan_id", strPlanId},
         {"expected_revision", 1},
         {"reason", "confirm positive"}},
        "cps-confirm-positive");
    check(confirm.m_nStatus == 200, "采集来源：正复采目标计划确认");
    check(!confirm.m_jsBody.contains("plan_ref"), "采集来源：写响应不新增 plan_ref");

    const auto resolved = fnResolve(jsDraftRef, "task-1", "scene-1");
    check(resolved.m_bOk && resolved.m_strCode == "ok", "采集来源：已确认修订可解析");
    check(resolved.m_strPlanId == strPlanId && resolved.m_u64Revision == 1,
          "采集来源：返回精确 plan_id/revision");
    check(resolved.m_strPlanSha256.size() == 64 &&
              resolved.m_jsPlanRef.value("sha256", "") == resolved.m_strPlanSha256 &&
              resolved.m_jsPlanRef.value("plan_id", "") == strPlanId &&
              resolved.m_jsPlanRef.value("revision", 0ULL) == 1,
          "采集来源：返回权威 plan_ref 与正文 SHA");
    check(resolved.m_strPlanSha256 != confirm.m_jsBody.value("selection_digest", ""),
          "采集来源：摘要取计划正文规范 SHA，不是 selection_digest");
    check(resolved.m_strRevisionStatus == "confirmed" && resolved.m_bCurrentConfirmed,
          "采集来源：当前确认修订标记为 confirmed/current");
    check(!resolved.m_strConfirmedAt.empty(), "采集来源：返回确认时刻");
    check(resolved.m_jsGroup.value("task_id", "") == "task-1" &&
              resolved.m_jsGroup.value("scene_id", "") == "scene-1" &&
              resolved.m_jsGroup.value("recollection_target", 0ULL) == 2,
          "采集来源：返回精确分组与正复采目标");

    const EngineResult detail = fixture.request(
        "plan-get", {{"plan_id", strPlanId}}, "");
    check(detail.m_nStatus == 200 && detail.m_jsBody.contains("plan_ref") &&
              detail.m_jsBody["plan_ref"].value("plan_id", "") == strPlanId &&
              detail.m_jsBody["plan_ref"].value("revision", 0ULL) == 1 &&
              detail.m_jsBody["plan_ref"].value("sha256", "") == resolved.m_strPlanSha256,
          "采集来源：已确认只读详情暴露权威 plan_ref");
    const EngineResult exportBeforeSupersede = fixture.request(
        "plan-export", {{"plan_id", strPlanId}, {"revision", 1}}, "");
    check(exportBeforeSupersede.m_nStatus == 200 &&
              !exportBeforeSupersede.m_jsBody.contains("plan_ref"),
          "采集来源：历史字节导出不新增 plan_ref");

    const auto exact = fnResolve(resolved.m_jsPlanRef, "task-1", "scene-1");
    check(exact.m_bOk && exact.m_strPlanSha256 == resolved.m_strPlanSha256,
          "采集来源：持久化精确 SHA 复核通过");

    sp::Json jsWrongSha = resolved.m_jsPlanRef;
    jsWrongSha["sha256"] = hex64('0');
    const auto wrongSha = fnResolve(jsWrongSha, "task-1", "scene-1");
    check(!wrongSha.m_bOk && wrongSha.m_strCode == "plan_digest_mismatch",
          "采集来源：SHA 不符被拒绝");

    jsWrongSha["sha256"] = "not-a-sha";
    const auto badSha = fnResolve(jsWrongSha, "task-1", "scene-1");
    check(!badSha.m_bOk && badSha.m_strCode == "invalid_reference",
          "采集来源：非规范 SHA 被拒绝");

    sp::Json jsUnknown = resolved.m_jsPlanRef;
    jsUnknown["sha"] = resolved.m_strPlanSha256;
    const auto unknownField = fnResolve(jsUnknown, "task-1", "scene-1");
    check(!unknownField.m_bOk && unknownField.m_strCode == "invalid_reference",
          "采集来源：未识别的 sha 字段不会静默降级");

    const auto missingGroup = fnResolve(resolved.m_jsPlanRef, "task-2", "scene-1");
    check(!missingGroup.m_bOk && missingGroup.m_strCode == "group_not_found",
          "采集来源：缺失任务/场景分组被拒绝");

    const auto crossProject = sp::engine::resolveCollectionPlanSource(
        *fixture.m_pMeta, "other-project", resolved.m_jsPlanRef, "task-1", "scene-1");
    check(!crossProject.m_bOk && crossProject.m_strCode == "plan_not_found",
          "采集来源：跨项目引用被拒绝");

    // 写入第 2 版并确认，使第 1 版成为历史已确认；解析仍准确但标记 superseded。
    const std::string strStateKey = alKey("active-learning/plan-state/", kAlProject,
                                          sp::engine::encodeSegment(strPlanId));
    const auto optState = fixture.m_pMeta->getGeneric(MetaState::cfMeta(), strStateKey);
    check(optState.has_value(), "采集来源：计划状态可读");
    if (!optState.has_value()) return;
    sp::Json jsState = sp::parseJsonStrict(*optState, "state");
    const std::string strPlan1Key =
        alKey("active-learning/plan/", kAlProject,
              sp::engine::encodeSegment(strPlanId) + "/" + alPad20(1));
    const auto optPlan1 = fixture.m_pMeta->getGeneric(MetaState::cfMeta(), strPlan1Key);
    check(optPlan1.has_value(), "采集来源：第 1 版正文可读");
    if (!optPlan1.has_value()) return;
    sp::Json jsPlan2 = sp::parseJsonStrict(*optPlan1, "plan revision");
    jsPlan2["revision"] = uint64_t{2};
    const std::string strPlan2Key =
        alKey("active-learning/plan/", kAlProject,
              sp::engine::encodeSegment(strPlanId) + "/" + alPad20(2));
    check(fixture.m_pMeta->putGeneric(MetaState::cfMeta(), strPlan2Key,
                                      sp::dumpJson(jsPlan2)),
          "采集来源：写入第 2 版");
    const uint64_t u64EventSeq = jsState.value("event_seq", uint64_t{0}) + 1;
    const std::string strEventKey =
        alKey("active-learning/plan-event/", kAlProject,
              sp::engine::encodeSegment(strPlanId) + "/" + alPad20(u64EventSeq));
    check(fixture.m_pMeta->putGeneric(
              MetaState::cfMeta(), strEventKey,
              sp::dumpJson({{"seq", u64EventSeq},
                            {"event",
                             {{"type", "confirmed"},
                              {"revision", uint64_t{2}},
                              {"reason", "new revision"},
                              {"by", "manager"},
                              {"at", "2026-11-26T00:00:00Z"}}}})),
          "采集来源：写入第 2 版确认事件");
    jsState["current_revision"] = uint64_t{2};
    jsState["confirmed_revision"] = uint64_t{2};
    jsState["event_seq"] = u64EventSeq;
    jsState["status"] = "confirmed";
    check(fixture.m_pMeta->putGeneric(MetaState::cfMeta(), strStateKey,
                                      sp::dumpJson(jsState)),
          "采集来源：状态指向第 2 版");

    const auto historical = fnResolve(resolved.m_jsPlanRef, "task-1", "scene-1");
    check(historical.m_bOk && historical.m_strRevisionStatus == "superseded" &&
              !historical.m_bCurrentConfirmed &&
              historical.m_strPlanSha256 == resolved.m_strPlanSha256 &&
              !historical.m_strConfirmedAt.empty(),
          "采集来源：历史已确认修订可读且标记 superseded");
    const auto current =
        fnResolve({{"plan_id", strPlanId}, {"revision", 2}}, "task-1", "scene-1");
    check(current.m_bOk && current.m_strRevisionStatus == "confirmed" &&
              current.m_bCurrentConfirmed &&
              current.m_strConfirmedAt == "2026-11-26T00:00:00Z",
          "采集来源：新确认修订标记为当前");
}

// CT 反馈 staged 写入：复用 AL 复采信用/库存算法；成功才并入父写，内部来源隔离公开
// result_id，历史已确认修订可显式接收反馈且不进入新版本。
void testCollectionPlanFeedback(const fs::path &pathRoot) {
    AlFixture fixture(pathRoot / "collection-plan-feedback");
    const EngineResult fb = fixture.request(
        "feedback-register",
        {{"artifact", alArtifact('a')}, {"review_reason", "feedback"}},
        "ctf-feedback");
    check(fb.m_nStatus == 201, "采集反馈：反馈登记");
    const std::string strFeedbackId = fb.m_jsBody.value("feedback_id", "");
    const EngineResult inv = fixture.request(
        "inventory-freeze",
        {{"artifact", alArtifact('e')}, {"review_reason", "inventory"}},
        "ctf-inventory");
    check(inv.m_nStatus == 201, "采集反馈：库存冻结");
    const std::string strInventoryId = inv.m_jsBody.value("inventory_id", "");
    const sp::Json jsFeedbackRefs =
        sp::Json::array({{{"feedback_id", strFeedbackId}, {"revision", 1}}});

    const EngineResult plan = fixture.request(
        "plan-create",
        {{"expected_revision", 0},
         {"inventory_id", strInventoryId},
         {"feedback_refs", jsFeedbackRefs},
         {"groups", alRecollectionGroupRequest(2)}},
        "ctf-plan");
    check(plan.m_nStatus == 201, "采集反馈：计划创建");
    const std::string strPlanId = plan.m_jsBody.value("plan_id", "");
    const EngineResult confirm = fixture.request(
        "plan-confirm",
        {{"plan_id", strPlanId}, {"expected_revision", 1}, {"reason", "confirm"}},
        "ctf-confirm");
    check(confirm.m_nStatus == 200, "采集反馈：计划确认");
    alSetConfirmationTime(fixture, strPlanId, "2026-11-20T00:00:00Z");

    const auto rev1Source = sp::engine::resolveCollectionPlanSource(
        *fixture.m_pMeta, kAlProject, {{"plan_id", strPlanId}, {"revision", 1}},
        "task-1", "scene-1");
    check(rev1Source.m_bOk && rev1Source.m_bCurrentConfirmed,
          "采集反馈：第 1 版为当前确认");

    const std::function<bool(const std::string &, const sp::Json &)> fnGuard =
        [](const std::string &, const sp::Json &jsGuards) { return jsGuards.is_object(); };
    const int64_t i64Now = alEpochMs("2026-11-27T00:00:00Z");
    const std::string strCreatedAt = "2026-11-22T00:00:00Z";

    const sp::Json jsEp1 = sp::Json::array(
        {alCtQualifiedEpisode("ct-ep-1", hex64('a'), "ct-batch-1", "task-1",
                              "scene-1", "2026-11-21T00:00:00Z")});
    const sp::Json jsRecord1 = alCtFeedbackRecord(
        strPlanId, 1, "ct-result-1", 1, "ct-batch-1", "task-1", "scene-1", jsEp1);
    const sp::Json jsPrepared1 = {{"record", jsRecord1},
                                  {"guards", {{"complete", true}}}};
    const sp::engine::CollectionFeedbackOrigin jsOrigin1 =
        alCtOrigin("ct-closure-1", "ct-batch-1");
    std::vector<sp::engine::MetaState::RawWrite> vWrites;
    const auto staged1 = sp::engine::stageCollectionPlanFeedback(
        *fixture.m_pMeta, kAlProject, "ct-worker", "ct-audit-1", strCreatedAt, i64Now,
        rev1Source.m_jsPlanRef, jsOrigin1, "collection closure feedback",
        alArtifact('c'), jsPrepared1, fnGuard, vWrites);
    check(staged1.m_bOk && staged1.m_strCode == "ok", "采集反馈：staged 写入成功");
    check(staged1.m_u64RecordSeq == 1 &&
              staged1.m_jsResponse.value("counts_toward_target", false) &&
              staged1.m_jsResponse["credit"]
                      .value("credited", sp::Json::array())
                      .size() == 1,
          "采集反馈：复用复采信用算法并计入目标");
    check(staged1.m_strRevisionStatus == "confirmed" && staged1.m_bCurrentConfirmed,
          "采集反馈：当前修订标记");
    check(!vWrites.empty(), "采集反馈：成功返回 AL 写片段");
    check(fixture.m_pMeta->applyBatch(vWrites), "采集反馈：staged 写提交");

    const EngineResult detail1 = fixture.request(
        "plan-get", {{"plan_id", strPlanId}, {"revision", 1}}, "");
    check(detail1.m_nStatus == 200 &&
              detail1.m_jsBody.value("records", sp::Json::array()).size() == 1 &&
              detail1.m_jsBody["recollection_progress"][0]
                      .value("qualified_count", 0ULL) == 1,
          "采集反馈：提交后计划记录与进度各 1 条");

    std::vector<sp::engine::MetaState::RawWrite> vReplay;
    const auto replay = sp::engine::stageCollectionPlanFeedback(
        *fixture.m_pMeta, kAlProject, "ct-worker", "ct-audit-1", strCreatedAt, i64Now,
        rev1Source.m_jsPlanRef, jsOrigin1, "collection closure feedback",
        alArtifact('c'), jsPrepared1, fnGuard, vReplay);
    check(replay.m_bOk && replay.m_u64RecordSeq == staged1.m_u64RecordSeq &&
              vReplay.empty(),
          "采集反馈：同源同内容重放返回首次结果且不再写");

    const sp::Json jsEpGuard = sp::Json::array(
        {alCtQualifiedEpisode("ct-ep-guard", hex64('d'), "ct-batch-guard", "task-1",
                              "scene-1", "2026-11-21T01:00:00Z")});
    const sp::Json jsRecordGuard = alCtFeedbackRecord(
        strPlanId, 1, "ct-result-guard", 1, "ct-batch-guard", "task-1", "scene-1",
        jsEpGuard);
    const sp::Json jsPreparedGuard = {{"record", jsRecordGuard},
                                      {"guards", {{"complete", true}}}};
    const std::function<bool(const std::string &, const sp::Json &)> fnGuardFalse =
        [](const std::string &, const sp::Json &) { return false; };
    std::vector<sp::engine::MetaState::RawWrite> vGuardWrites;
    const auto guardFail = sp::engine::stageCollectionPlanFeedback(
        *fixture.m_pMeta, kAlProject, "ct-worker", "ct-audit-guard", "2026-11-22T01:00:00Z",
        i64Now, rev1Source.m_jsPlanRef, alCtOrigin("ct-closure-guard", "ct-batch-guard"),
        "guard failure", alArtifact('c'), jsPreparedGuard, fnGuardFalse, vGuardWrites);
    check(!guardFail.m_bOk && guardFail.m_strCode == "evidence_unavailable" &&
              vGuardWrites.empty(),
          "采集反馈：守卫失效失败且不追加父写");

    const sp::Json jsEpBatch = sp::Json::array(
        {alCtQualifiedEpisode("ct-ep-batch", hex64('d'), "ct-batch-other", "task-1",
                              "scene-1", "2026-11-21T02:00:00Z")});
    const sp::Json jsRecordBatch = alCtFeedbackRecord(
        strPlanId, 1, "ct-result-batch", 1, "ct-batch-mismatch", "task-1", "scene-1",
        jsEpBatch);
    const sp::Json jsPreparedBatch = {{"record", jsRecordBatch},
                                      {"guards", {{"complete", true}}}};
    std::vector<sp::engine::MetaState::RawWrite> vBatchWrites;
    const auto batchFail = sp::engine::stageCollectionPlanFeedback(
        *fixture.m_pMeta, kAlProject, "ct-worker", "ct-audit-batch", "2026-11-22T02:00:00Z",
        i64Now, rev1Source.m_jsPlanRef,
        alCtOrigin("ct-closure-batch", "ct-batch-mismatch"), "batch mismatch",
        alArtifact('c'), jsPreparedBatch, fnGuard, vBatchWrites);
    check(!batchFail.m_bOk && batchFail.m_strCode == "invalid_evidence" &&
              vBatchWrites.empty(),
          "采集反馈：实际批次与来源不一致失败且不追加父写");

    const sp::Json jsEpGroup = sp::Json::array(
        {alCtQualifiedEpisode("ct-ep-group", hex64('d'), "ct-batch-group", "task-2",
                              "scene-1", "2026-11-21T03:00:00Z")});
    const sp::Json jsRecordGroup = alCtFeedbackRecord(
        strPlanId, 1, "ct-result-group", 1, "ct-batch-group", "task-2", "scene-1",
        jsEpGroup);
    const sp::Json jsPreparedGroup = {{"record", jsRecordGroup},
                                      {"guards", {{"complete", true}}}};
    std::vector<sp::engine::MetaState::RawWrite> vGroupWrites;
    const auto groupFail = sp::engine::stageCollectionPlanFeedback(
        *fixture.m_pMeta, kAlProject, "ct-worker", "ct-audit-group", "2026-11-22T03:00:00Z",
        i64Now, rev1Source.m_jsPlanRef,
        alCtOrigin("ct-closure-group", "ct-batch-group"), "group mismatch",
        alArtifact('c'), jsPreparedGroup, fnGuard, vGroupWrites);
    check(!groupFail.m_bOk && groupFail.m_strCode == "group_not_found" &&
              vGroupWrites.empty(),
          "采集反馈：任务/场景分组不符失败且不追加父写");

    const EngineResult revise = fixture.request(
        "plan-revise",
        {{"plan_id", strPlanId},
         {"expected_revision", 1},
         {"change_reason", "new collection revision"}},
        "ctf-revise");
    check(revise.m_nStatus == 200 &&
              revise.m_jsBody.value("revision", 0ULL) == 2,
          "采集反馈：第 2 版草稿");
    const EngineResult confirm2 = fixture.request(
        "plan-confirm",
        {{"plan_id", strPlanId}, {"expected_revision", 2}, {"reason", "confirm 2"}},
        "ctf-confirm-2");
    check(confirm2.m_nStatus == 200, "采集反馈：第 2 版确认");

    const auto rev1Historical = sp::engine::resolveCollectionPlanSource(
        *fixture.m_pMeta, kAlProject, {{"plan_id", strPlanId}, {"revision", 1}},
        "task-1", "scene-1");
    check(rev1Historical.m_bOk &&
              rev1Historical.m_strRevisionStatus == "superseded" &&
              !rev1Historical.m_bCurrentConfirmed,
          "采集反馈：第 1 版已成为历史");
    const auto rev2Source = sp::engine::resolveCollectionPlanSource(
        *fixture.m_pMeta, kAlProject, {{"plan_id", strPlanId}, {"revision", 2}},
        "task-1", "scene-1");
    check(rev2Source.m_bOk && rev2Source.m_bCurrentConfirmed,
          "采集反馈：第 2 版为当前确认");

    const sp::Json jsEp2 = sp::Json::array(
        {alCtQualifiedEpisode("ct-ep-2", hex64('b'), "ct-batch-2", "task-1",
                              "scene-1", "2026-11-23T00:00:00Z")});
    const sp::Json jsRecord2 = alCtFeedbackRecord(
        strPlanId, 1, "ct-result-2", 1, "ct-batch-2", "task-1", "scene-1", jsEp2);
    const sp::Json jsPrepared2 = {{"record", jsRecord2},
                                  {"guards", {{"complete", true}}}};
    std::vector<sp::engine::MetaState::RawWrite> vHistoricalWrites;
    const auto staged2 = sp::engine::stageCollectionPlanFeedback(
        *fixture.m_pMeta, kAlProject, "ct-worker", "ct-audit-2", "2026-11-24T00:00:00Z",
        i64Now, rev1Historical.m_jsPlanRef, alCtOrigin("ct-closure-2", "ct-batch-2"),
        "historical plan feedback", alArtifact('c'), jsPrepared2, fnGuard,
        vHistoricalWrites);
    check(staged2.m_bOk && staged2.m_u64Revision == 1 &&
              staged2.m_strRevisionStatus == "superseded" &&
              !staged2.m_bCurrentConfirmed,
          "采集反馈：历史已确认修订可显式接收反馈");
    check(fixture.m_pMeta->applyBatch(vHistoricalWrites),
          "采集反馈：历史 staged 写提交");

    const EngineResult detail2 = fixture.request(
        "plan-get", {{"plan_id", strPlanId}, {"revision", 2}}, "");
    check(detail2.m_nStatus == 200 &&
              detail2.m_jsBody.value("records", sp::Json::array()).empty() &&
              detail2.m_jsBody["recollection_progress"][0]
                      .value("qualified_count", 0ULL) == 0,
          "采集反馈：历史反馈不进入新计划版本");
    const EngineResult detail1After = fixture.request(
        "plan-get", {{"plan_id", strPlanId}, {"revision", 1}}, "");
    check(detail1After.m_nStatus == 200 &&
              detail1After.m_jsBody.value("records", sp::Json::array()).size() == 2 &&
              detail1After.m_jsBody["recollection_progress"][0]
                      .value("qualified_count", 0ULL) == 2,
          "采集反馈：历史修订累积自己的记录与进度");

    const sp::Json jsEpPublic = sp::Json::array(
        {alCtQualifiedEpisode("ct-ep-public", hex64('e'), "ct-batch-public", "task-1",
                              "scene-1", "2026-11-21T04:00:00Z")});
    // 公开 plan-record 会经夹具的证据准备缝重写 prepared；用受控全局构造同名
    // result_id 的公开结果，验证 CT 路径不会把它解释为自己的回执。
    g_strFakeRecordPlanId = strPlanId;
    g_u64FakeRecordPlanRevision = 2;
    g_strFakeResultId = "shared-result";
    g_u64FakeResultRevision = 1;
    g_jsFakeRecordEpisodes = jsEpPublic;
    const EngineResult publicRecord = fixture.request(
        "plan-record",
        {{"plan_id", strPlanId},
         {"expected_revision", 2},
         {"kind", "recollection"},
         {"reason", "public result"},
         {"artifact", alArtifact('d')}},
        "ctf-public");
    check(publicRecord.m_nStatus == 200, "采集反馈：公开结果登记成功");
    g_strFakeRecordPlanId.clear();
    g_u64FakeRecordPlanRevision = 1;
    g_strFakeResultId.clear();
    g_u64FakeResultRevision = 1;
    g_jsFakeRecordEpisodes = sp::Json::array();

    const sp::Json jsEpConflict = sp::Json::array(
        {alCtQualifiedEpisode("ct-ep-conflict", hex64('f'), "ct-batch-conflict",
                              "task-1", "scene-1", "2026-11-21T05:00:00Z")});
    const sp::Json jsRecordConflict = alCtFeedbackRecord(
        strPlanId, 2, "shared-result", 1, "ct-batch-conflict", "task-1", "scene-1",
        jsEpConflict);
    const sp::Json jsPreparedConflict = {{"record", jsRecordConflict},
                                         {"guards", {{"complete", true}}}};
    std::vector<sp::engine::MetaState::RawWrite> vConflictWrites;
    const auto conflict = sp::engine::stageCollectionPlanFeedback(
        *fixture.m_pMeta, kAlProject, "ct-worker", "ct-audit-conflict",
        "2026-11-25T00:00:00Z", i64Now, rev2Source.m_jsPlanRef,
        alCtOrigin("ct-closure-conflict", "ct-batch-conflict"), "public result collision",
        alArtifact('c'), jsPreparedConflict, fnGuard, vConflictWrites);
    check(!conflict.m_bOk && conflict.m_strCode == "record_conflict" &&
              conflict.m_jsDetails.value("reason", "") == "foreign_public_result" &&
              vConflictWrites.empty(),
          "采集反馈：公开同 result_id 不被当作 CT 回执");
}

// CT staged 记录仍按原 plan record_seq 进入既有复采复核；复核后的当前未知/无效不改写
// 历史入账，也不依赖 result-ct 结果键。
void testCollectionPlanFeedbackRecheck(const fs::path &pathRoot) {
    AlFixture fixture(pathRoot / "collection-plan-feedback-recheck");
    const EngineResult fb = fixture.request(
        "feedback-register",
        {{"artifact", alArtifact('a')}, {"review_reason", "feedback"}},
        "ctr-feedback");
    check(fb.m_nStatus == 201, "采集复核：反馈登记");
    const std::string strFeedbackId = fb.m_jsBody.value("feedback_id", "");
    const EngineResult inv = fixture.request(
        "inventory-freeze",
        {{"artifact", alArtifact('b')}, {"review_reason", "inventory"}},
        "ctr-inventory");
    check(inv.m_nStatus == 201, "采集复核：库存冻结");
    const std::string strInventoryId = inv.m_jsBody.value("inventory_id", "");
    const EngineResult plan = fixture.request(
        "plan-create",
        {{"expected_revision", 0},
         {"inventory_id", strInventoryId},
         {"feedback_refs",
          sp::Json::array({{{"feedback_id", strFeedbackId}, {"revision", 1}}})},
         {"groups", alRecollectionGroupRequest(1)}},
        "ctr-plan");
    check(plan.m_nStatus == 201, "采集复核：计划创建");
    const std::string strPlanId = plan.m_jsBody.value("plan_id", "");
    const EngineResult confirm = fixture.request(
        "plan-confirm",
        {{"plan_id", strPlanId}, {"expected_revision", 1}, {"reason", "confirm"}},
        "ctr-confirm");
    check(confirm.m_nStatus == 200, "采集复核：计划确认");
    alSetConfirmationTime(fixture, strPlanId, "2026-11-20T00:00:00Z");
    const auto source = sp::engine::resolveCollectionPlanSource(
        *fixture.m_pMeta, kAlProject, {{"plan_id", strPlanId}, {"revision", 1}},
        "task-1", "scene-1");
    check(source.m_bOk && source.m_bCurrentConfirmed, "采集复核：计划来源解析");

    const std::function<bool(const std::string &, const sp::Json &)> fnGuard =
        [](const std::string &, const sp::Json &jsGuards) { return jsGuards.is_object(); };
    const int64_t i64Now = alEpochMs("2026-11-27T00:00:00Z");
    const sp::Json jsEpisodes = sp::Json::array(
        {alCtQualifiedEpisode("ct-r-ep-1", hex64('c'), "ct-r-batch-1", "task-1",
                              "scene-1", "2026-11-21T00:00:00Z")});
    const sp::Json jsRecord = alCtFeedbackRecord(
        strPlanId, 1, "ct-r-result-1", 1, "ct-r-batch-1", "task-1", "scene-1",
        jsEpisodes);
    const sp::Json jsPrepared = {{"record", jsRecord},
                                 {"guards", {{"complete", true}}}};
    const sp::engine::CollectionFeedbackOrigin origin =
        alCtOrigin("ct-r-closure-1", "ct-r-batch-1");
    std::vector<sp::engine::MetaState::RawWrite> vWrites;
    const auto staged = sp::engine::stageCollectionPlanFeedback(
        *fixture.m_pMeta, kAlProject, "ct-worker", "ctr-audit-1",
        "2026-11-22T00:00:00Z", i64Now, source.m_jsPlanRef, origin,
        "ct receipt for recheck", alArtifact('c'), jsPrepared, fnGuard, vWrites);
    check(staged.m_bOk && staged.m_u64RecordSeq == 1 &&
              staged.m_jsResponse["credit"]
                      .value("credited", sp::Json::array())
                      .size() == 1,
          "采集复核：CT staged 记录入账");
    check(fixture.m_pMeta->applyBatch(vWrites), "采集复核：CT staged 写提交");

    const std::string strCtResultKey =
        "active-learning/result-ct/" + sp::engine::encodeSegment(kAlProject) + "/" +
        sp::engine::encodeSegment(strPlanId) + "/" + alPad20(1) + "/" +
        sp::engine::encodeSegment(origin.fingerprint()) + "/" +
        sp::engine::encodeSegment("ct-r-result-1") + "/" + alPad20(1);
    check(fixture.m_pMeta->getGeneric(MetaState::cfMeta(), strCtResultKey).has_value(),
          "采集复核：CT 结果使用 result-ct 命名空间");
    const std::string strPublicResultKey =
        "active-learning/result/" + sp::engine::encodeSegment(kAlProject) + "/" +
        sp::engine::encodeSegment(strPlanId) + "/" + alPad20(1) + "/" +
        sp::engine::encodeSegment("ct-r-result-1") + "/" + alPad20(1);
    check(!fixture.m_pMeta->getGeneric(MetaState::cfMeta(), strPublicResultKey).has_value(),
          "采集复核：CT 结果不写公开 result 键");

    g_strFakeRecheckPlanId = strPlanId;
    g_u64FakeRecheckPlanRevision = 1;

    // 未变化证据：按原 record_seq 复核为当前有效。
    g_jsFakeRecheckEpisodes = jsEpisodes;
    const EngineResult valid = fixture.request(
        "recollection-recheck",
        {{"plan_id", strPlanId},
         {"expected_revision", 1},
         {"record_seq", staged.m_u64RecordSeq},
         {"reason", "unchanged evidence"}},
        "ctr-recheck-valid");
    check(valid.m_nStatus == 200 &&
              valid.m_jsBody.value("target_record_seq", 0ULL) ==
                  staged.m_u64RecordSeq &&
              valid.m_jsBody["checks"][0].value("status", "") == "valid",
          "采集复核：按原 record_seq 复核 CT 记录为当前有效");
    const EngineResult detailValid = fixture.request(
        "plan-get", {{"plan_id", strPlanId}, {"revision", 1}}, "");
    check(detailValid.m_nStatus == 200 &&
              detailValid.m_jsBody["recollection_progress"][0]
                      .value("historical_qualified_count", 0ULL) == 1 &&
              detailValid.m_jsBody["recollection_progress"][0]
                      .value("current_valid_count", 0ULL) == 1,
          "采集复核：复核后历史与当前有效均保留 1");

    // 服务端证据缺失：当前未知，历史入账不变。
    g_jsFakeRecheckEpisodes = sp::Json::array();
    const EngineResult unknown = fixture.request(
        "recollection-recheck",
        {{"plan_id", strPlanId},
         {"expected_revision", 1},
         {"record_seq", staged.m_u64RecordSeq},
         {"reason", "evidence missing"}},
        "ctr-recheck-unknown");
    check(unknown.m_nStatus == 200 &&
              unknown.m_jsBody["checks"][0].value("status", "") == "unknown" &&
              unknown.m_jsBody["checks"][0].value("reason", "") ==
                  "episode_evidence_missing",
          "采集复核：服务端证据缺失复核为当前未知");
    const EngineResult detailUnknown = fixture.request(
        "plan-get", {{"plan_id", strPlanId}, {"revision", 1}}, "");
    check(detailUnknown.m_nStatus == 200 &&
              detailUnknown.m_jsBody["recollection_progress"][0]
                      .value("historical_qualified_count", 0ULL) == 1 &&
              detailUnknown.m_jsBody["recollection_progress"][0]
                      .value("current_valid_count", 0ULL) == 0 &&
              detailUnknown.m_jsBody["recollection_progress"][0]
                      .value("current_unknown_count", 0ULL) == 1,
          "采集复核：当前未知不抹掉历史入账");

    // 服务端 split 变化：当前无效，历史入账仍保留。
    const std::string strSplitKey =
        "training/split/" + sp::engine::encodeSegment(kAlProject) +
        sp::engine::encodeSegment("ct-r-batch-1");
    check(fixture.m_pMeta->putGeneric(MetaState::cfMeta(), strSplitKey,
                                      sp::dumpJson({{"split", "val"}})),
          "采集复核：种入当前批次 val 归属");
    g_jsFakeRecheckEpisodes = jsEpisodes;
    const EngineResult invalid = fixture.request(
        "recollection-recheck",
        {{"plan_id", strPlanId},
         {"expected_revision", 1},
         {"record_seq", staged.m_u64RecordSeq},
         {"reason", "split changed"}},
        "ctr-recheck-invalid");
    check(invalid.m_nStatus == 200 &&
              invalid.m_jsBody["checks"][0].value("status", "") == "invalid" &&
              invalid.m_jsBody["checks"][0].value("reason", "") == "split_not_train",
          "采集复核：服务端 split 变化复核为当前无效");
    const EngineResult detailInvalid = fixture.request(
        "plan-get", {{"plan_id", strPlanId}, {"revision", 1}}, "");
    check(detailInvalid.m_nStatus == 200 &&
              detailInvalid.m_jsBody["recollection_progress"][0]
                      .value("historical_qualified_count", 0ULL) == 1 &&
              detailInvalid.m_jsBody["recollection_progress"][0]
                      .value("current_valid_count", 0ULL) == 0 &&
              detailInvalid.m_jsBody["recollection_progress"][0]
                      .value("current_invalid_count", 0ULL) == 1 &&
              detailInvalid.m_jsBody["recollection_progress"][0]
                      .value("current_unknown_count", 0ULL) == 0,
          "采集复核：当前无效且未知清零，历史入账保留");

    bool bOriginalPreserved = false;
    for (const sp::Json &jsRecordEntry :
         detailInvalid.m_jsBody.value("records", sp::Json::array())) {
        if (jsRecordEntry.value("seq", 0ULL) != staged.m_u64RecordSeq ||
            jsRecordEntry.value("kind", "") != "recollection") {
            continue;
        }
        bOriginalPreserved =
            jsRecordEntry.value("counts_toward_target", false) &&
            jsRecordEntry.value("credit", sp::Json::object())
                    .value("credited", sp::Json::array())
                    .size() == 1 &&
            jsRecordEntry.contains("collection_feedback_origin");
    }
    check(bOriginalPreserved, "采集复核：原 CT 历史入账与来源标记仍保留");
    check(fixture.m_pMeta->getGeneric(MetaState::cfMeta(), strCtResultKey).has_value(),
          "采集复核：复核不改写 result-ct 结果身份");

    g_strFakeRecheckPlanId.clear();
    g_u64FakeRecheckPlanRevision = 1;
    g_jsFakeRecheckEpisodes = sp::Json::array();
}

// 同一 episode/来源在 CT 与公开 plan-record 之间双向去重：只登记、不二次入账。
void testCollectionPlanFeedbackCrossOriginDedup(const fs::path &pathRoot) {
    AlFixture fixture(pathRoot / "collection-plan-feedback-dedup");
    const EngineResult fb = fixture.request(
        "feedback-register",
        {{"artifact", alArtifact('a')}, {"review_reason", "feedback"}},
        "ctd-feedback");
    check(fb.m_nStatus == 201, "跨来源去重：反馈登记");
    const std::string strFeedbackId = fb.m_jsBody.value("feedback_id", "");
    const EngineResult inv = fixture.request(
        "inventory-freeze",
        {{"artifact", alArtifact('b')}, {"review_reason", "inventory"}},
        "ctd-inventory");
    check(inv.m_nStatus == 201, "跨来源去重：库存冻结");
    const std::string strInventoryId = inv.m_jsBody.value("inventory_id", "");
    const EngineResult plan = fixture.request(
        "plan-create",
        {{"expected_revision", 0},
         {"inventory_id", strInventoryId},
         {"feedback_refs",
          sp::Json::array({{{"feedback_id", strFeedbackId}, {"revision", 1}}})},
         {"groups", alRecollectionGroupRequest(2)}},
        "ctd-plan");
    check(plan.m_nStatus == 201, "跨来源去重：计划创建");
    const std::string strPlanId = plan.m_jsBody.value("plan_id", "");
    const EngineResult confirm = fixture.request(
        "plan-confirm",
        {{"plan_id", strPlanId}, {"expected_revision", 1}, {"reason", "confirm"}},
        "ctd-confirm");
    check(confirm.m_nStatus == 200, "跨来源去重：计划确认");
    alSetConfirmationTime(fixture, strPlanId, "2026-11-20T00:00:00Z");
    const auto source = sp::engine::resolveCollectionPlanSource(
        *fixture.m_pMeta, kAlProject, {{"plan_id", strPlanId}, {"revision", 1}},
        "task-1", "scene-1");
    check(source.m_bOk, "跨来源去重：计划来源解析");

    const std::function<bool(const std::string &, const sp::Json &)> fnGuard =
        [](const std::string &, const sp::Json &jsGuards) { return jsGuards.is_object(); };
    const int64_t i64Now = alEpochMs("2026-11-27T00:00:00Z");

    // 方向一：CT 先入账，公开同 episode/来源后到。
    const sp::Json jsEpA = sp::Json::array(
        {alCtQualifiedEpisode("ct-dedup-a-ep", hex64('a'), "ct-dedup-a-batch",
                              "task-1", "scene-1", "2026-11-21T00:00:00Z")});
    const sp::Json jsRecordA = alCtFeedbackRecord(
        strPlanId, 1, "ct-dedup-a-result", 1, "ct-dedup-a-batch", "task-1",
        "scene-1", jsEpA);
    const sp::Json jsPreparedA = {{"record", jsRecordA},
                                  {"guards", {{"complete", true}}}};
    std::vector<sp::engine::MetaState::RawWrite> vWritesA;
    const auto stagedA = sp::engine::stageCollectionPlanFeedback(
        *fixture.m_pMeta, kAlProject, "ct-worker", "ctd-audit-a",
        "2026-11-22T00:00:00Z", i64Now, source.m_jsPlanRef,
        alCtOrigin("ct-dedup-a-closure", "ct-dedup-a-batch"), "ct first",
        alArtifact('c'), jsPreparedA, fnGuard, vWritesA);
    check(stagedA.m_bOk &&
              stagedA.m_jsResponse["credit"]
                      .value("credited", sp::Json::array())
                      .size() == 1,
          "跨来源去重：CT 先入账");
    check(fixture.m_pMeta->applyBatch(vWritesA), "跨来源去重：CT 先写入提交");

    g_strFakeRecordPlanId = strPlanId;
    g_u64FakeRecordPlanRevision = 1;
    g_strFakeResultId = "legacy-dedup-a-result";
    g_u64FakeResultRevision = 1;
    g_jsFakeRecordEpisodes = jsEpA;
    const EngineResult legacyA = fixture.request(
        "plan-record",
        {{"plan_id", strPlanId},
         {"expected_revision", 1},
         {"kind", "recollection"},
         {"reason", "legacy duplicate after CT"},
         {"artifact", alArtifact('1')}},
        "ctd-legacy-a");
    check(legacyA.m_nStatus == 200 &&
              !legacyA.m_jsBody.value("counts_toward_target", true) &&
              legacyA.m_jsBody["recollection_progress"][0]
                      .value("qualified_count", 0ULL) == 1,
          "跨来源去重：CT 后公开同集不二次入账");

    // 方向二：公开先入账，CT 同 episode/来源后到。
    const sp::Json jsEpB = sp::Json::array(
        {alCtQualifiedEpisode("ct-dedup-b-ep", hex64('b'), "ct-dedup-b-batch",
                              "task-1", "scene-1", "2026-11-21T01:00:00Z")});
    g_strFakeResultId = "legacy-dedup-b-result";
    g_jsFakeRecordEpisodes = jsEpB;
    const EngineResult legacyB = fixture.request(
        "plan-record",
        {{"plan_id", strPlanId},
         {"expected_revision", 1},
         {"kind", "recollection"},
         {"reason", "legacy first"},
         {"artifact", alArtifact('2')}},
        "ctd-legacy-b");
    check(legacyB.m_nStatus == 200 &&
              legacyB.m_jsBody.value("counts_toward_target", false) &&
              legacyB.m_jsBody["recollection_progress"][0]
                      .value("qualified_count", 0ULL) == 2,
          "跨来源去重：公开先入账同集");

    const sp::Json jsRecordB = alCtFeedbackRecord(
        strPlanId, 1, "ct-dedup-b-result", 1, "ct-dedup-b-batch", "task-1",
        "scene-1", jsEpB);
    const sp::Json jsPreparedB = {{"record", jsRecordB},
                                  {"guards", {{"complete", true}}}};
    std::vector<sp::engine::MetaState::RawWrite> vWritesB;
    const auto stagedB = sp::engine::stageCollectionPlanFeedback(
        *fixture.m_pMeta, kAlProject, "ct-worker", "ctd-audit-b",
        "2026-11-22T01:00:00Z", i64Now, source.m_jsPlanRef,
        alCtOrigin("ct-dedup-b-closure", "ct-dedup-b-batch"), "ct after legacy",
        alArtifact('c'), jsPreparedB, fnGuard, vWritesB);
    check(stagedB.m_bOk &&
              !stagedB.m_jsResponse.value("counts_toward_target", true) &&
              stagedB.m_jsResponse["credit"]
                      .value("credited", sp::Json::array())
                      .empty(),
          "跨来源去重：CT 后同集只登记不二次入账");
    check(fixture.m_pMeta->applyBatch(vWritesB), "跨来源去重：CT 后写入提交");

    const EngineResult detail = fixture.request(
        "plan-get", {{"plan_id", strPlanId}, {"revision", 1}}, "");
    check(detail.m_nStatus == 200 &&
              detail.m_jsBody["recollection_progress"][0]
                      .value("historical_qualified_count", 0ULL) == 2,
          "跨来源去重：双向均未增加历史入账");

    g_strFakeRecordPlanId.clear();
    g_u64FakeRecordPlanRevision = 1;
    g_strFakeResultId.clear();
    g_u64FakeResultRevision = 1;
    g_jsFakeRecordEpisodes = sp::Json::array();
}

}  // namespace

namespace sp::engine {
bool activeLearningWorkflowEnabledForTest(DistributedEngine &engine) {
    return engine.activeLearningWorkflowEnabled();
}
}  // namespace sp::engine

int main() {
    const char *szRoot = std::getenv("SP_ENGINE_UNIT_ROOT");
    const fs::path pathRoot = szRoot != nullptr ? fs::path(szRoot)
                                                : fs::path("/tmp/sp-active-learning-unit");
    fs::create_directories(pathRoot);
    sp::logConfigure((pathRoot / "errors.jsonl").string(),
                     (pathRoot / "audit.jsonl").string(), sp::LogLevel::kError);
    fs::remove_all(pathRoot / "workflow");
    fs::remove_all(pathRoot / "historical");
    fs::remove_all(pathRoot / "collection-plan-source");
    fs::remove_all(pathRoot / "collection-plan-feedback");
    fs::remove_all(pathRoot / "collection-plan-feedback-recheck");
    fs::remove_all(pathRoot / "collection-plan-feedback-dedup");
    testActiveLearningWorkflow(pathRoot);
    testRecollectionCredit(pathRoot);
    testIncompleteUsageBlocksConfirm(pathRoot);
    testUnprovenIsolationBlocksPositiveQuota(pathRoot);
    testHistoricalConfirmedRevision(pathRoot);
    testCollectionPlanSource(pathRoot);
    testCollectionPlanFeedback(pathRoot);
    testCollectionPlanFeedbackRecheck(pathRoot);
    testCollectionPlanFeedbackCrossOriginDedup(pathRoot);
    std::cout << "主动学习工作流：" << g_nEngineChecks << " 项检查，失败 "
              << g_nEngineFailures << " 项\n";
    sp::logShutdown();
    return g_nEngineFailures == 0 ? 0 : 1;
}
