/**
 * @file engine_ai_annotation_provenance_unit.cpp
 * @brief `ai_sources` 纯对账与提交采纳派生的窄单测：纯内存、无引擎/网络/文件/模型。
 *
 * 覆盖：内容不变与 attrs 归一化、移动/调整理由的内容修订保留、删除/恢复与改名不串源、
 * 输入只读、理由与来源的畸形/冲突 fail closed、基数上限，以及提交时 ACCEPT/ADJUST/
 * reason_required 派生。
 */

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

#include "common/jsonutil.h"
#include "engine/ai_annotation_provenance.h"

namespace {

using namespace sp;
using namespace sp::engine::ai;

int g_nChecks = 0;
int g_nFailures = 0;

void check(bool bOk, const std::string &strWhat) {
    ++g_nChecks;
    if (!bOk) {
        ++g_nFailures;
        std::cerr << "FAIL: " << strWhat << "\n";
    }
}

std::string textOf(char cChar, std::size_t nLength) {
    return std::string(nLength, cChar);
}

std::string idOfNumber(std::size_t nNumber) {
    const std::string strDigits = std::to_string(nNumber);
    return std::string(32 - strDigits.size(), '0') + strDigits;
}

const std::string kTaskId = textOf('b', 32);
const std::string kWindowId = textOf('7', 32);
const std::string kSuggestionId = textOf('5', 32);
const std::string kResultDigest = textOf('d', 64);
const std::string kLabelId = textOf('9', 32);
const std::string kEvent1 = textOf('1', 32);
const std::string kEvent2 = textOf('2', 32);
const std::string kEvent3 = textOf('3', 32);

Json makeEvent(const std::string &strEventId, const std::string &strKind,
               std::uint64_t u64Start, std::uint64_t u64End,
               const Json &jsAttrs = Json::object(), const std::string &strNote = "") {
    Json jsEvent = {{"event_id", strEventId},
                    {"kind", strKind},
                    {"label_id", kLabelId},
                    {"start_us", u64Start},
                    {"end_us", u64End}};
    if (!jsAttrs.is_null()) {
        jsEvent["attrs"] = jsAttrs;
    }
    if (!strNote.empty()) {
        jsEvent["note"] = strNote;
    }
    return jsEvent;
}

/** 与模块相同的归一化核心（测试独立构造，避免依赖内部实现）。 */
Json normalizedCore(const Json &jsEvent) {
    Json jsAttrs = Json::object();
    if (jsEvent.contains("attrs") && jsEvent["attrs"].is_object()) {
        for (auto iter = jsEvent["attrs"].begin(); iter != jsEvent["attrs"].end(); ++iter) {
            if (!iter->is_null()) {
                jsAttrs[iter.key()] = *iter;
            }
        }
    }
    const std::string strNote =
        jsEvent.contains("note") && !jsEvent["note"].is_null()
            ? jsEvent["note"].get<std::string>()
            : std::string();
    return Json{{"kind", jsEvent.at("kind")},
                {"label_id", jsEvent.at("label_id")},
                {"start_us", jsEvent.at("start_us")},
                {"end_us", jsEvent.at("end_us")},
                {"attrs", jsAttrs},
                {"note", strNote}};
}

std::string coreDigestOf(const Json &jsEvent) {
    return jsonDigest(normalizedCore(jsEvent));
}

Json makeBaseline() {
    return Json{{"base_submission_id", nullptr},
                {"base_annotation_digest", nullptr},
                {"label_revision", 1}};
}

Json makeSource(const Json &jsCore, const std::string &strEventId,
                const std::string &strReason = "",
                const std::string &strImportAction = "ACCEPT") {
    Json jsImported = jsCore;
    jsImported["event_id"] = strEventId;
    Json jsSource = {{"event_id", strEventId},
                     {"task_id", kTaskId},
                     {"window_id", kWindowId},
                     {"suggestion_id", kSuggestionId},
                     {"result_digest", kResultDigest},
                     {"source_event", jsCore},
                     {"source_event_digest", jsonDigest(jsCore)},
                     {"imported_event_digest", jsonDigest(jsImported)},
                     {"import_action", strImportAction},
                     {"reason", strReason},
                     {"edge_confirmed", false},
                     {"baseline_target", makeBaseline()}};
    return jsSource;
}

Json makeSourceOfEvent(const Json &jsEvent, const std::string &strReason = "") {
    return makeSource(normalizedCore(jsEvent), jsEvent.at("event_id").get<std::string>(),
                      strReason);
}

void expectFailure(const AiProvenanceReconciliation &result, AiProvenanceStatus eStatus,
                   const std::string &strCode, const std::string &strWhat) {
    check(result.m_eStatus == eStatus, strWhat + "：状态");
    check(result.m_strCode == strCode, strWhat + "：code");
    check(result.m_jsSources.is_array() && result.m_jsSources.empty(),
          strWhat + "：失败不返回部分来源");
    check(result.m_mapEvents.empty(), strWhat + "：失败不返回事件摘要");
}

void testUnchangedAndAttrsNormalization() {
    const Json jsEvent = makeEvent(kEvent1, "interval", 100, 200,
                                   Json{{"arm", "left"}}, "note");
    const Json jsSource = makeSourceOfEvent(jsEvent);

    // 显示名、attrs 中 null 成员不应改变摘要；missing attrs 与 {} 等价。
    Json jsEdited = jsEvent;
    jsEdited["label_name"] = "显示名称";
    jsEdited["attrs"] = Json{{"arm", "left"}, {"object_id", nullptr}};
    const AiProvenanceReconciliation res =
        reconcileAiAnnotationProvenance(Json::array({jsSource}), Json::array({jsEdited}));
    check(res.m_eStatus == AiProvenanceStatus::kOk, "不变：状态");
    check(res.m_strCode == "ok", "不变：code");
    check(res.m_jsSources.size() == 1, "不变：来源条数");
    const Json &jsOut = res.m_jsSources[0];
    check(jsOut.value("state", std::string()) == "ATTACHED", "不变：ATTACHED");
    check(jsOut.value("reason", std::string()).empty(), "不变：无理由");
    check(!jsOut.value("review_required", true), "不变：无需复核");
    check(jsOut.value("task_id", std::string()) == kTaskId, "不变：保留 task_id");
    check(jsOut.value("import_action", std::string()) == "ACCEPT", "不变：保留 import_action");
    check(jsOut.at("source_event") == jsSource.at("source_event"), "不变：保留源事件");
    check(jsOut.at("baseline_target") == jsSource.at("baseline_target"), "不变：保留基准");
    const auto iterSummary = res.m_mapEvents.find(kEvent1);
    check(iterSummary != res.m_mapEvents.end() && iterSummary->second.m_bHasSource &&
              iterSummary->second.m_bAttached && !iterSummary->second.m_bAltered &&
              !iterSummary->second.m_bReviewRequired,
          "不变：事件摘要");

    // 空 attrs：源 {} 对事件 missing / null 均相等。
    const Json jsEmptyEvent = makeEvent(kEvent2, "point", 50, 50);
    const Json jsEmptySource = makeSource(normalizedCore(jsEmptyEvent), kEvent2);
    Json jsNullAttrs = jsEmptyEvent;
    jsNullAttrs["attrs"] = nullptr;
    const AiProvenanceReconciliation resEmpty =
        reconcileAiAnnotationProvenance(Json::array({jsEmptySource}), Json::array({jsNullAttrs}));
    check(resEmpty.m_eStatus == AiProvenanceStatus::kOk &&
              resEmpty.m_jsSources.size() == 1 &&
              resEmpty.m_jsSources[0].value("state", std::string()) == "ATTACHED",
          "空 attrs 与 missing/null 等价");
}

void testNoteContentRevision() {
    const Json jsOriginal =
        makeEvent(kEvent1, "interval", 100, 200, Json::object(), "原始备注");
    const Json jsSource = makeSourceOfEvent(jsOriginal);
    check(jsSource.at("source_event").value("note", std::string()) == "原始备注" &&
              jsSource.value("source_event_digest", std::string()) ==
                  coreDigestOf(jsOriginal),
          "note：源事件与摘要携带文本");

    // 仅改 note 也是内容修订：ATTACHED 且需要当前修订的理由。
    Json jsNoted = jsOriginal;
    jsNoted["note"] = "新备注";
    const AiProvenanceReconciliation res = reconcileAiAnnotationProvenance(
        Json::array({jsSource}), Json::array({jsNoted}));
    check(res.m_eStatus == AiProvenanceStatus::kOk && res.m_jsSources.size() == 1,
          "note：改动对账成功");
    check(res.m_jsSources[0].value("state", std::string()) == "ATTACHED" &&
              res.m_jsSources[0].value("review_required", false),
          "note：仅改文本也要求理由");
    check(res.m_mapEvents.at(kEvent1).m_bAltered, "note：改动标记内容已改");

    // 相同 note 仍视为未改动。
    const AiProvenanceReconciliation same = reconcileAiAnnotationProvenance(
        Json::array({jsSource}), Json::array({jsOriginal}));
    check(same.m_eStatus == AiProvenanceStatus::kOk &&
              !same.m_jsSources[0].value("review_required", true) &&
              !same.m_mapEvents.at(kEvent1).m_bAltered,
          "note：相同文本保持未改");
}

void testMoveAdjustReason() {
    const Json jsOriginal = makeEvent(kEvent1, "interval", 100, 200);
    const Json jsSource = makeSourceOfEvent(jsOriginal);

    Json jsMoved = jsOriginal;
    jsMoved["start_us"] = 150;
    const Json jsReasons = Json{{kEvent1, "人工调整起点"}};
    const AiProvenanceReconciliation resFirst = reconcileAiAnnotationProvenance(
        Json::array({jsSource}), Json::array({jsMoved}), jsReasons);
    check(resFirst.m_eStatus == AiProvenanceStatus::kOk, "移动：状态");
    const Json &jsOut = resFirst.m_jsSources[0];
    check(jsOut.value("state", std::string()) == "ATTACHED", "移动：ATTACHED");
    check(jsOut.value("reason", std::string()) == "人工调整起点", "移动：记录理由");
    check(jsOut.value("reason_event_digest", std::string()) == coreDigestOf(jsMoved),
          "移动：理由绑定当前内容修订");
    check(!jsOut.value("review_required", true), "移动：无需复核");
    check(jsOut.value("import_action", std::string()) == "ACCEPT", "移动：保留导入动作");
    check(resFirst.m_mapEvents.at(kEvent1).m_bAltered, "移动：摘要标记已改");

    // 同内容再次保存且未提供理由：记住原理由。
    const AiProvenanceReconciliation resSecond = reconcileAiAnnotationProvenance(
        resFirst.m_jsSources, Json::array({jsMoved}), Json::object());
    check(resSecond.m_eStatus == AiProvenanceStatus::kOk, "重复保存：状态");
    check(resSecond.m_jsSources[0].value("reason", std::string()) == "人工调整起点",
          "重复保存：同修订保留理由");
    check(!resSecond.m_jsSources[0].value("review_required", true), "重复保存：无需复核");

    // 再次改动且无理由：旧理由不得复用，标记 reason_required。
    Json jsMovedAgain = jsMoved;
    jsMovedAgain["start_us"] = 160;
    const AiProvenanceReconciliation resThird = reconcileAiAnnotationProvenance(
        resSecond.m_jsSources, Json::array({jsMovedAgain}), Json::object());
    check(resThird.m_eStatus == AiProvenanceStatus::kOk, "再次改动：状态");
    check(resThird.m_jsSources[0].value("state", std::string()) == "ATTACHED",
          "再次改动：仍 ATTACHED");
    check(resThird.m_jsSources[0].value("reason", std::string()).empty(),
          "再次改动：清空旧理由");
    check(!resThird.m_jsSources[0].contains("reason_event_digest"),
          "再次改动：移除旧理由摘要");
    check(resThird.m_jsSources[0].value("review_required", false), "再次改动：需要理由");

    // 提供新理由后恢复。
    const AiProvenanceReconciliation resFourth = reconcileAiAnnotationProvenance(
        resThird.m_jsSources, Json::array({jsMovedAgain}), Json{{kEvent1, "再次调整"}});
    check(resFourth.m_eStatus == AiProvenanceStatus::kOk &&
              resFourth.m_jsSources[0].value("reason", std::string()) == "再次调整" &&
              !resFourth.m_jsSources[0].value("review_required", true),
          "再次改动：新理由解除复核");
}

void testDeleteRestoreAndRename() {
    const Json jsOriginal = makeEvent(kEvent1, "interval", 100, 200);
    const Json jsSource = makeSourceOfEvent(jsOriginal);

    // 删除：保留来源并标 REMOVED，原始来源字段不变。
    const AiProvenanceReconciliation resDeleted =
        reconcileAiAnnotationProvenance(Json::array({jsSource}), Json::array());
    check(resDeleted.m_eStatus == AiProvenanceStatus::kOk, "删除：状态");
    check(resDeleted.m_jsSources.size() == 1, "删除：保留来源");
    check(resDeleted.m_jsSources[0].value("state", std::string()) == "REMOVED", "删除：REMOVED");
    check(resDeleted.m_jsSources[0].at("source_event") == jsSource.at("source_event"),
          "删除：保留源事件");
    check(!resDeleted.m_jsSources[0].value("review_required", true), "删除：无需复核");

    // 同 event_id 恢复且内容相同：恢复 ATTACHED。
    const AiProvenanceReconciliation resRestored = reconcileAiAnnotationProvenance(
        resDeleted.m_jsSources, Json::array({jsOriginal}));
    check(resRestored.m_eStatus == AiProvenanceStatus::kOk &&
              resRestored.m_jsSources[0].value("state", std::string()) == "ATTACHED" &&
              !resRestored.m_jsSources[0].value("review_required", true),
          "恢复：同 event_id 与冻结来源");

    // 同 event_id 恢复但内容已改：ATTACHED 且需要理由。
    Json jsRestoredMoved = jsOriginal;
    jsRestoredMoved["start_us"] = 120;
    const AiProvenanceReconciliation resRestoredMoved = reconcileAiAnnotationProvenance(
        resDeleted.m_jsSources, Json::array({jsRestoredMoved}));
    check(resRestoredMoved.m_eStatus == AiProvenanceStatus::kOk &&
              resRestoredMoved.m_jsSources[0].value("state", std::string()) == "ATTACHED" &&
              resRestoredMoved.m_jsSources[0].value("review_required", false),
          "恢复：同 event_id 改动内容需理由");

    // 改名成新 event_id：旧来源保持 REMOVED，新事件不获得来源。
    const Json jsRenamed = makeEvent(kEvent2, "interval", 100, 200);
    const AiProvenanceReconciliation resRenamed = reconcileAiAnnotationProvenance(
        resDeleted.m_jsSources, Json::array({jsRenamed}));
    check(resRenamed.m_eStatus == AiProvenanceStatus::kOk, "改名：状态");
    check(resRenamed.m_jsSources[0].value("state", std::string()) == "REMOVED",
          "改名：旧来源不挂新 id");
    const auto iterRenamed = resRenamed.m_mapEvents.find(kEvent2);
    check(iterRenamed != resRenamed.m_mapEvents.end() &&
              !iterRenamed->second.m_bHasSource,
          "改名：新事件视为人工事件");
}

void testReadOnlyInputs() {
    const Json jsOriginal = makeEvent(kEvent1, "interval", 100, 200);
    const Json jsSource = makeSourceOfEvent(jsOriginal);
    Json jsEvents = Json::array({jsOriginal});
    const Json jsSources = Json::array({jsSource});
    const Json jsReasons = Json{{kEvent1, "理由"}};
    const std::string strSourcesBefore = dumpJson(jsSources);
    const std::string strEventsBefore = dumpJson(jsEvents);
    const std::string strReasonsBefore = dumpJson(jsReasons);

    const AiProvenanceReconciliation res =
        reconcileAiAnnotationProvenance(jsSources, jsEvents, jsReasons);
    check(res.m_eStatus == AiProvenanceStatus::kOk, "只读：状态");
    check(dumpJson(jsSources) == strSourcesBefore, "只读：来源未被修改");
    check(dumpJson(jsEvents) == strEventsBefore, "只读：事件未被修改");
    check(dumpJson(jsReasons) == strReasonsBefore, "只读：理由未被修改");
}

void testMalformedFailClosed() {
    const Json jsEvent = makeEvent(kEvent1, "interval", 100, 200);
    const Json jsSource = makeSourceOfEvent(jsEvent);

    expectFailure(reconcileAiAnnotationProvenance(Json::object(), Json::array({jsEvent})),
                  AiProvenanceStatus::kInvalidInput, "ai_provenance_invalid_input",
                  "来源不是数组");
    expectFailure(reconcileAiAnnotationProvenance(Json::array({jsSource}), Json::object()),
                  AiProvenanceStatus::kInvalidInput, "ai_provenance_invalid_input",
                  "事件不是数组");

    Json jsUnknownEvent = jsEvent;
    jsUnknownEvent["hidden"] = true;
    expectFailure(reconcileAiAnnotationProvenance(Json::array({jsSource}),
                                                  Json::array({jsUnknownEvent})),
                  AiProvenanceStatus::kInvalidEvent, "ai_provenance_invalid_event",
                  "事件未知字段");

    expectFailure(reconcileAiAnnotationProvenance(
                      Json::array({jsSource}), Json::array({jsEvent, jsEvent})),
                  AiProvenanceStatus::kDuplicateEvent, "ai_provenance_duplicate_event",
                  "事件 ID 重复");
    expectFailure(reconcileAiAnnotationProvenance(
                      Json::array({jsSource, jsSource}), Json::array({jsEvent})),
                  AiProvenanceStatus::kDuplicateSource, "ai_provenance_duplicate_source",
                  "来源 ID 重复");

    Json jsBadSourceDigest = jsSource;
    jsBadSourceDigest["source_event_digest"] = textOf('0', 64);
    expectFailure(reconcileAiAnnotationProvenance(Json::array({jsBadSourceDigest}),
                                                  Json::array({jsEvent})),
                  AiProvenanceStatus::kInvalidSource, "ai_provenance_invalid_source",
                  "源摘要不一致");

    Json jsBadImportedDigest = jsSource;
    jsBadImportedDigest["imported_event_digest"] = textOf('0', 64);
    expectFailure(reconcileAiAnnotationProvenance(Json::array({jsBadImportedDigest}),
                                                  Json::array({jsEvent})),
                  AiProvenanceStatus::kInvalidSource, "ai_provenance_invalid_source",
                  "导入摘要不一致");

    Json jsBadSourceEvent = jsSource;
    jsBadSourceEvent["source_event"]["event_id"] = kEvent1;
    expectFailure(reconcileAiAnnotationProvenance(Json::array({jsBadSourceEvent}),
                                                  Json::array({jsEvent})),
                  AiProvenanceStatus::kInvalidSource, "ai_provenance_invalid_source",
                  "源事件含 event_id");

    Json jsBadBaseline = jsSource;
    jsBadBaseline["baseline_target"]["label_revision"] = "1";
    expectFailure(reconcileAiAnnotationProvenance(Json::array({jsBadBaseline}),
                                                  Json::array({jsEvent})),
                  AiProvenanceStatus::kInvalidSource, "ai_provenance_invalid_source",
                  "基准形状非法");

    Json jsUnknownSource = jsSource;
    jsUnknownSource["result_ref"] = "x";
    expectFailure(reconcileAiAnnotationProvenance(Json::array({jsUnknownSource}),
                                                  Json::array({jsEvent})),
                  AiProvenanceStatus::kInvalidSource, "ai_provenance_invalid_source",
                  "来源未知字段");

    expectFailure(reconcileAiAnnotationProvenance(
                      Json::array({jsSource}), Json::array({jsEvent}),
                      Json{{kEvent3, "未知事件"}}),
                  AiProvenanceStatus::kReasonUnknownEvent,
                  "ai_provenance_reason_unknown_event", "理由指向不存在事件");

    const Json jsNoSourceEvent = makeEvent(kEvent3, "point", 10, 10);
    expectFailure(reconcileAiAnnotationProvenance(
                      Json::array({jsSource}), Json::array({jsEvent, jsNoSourceEvent}),
                      Json{{kEvent3, "没有来源"}}),
                  AiProvenanceStatus::kReasonUnknownEvent,
                  "ai_provenance_reason_unknown_event", "理由指向无来源事件");

    expectFailure(reconcileAiAnnotationProvenance(
                      Json::array({jsSource}), Json::array({jsEvent}),
                      Json{{kEvent1, std::string(513, 'a')}}),
                  AiProvenanceStatus::kReasonInvalid, "ai_provenance_reason_invalid",
                  "理由超长");
    expectFailure(reconcileAiAnnotationProvenance(
                      Json::array({jsSource}), Json::array({jsEvent}),
                      Json{{kEvent1, std::string(1, static_cast<char>(0xFF))}}),
                  AiProvenanceStatus::kReasonInvalid, "ai_provenance_reason_invalid",
                  "理由非法 UTF-8");

    std::vector<Json> vTooMany;
    vTooMany.reserve(kAiProvenanceMaxEvents + 1);
    for (std::size_t nIndex = 0; nIndex <= kAiProvenanceMaxEvents; ++nIndex) {
        vTooMany.push_back(makeEvent(idOfNumber(nIndex), "point", 10, 10));
    }
    expectFailure(reconcileAiAnnotationProvenance(Json::array(), Json(vTooMany)),
                  AiProvenanceStatus::kLimit, "ai_provenance_limit", "事件超上限");

    std::vector<Json> vTooManySources;
    vTooManySources.reserve(kAiProvenanceMaxEvents + 1);
    for (std::size_t nIndex = 0; nIndex <= kAiProvenanceMaxEvents; ++nIndex) {
        vTooManySources.push_back(
            makeSourceOfEvent(makeEvent(idOfNumber(nIndex), "point", 10, 10)));
    }
    expectFailure(reconcileAiAnnotationProvenance(Json(vTooManySources), Json::array()),
                  AiProvenanceStatus::kLimit, "ai_provenance_limit", "来源超上限");

    // 512 字节理由是允许的上界。
    const std::string strReason512(512, 'a');
    const AiProvenanceReconciliation resReason512 = reconcileAiAnnotationProvenance(
        Json::array({jsSource}), Json::array({jsEvent}), Json{{kEvent1, strReason512}});
    check(resReason512.m_eStatus == AiProvenanceStatus::kOk &&
              resReason512.m_jsSources.size() == 1 &&
              resReason512.m_jsSources[0].value("reason", std::string()).size() == 512,
          "理由：512 字节允许");

    // 两条来源中第二条损坏：整体失败，不返回第一条的部分对账。
    const Json jsSecondSource = makeSourceOfEvent(makeEvent(kEvent2, "point", 10, 10));
    Json jsBrokenSecond = jsSecondSource;
    jsBrokenSecond["source_event_digest"] = textOf('0', 64);
    const AiProvenanceReconciliation resMulti = reconcileAiAnnotationProvenance(
        Json::array({jsSource, jsBrokenSecond}), Json::array({jsEvent}));
    expectFailure(resMulti, AiProvenanceStatus::kInvalidSource,
                  "ai_provenance_invalid_source", "多来源第二条损坏");
}

void testAdoptionDerivation() {
    const Json jsOriginal = makeEvent(kEvent1, "interval", 100, 200);
    const Json jsSource = makeSourceOfEvent(jsOriginal);

    // 不变 => ACCEPT。
    AiAnnotationAdoptionDerivation res = deriveAiAnnotationAdoptions(
        Json::array({jsSource}), Json::array({jsOriginal}));
    check(res.m_eStatus == AiProvenanceStatus::kOk && res.m_vAdoptions.size() == 1,
          "派生：不变 ACCEPT 状态");
    check(res.m_vAdoptions[0].m_strAction == "ACCEPT" &&
              res.m_vAdoptions[0].m_strReason.empty(),
          "派生：不变 ACCEPT");

    // 调整且带当前修订理由 => ADJUST。
    Json jsMoved = jsOriginal;
    jsMoved["start_us"] = 150;
    const AiProvenanceReconciliation resReconciled = reconcileAiAnnotationProvenance(
        Json::array({jsSource}), Json::array({jsMoved}), Json{{kEvent1, "调整理由"}});
    check(resReconciled.m_eStatus == AiProvenanceStatus::kOk, "派生：准备对账");
    res = deriveAiAnnotationAdoptions(resReconciled.m_jsSources, Json::array({jsMoved}));
    check(res.m_eStatus == AiProvenanceStatus::kOk && res.m_vAdoptions.size() == 1,
          "派生：调整 ADJUST 状态");
    check(res.m_vAdoptions[0].m_strAction == "ADJUST" &&
              res.m_vAdoptions[0].m_strReason == "调整理由" &&
              res.m_vAdoptions[0].m_strCurrentEventDigest == coreDigestOf(jsMoved),
          "派生：调整 ADJUST 与理由");

    // 调整但没有当前修订理由 => reason_required，且不返回部分决策。
    AiAnnotationAdoptionDerivation resMissing = deriveAiAnnotationAdoptions(
        Json::array({jsSource}), Json::array({jsMoved}));
    check(resMissing.m_eStatus == AiProvenanceStatus::kReasonRequired &&
              resMissing.m_strCode == "ai_reason_required",
          "派生：缺理由拒绝");
    check(resMissing.m_vAdoptions.empty(), "派生：缺理由不返回部分决策");

    // 已删除事件不产生采纳事实；改名后的新事件没有来源也不产生事实。
    const Json jsRenamed = makeEvent(kEvent2, "interval", 100, 200);
    const AiAnnotationAdoptionDerivation resDeleted = deriveAiAnnotationAdoptions(
        Json::array({jsSource}), Json::array({jsRenamed}));
    check(resDeleted.m_eStatus == AiProvenanceStatus::kOk && resDeleted.m_vAdoptions.empty(),
          "派生：删除/改名不采纳");

    // REMOVED 来源却仍有事件 => 状态冲突。
    Json jsRemovedSource = jsSource;
    jsRemovedSource["state"] = "REMOVED";
    const AiAnnotationAdoptionDerivation resConflict = deriveAiAnnotationAdoptions(
        Json::array({jsRemovedSource}), Json::array({jsOriginal}));
    check(resConflict.m_eStatus == AiProvenanceStatus::kStateConflict &&
              resConflict.m_strCode == "ai_provenance_state_conflict",
          "派生：REMOVED 与事件冲突");
}

}  // namespace

int main() {
    const auto runStage = [](const char *szName, void (*fn)()) {
        try {
            fn();
        } catch (const std::exception &e) {
            std::cerr << "EXCEPTION in " << szName << ": " << e.what() << "\n";
            std::exit(2);
        }
    };

    runStage("testUnchangedAndAttrsNormalization", testUnchangedAndAttrsNormalization);
    runStage("testNoteContentRevision", testNoteContentRevision);
    runStage("testMoveAdjustReason", testMoveAdjustReason);
    runStage("testDeleteRestoreAndRename", testDeleteRestoreAndRename);
    runStage("testReadOnlyInputs", testReadOnlyInputs);
    runStage("testMalformedFailClosed", testMalformedFailClosed);
    runStage("testAdoptionDerivation", testAdoptionDerivation);

    if (g_nFailures != 0) {
        std::cerr << g_nFailures << " / " << g_nChecks << " checks failed\n";
        return 1;
    }
    std::cout << "all " << g_nChecks << " checks passed\n";
    return 0;
}
