/**
 * @file engine_ai_result_validate_unit.cpp
 * @brief AI 结果校验器的窄单测：纯内存、无引擎/网络/模型/文件。
 *
 * 覆盖与 worker `ai_prompts.py` 的跨语言对齐夹具：标注 v1 与 `QC_SEGMENT_REVIEW` v2
 * 成功形状、JCS-SHA256 摘要、闭键/身份/时间/标签/arm/证据/覆盖/长度/置信度/限制拒绝、
 * 空标注成功、QC 缺证据只能 insufficient、原始结果不可变以及失败不返回部分规范化输出。
 */

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "engine/ai_result_validate.h"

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
const std::string kEpisodeId = "0";
const std::string kWindowId = textOf('7', 32);
const std::string kLabelInterval = textOf('9', 32);
const std::string kLabelPoint = textOf('a', 32);
const std::string kFrameId = textOf('8', 32);
const std::string kSignalId = textOf('6', 32);
const std::string kEvent1 = textOf('1', 32);
const std::string kEvent2 = textOf('2', 32);
const std::string kEvent3 = textOf('3', 32);
const std::string kFrameDigest = textOf('d', 64);
const std::string kSignalDigest = textOf('e', 64);

// 由 Python `json.dumps(..., sort_keys=True, separators=(",", ":"))` 的
// SHA-256 预先计算；与 worker 夹具同一对象，确保 C++ 规范化摘要可跨语言复现。
const std::string kAnnotationDigest =
    "9ea84933f54f1d6a1a91584d64de5c97a101371ef45d3267768f3093cdb14237";
const std::string kQcReviewDigest =
    "ce2e9dcb6bec6531141e61a2429a89f476187ee255af8f77b688009be7d95a33";

AiResultEvidence makeEvidence(const std::string &strId, const std::string &strModality,
                              std::optional<std::uint64_t> optTimeUs,
                              std::optional<std::string> strLocator,
                              const std::string &strDigest) {
    AiResultEvidence evidence;
    evidence.m_strEvidenceId = strId;
    evidence.m_strModality = strModality;
    evidence.m_optTimeUs = std::move(optTimeUs);
    evidence.m_strLocator = std::move(strLocator);
    evidence.m_strSha256 = strDigest;
    return evidence;
}

AiResultFrozenContext makeContext(AiResultTaskKind eKind) {
    AiResultFrozenContext context;
    context.m_eTaskKind = eKind;
    context.m_strTaskId = kTaskId;
    context.m_strEpisodeId = kEpisodeId;
    context.m_strWindowId = kWindowId;
    context.m_u64WindowStartUs = 0;
    context.m_u64WindowEndUs = 10000000;
    context.m_vAllowedLimitations = {"SPARSE_FRAMES", "OCCLUSION"};
    context.m_vEvidence = {
        makeEvidence(kFrameId, "frame", std::uint64_t{1000000}, "front/0", kFrameDigest),
        makeEvidence(kSignalId, "signal", std::uint64_t{2000000}, "joint/0", kSignalDigest),
    };
    if (eKind == AiResultTaskKind::kAnnotationV1) {
        context.m_vLabels = {{kLabelInterval, "interval"}, {kLabelPoint, "point"}};
        context.m_vAllowedArms = {"left", "right", "both"};
    } else {
        context.m_vExpectedEventIds = {kEvent1, kEvent2, kEvent3};
    }
    return context;
}

Json makeAnnotationResult() {
    return Json{
        {"schema_version", 1},
        {"task_kind", "ANNOTATION_CANDIDATE"},
        {"episode_id", kEpisodeId},
        {"window_id", kWindowId},
        {"items",
         Json::array({Json{
             {"kind", "interval"},
             {"label_id", kLabelInterval},
             {"start_us", std::uint64_t{1000000}},
             {"end_us", std::uint64_t{2000000}},
             {"attrs", Json{{"arm", "left"}, {"object_id", nullptr}}},
             {"evidence_ids", Json::array({kFrameId})},
             {"rationale", "合成抓取阶段候选，需人工核对。"},
             {"confidence", 0.71},
         }})},
        {"limitations", Json::array({"SPARSE_FRAMES"})},
    };
}

Json makeQcReviewResult() {
    return Json{
        {"schema_version", 2},
        {"task_kind", "QC_SEGMENT_REVIEW"},
        {"episode_id", kEpisodeId},
        {"window_id", kWindowId},
        {"items",
         Json::array({
             Json{
                 {"event_id", kEvent1},
                 {"status", "SUPPORTED"},
                 {"conclusion", "抓取阶段与帧一致。"},
                 {"evidence_ids", Json::array({kFrameId})},
                 {"recommendation", nullptr},
                 {"confidence", 0.8},
             },
             Json{
                 {"event_id", kEvent2},
                 {"status", "PROBLEM"},
                 {"conclusion", "切换点与信号不一致。"},
                 {"evidence_ids", Json::array({kSignalId})},
                 {"recommendation", "请人工复核右臂切换点边界。"},
                 {"confidence", 0.6},
             },
             Json{
                 {"event_id", kEvent3},
                 {"status", "INSUFFICIENT_EVIDENCE"},
                 {"conclusion", "放置阶段被遮挡，无法判断。"},
                 {"evidence_ids", Json::array()},
                 {"recommendation", "补充未遮挡的放置帧。"},
                 {"confidence", nullptr},
             },
         })},
        {"limitations", Json::array({"OCCLUSION"})},
    };
}

bool rejected(const AiResultValidation &result) {
    return result.m_eStatus != AiResultStatus::kOk && !result.m_strCode.empty() &&
           !result.m_strMessage.empty() && result.m_jsNormalized.is_null() &&
           result.m_strCanonicalJson.empty() && result.m_strDigest.empty() &&
           result.m_vItems.empty() && result.m_mapReferencedEvidence.empty();
}

void checkRejected(const Json &jsResult, const AiResultFrozenContext &context,
                   AiResultStatus eExpected, const std::string &strWhat,
                   bool bCheckImmutable = true) {
    const Json jsBefore = jsResult;
    const AiResultValidation result = validateAiResult(jsResult, context);
    check(result.m_eStatus == eExpected, strWhat + " status");
    check(result.m_strCode == aiResultStatusCode(eExpected), strWhat + " code");
    check(rejected(result), strWhat + " no partial output");
    if (bCheckImmutable) {
        check(jsResult == jsBefore, strWhat + " does not mutate result");
    }
}

void testAnnotationAccepts() {
    const Json jsResult = makeAnnotationResult();
    const Json jsBefore = jsResult;
    const AiResultFrozenContext context = makeContext(AiResultTaskKind::kAnnotationV1);
    const AiResultValidation result = validateAiResult(jsResult, context);

    check(result.m_eStatus == AiResultStatus::kOk, "annotation accepts fixture");
    check(result.m_strCode == "ok" && result.m_strMessage == "ok",
          "annotation success code/message");
    check(result.m_jsNormalized == jsResult, "annotation normalized equals input");
    check(jsResult == jsBefore, "annotation result immutable");
    check(result.m_strDigest == kAnnotationDigest, "annotation cross-language digest");
    // 无 note 的旧结果必须保持原规范化形状：不补 note 键，摘要与改动前一致。
    check(!result.m_jsNormalized["items"][0].contains("note"),
          "annotation without note keeps legacy normalized shape");
    check(result.m_strCanonicalJson.find("\"note\"") == std::string::npos,
          "annotation without note keeps legacy canonical bytes");
    check(result.m_strCanonicalJson.find("\"episode_id\":\"0\"") != std::string::npos,
          "annotation canonical JSON is compact");
    check(result.m_vItems.size() == 1, "annotation projection item count");
    check(result.m_nEvidenceRefCount == 1, "annotation evidence ref count");
    check(result.m_vItems[0].m_strKind == "interval" &&
              result.m_vItems[0].m_strLabelId == kLabelInterval &&
              result.m_vItems[0].m_optStartUs.has_value() &&
              *result.m_vItems[0].m_optStartUs == 1000000 &&
              result.m_vItems[0].m_strArm == "left",
          "annotation projection fields");
    check(result.m_mapReferencedEvidence.size() == 1 &&
              result.m_mapReferencedEvidence.contains(kFrameId) &&
              result.m_mapReferencedEvidence.at(kFrameId).m_optTimeUs ==
                  std::optional<std::uint64_t>{1000000} &&
              result.m_mapReferencedEvidence.at(kFrameId).m_strLocator ==
                  std::optional<std::string>{"front/0"} &&
              result.m_mapReferencedEvidence.at(kFrameId).m_strSha256 == kFrameDigest,
          "annotation projection evidence descriptor");

    Json jsEmpty = makeAnnotationResult();
    jsEmpty["items"] = Json::array();
    const AiResultValidation emptyResult = validateAiResult(jsEmpty, context);
    check(emptyResult.m_eStatus == AiResultStatus::kOk,
          "empty annotation is successful");
    check(emptyResult.m_vItems.empty() && emptyResult.m_nEvidenceRefCount == 0,
          "empty annotation projection is empty");
}

void testAnnotationRejects() {
    const AiResultFrozenContext context = makeContext(AiResultTaskKind::kAnnotationV1);

    Json jsResult = makeAnnotationResult();
    jsResult["episode_id"] = "1";
    checkRejected(jsResult, context, AiResultStatus::kIdentity, "annotation episode identity");

    jsResult = makeAnnotationResult();
    jsResult["task_kind"] = "QC_SEGMENT_REVIEW";
    checkRejected(jsResult, context, AiResultStatus::kIdentity, "annotation task kind identity");

    jsResult = makeAnnotationResult();
    jsResult["schema_version"] = 2;
    checkRejected(jsResult, context, AiResultStatus::kInvalidResult, "annotation schema version");

    jsResult = makeAnnotationResult();
    jsResult["schema_version"] = 1.0;
    checkRejected(jsResult, context, AiResultStatus::kInvalidResult,
                  "annotation float schema version");

    jsResult = makeAnnotationResult();
    jsResult["schema_version"] = true;
    checkRejected(jsResult, context, AiResultStatus::kInvalidResult,
                  "annotation bool schema version");

    jsResult = makeAnnotationResult();
    jsResult["extra"] = nullptr;
    checkRejected(jsResult, context, AiResultStatus::kInvalidResult,
                  "annotation unknown envelope key");

    jsResult = makeAnnotationResult();
    jsResult["items"][0].erase("rationale");
    checkRejected(jsResult, context, AiResultStatus::kInvalidResult,
                  "annotation missing item key");

    jsResult = makeAnnotationResult();
    jsResult["items"][0]["kind"] = "phase";
    checkRejected(jsResult, context, AiResultStatus::kInvalidResult,
                  "annotation unknown kind");

    jsResult = makeAnnotationResult();
    jsResult["items"][0]["kind"] = "point";
    jsResult["items"][0]["start_us"] = std::uint64_t{1500000};
    jsResult["items"][0]["end_us"] = std::uint64_t{1500000};
    checkRejected(jsResult, context, AiResultStatus::kLabel,
                  "annotation label not allowed for kind");

    jsResult = makeAnnotationResult();
    jsResult["items"][0]["start_us"] = nullptr;
    checkRejected(jsResult, context, AiResultStatus::kTime,
                  "annotation only one time null");

    jsResult = makeAnnotationResult();
    jsResult["items"][0]["end_us"] = std::uint64_t{10000001};
    checkRejected(jsResult, context, AiResultStatus::kTime,
                  "annotation time outside window");

    jsResult = makeAnnotationResult();
    jsResult["items"][0]["start_us"] = std::uint64_t{2000000};
    jsResult["items"][0]["end_us"] = std::uint64_t{2000000};
    checkRejected(jsResult, context, AiResultStatus::kTime,
                  "annotation interval must be increasing");

    jsResult = makeAnnotationResult();
    jsResult["items"][0]["start_us"] = true;
    checkRejected(jsResult, context, AiResultStatus::kTime,
                  "annotation bool time");

    jsResult = makeAnnotationResult();
    jsResult["items"][0]["end_us"] = std::uint64_t{9007199254740992ULL};
    checkRejected(jsResult, context, AiResultStatus::kTime,
                  "annotation unsafe time");

    jsResult = makeAnnotationResult();
    jsResult["items"][0]["attrs"]["extra"] = nullptr;
    checkRejected(jsResult, context, AiResultStatus::kInvalidResult,
                  "annotation attrs open key");

    jsResult = makeAnnotationResult();
    jsResult["items"][0]["attrs"]["arm"] = "up";
    checkRejected(jsResult, context, AiResultStatus::kInvalidResult,
                  "annotation unknown arm");

    jsResult = makeAnnotationResult();
    jsResult["items"][0]["attrs"]["arm"] = "right";
    AiResultFrozenContext restricted = context;
    restricted.m_vAllowedArms = {"left", "both"};
    checkRejected(jsResult, restricted, AiResultStatus::kArm,
                  "annotation arm not permitted by context");

    jsResult = makeAnnotationResult();
    jsResult["items"][0]["attrs"]["object_id"] = "bad space";
    checkRejected(jsResult, context, AiResultStatus::kInvalidResult,
                  "annotation object_id invalid");

    jsResult = makeAnnotationResult();
    jsResult["items"][0]["attrs"]["object_id"] = textOf('x', 65);
    checkRejected(jsResult, context, AiResultStatus::kInvalidResult,
                  "annotation object_id overlong");

    jsResult = makeAnnotationResult();
    jsResult["items"][0]["evidence_ids"] = Json::array({textOf('f', 32)});
    checkRejected(jsResult, context, AiResultStatus::kEvidence,
                  "annotation unknown evidence");

    jsResult = makeAnnotationResult();
    jsResult["items"][0]["evidence_ids"] = Json::array({kFrameId, kFrameId});
    checkRejected(jsResult, context, AiResultStatus::kEvidence,
                  "annotation duplicate evidence");

    jsResult = makeAnnotationResult();
    jsResult["items"][0]["evidence_ids"] = Json::array();
    checkRejected(jsResult, context, AiResultStatus::kEvidence,
                  "annotation empty evidence");

    jsResult = makeAnnotationResult();
    jsResult["items"][0]["rationale"] = "";
    checkRejected(jsResult, context, AiResultStatus::kInvalidResult,
                  "annotation empty rationale");

    jsResult = makeAnnotationResult();
    jsResult["items"][0]["rationale"] = textOf('x', kAiResultMaxTextChars + 1);
    checkRejected(jsResult, context, AiResultStatus::kInvalidResult,
                  "annotation overlong rationale");

    jsResult = makeAnnotationResult();
    std::string strInvalidUtf8;
    strInvalidUtf8.push_back(static_cast<char>(0xC0));
    strInvalidUtf8.push_back(static_cast<char>(0x80));
    jsResult["items"][0]["rationale"] = strInvalidUtf8;
    checkRejected(jsResult, context, AiResultStatus::kInvalidResult,
                  "annotation invalid UTF-8 rationale");

    for (const Json &jsConfidence : {Json(-0.1), Json(1.1), Json(true), Json("0.5"),
                                     Json(std::numeric_limits<double>::infinity())}) {
        jsResult = makeAnnotationResult();
        jsResult["items"][0]["confidence"] = jsConfidence;
        checkRejected(jsResult, context, AiResultStatus::kInvalidResult,
                      "annotation invalid confidence");
    }

    jsResult = makeAnnotationResult();
    jsResult["items"][0]["confidence"] = std::numeric_limits<double>::quiet_NaN();
    // NaN != NaN，不能用 JSON 相等性断言“未修改”；只验证拒绝与无部分输出。
    checkRejected(jsResult, context, AiResultStatus::kInvalidResult,
                  "annotation NaN confidence", false);

    jsResult = makeAnnotationResult();
    jsResult["limitations"] = Json::array({"UNKNOWN"});
    checkRejected(jsResult, context, AiResultStatus::kInvalidResult,
                  "annotation unknown limitation");

    jsResult = makeAnnotationResult();
    jsResult["limitations"] = Json::array({"SPARSE_FRAMES", "SPARSE_FRAMES"});
    checkRejected(jsResult, context, AiResultStatus::kInvalidResult,
                  "annotation duplicate limitation");

    jsResult = makeAnnotationResult();
    jsResult["limitations"] = Json::array({"OCCLUSION"});
    AiResultFrozenContext noOcclusion = context;
    noOcclusion.m_vAllowedLimitations = {"SPARSE_FRAMES"};
    checkRejected(jsResult, noOcclusion, AiResultStatus::kLimitations,
                  "annotation limitation not an actual gap");

    jsResult = makeAnnotationResult();
    jsResult["limitations"] = Json::array(
        {"SPARSE_FRAMES", "OCCLUSION", "STATE_UNKNOWN", "ACTION_UNKNOWN",
         "TIME_UNCERTAIN", "SPARSE_FRAMES"});
    checkRejected(jsResult, context, AiResultStatus::kLimit,
                  "annotation too many limitations");

    jsResult = makeAnnotationResult();
    jsResult["items"][0]["evidence_ids"] = Json::array({kFrameId, kSignalId});
    AiResultFrozenContext oneRef = context;
    oneRef.m_nMaxTotalEvidenceRefs = 1;
    checkRejected(jsResult, oneRef, AiResultStatus::kLimit,
                  "annotation total evidence refs over context cap");
}

void testAnnotationNote() {
    const AiResultFrozenContext context = makeContext(AiResultTaskKind::kAnnotationV1);

    // 带 note 合法：规范化结果与结构化投影都携带原文，摘要覆盖文本。
    Json jsWithNote = makeAnnotationResult();
    jsWithNote["items"][0]["note"] = "夹具备注";
    const AiResultValidation withNote = validateAiResult(jsWithNote, context);
    check(withNote.m_eStatus == AiResultStatus::kOk, "annotation note accepted");
    check(withNote.m_jsNormalized["items"][0].value("note", std::string()) == "夹具备注",
          "annotation note normalized");
    check(withNote.m_vItems.size() == 1 && withNote.m_vItems[0].m_strNote.has_value() &&
              *withNote.m_vItems[0].m_strNote == "夹具备注",
          "annotation note projection");
    check(withNote.m_strDigest != kAnnotationDigest, "annotation note changes digest");
    check(withNote.m_strCanonicalJson.find("\"note\":\"夹具备注\"") != std::string::npos,
          "annotation note appears in canonical JSON");

    // 空 note 合法（键存在且为字符串），与缺省在摘要上不同。
    Json jsEmptyNote = makeAnnotationResult();
    jsEmptyNote["items"][0]["note"] = "";
    const AiResultValidation emptyNote = validateAiResult(jsEmptyNote, context);
    check(emptyNote.m_eStatus == AiResultStatus::kOk &&
              emptyNote.m_jsNormalized["items"][0].contains("note") &&
              emptyNote.m_jsNormalized["items"][0].value("note", std::string("x")).empty(),
          "annotation empty note accepted and kept");
    check(emptyNote.m_strDigest != kAnnotationDigest,
          "annotation empty note changes digest");

    // 错误类型：null/数字/布尔/对象都必须是稳定失败，不得静默当成空文本。
    for (const Json &jsBadType :
         {Json(nullptr), Json(7), Json(true), Json::object()}) {
        Json jsResult = makeAnnotationResult();
        jsResult["items"][0]["note"] = jsBadType;
        checkRejected(jsResult, context, AiResultStatus::kInvalidResult,
                      "annotation note wrong type");
    }

    Json jsInvalidUtf8 = makeAnnotationResult();
    std::string strInvalidUtf8;
    strInvalidUtf8.push_back(static_cast<char>(0xC0));
    strInvalidUtf8.push_back(static_cast<char>(0x80));
    jsInvalidUtf8["items"][0]["note"] = strInvalidUtf8;
    checkRejected(jsInvalidUtf8, context, AiResultStatus::kInvalidResult,
                  "annotation note invalid UTF-8");

    // 控制字符（换行/制表符等）与标注事件 note 校验一致：合法 UTF-8 文本允许存在。
    const std::string strMultilineNote = "first line\nsecond\tline\r";
    Json jsMultiline = makeAnnotationResult();
    jsMultiline["items"][0]["note"] = strMultilineNote;
    const AiResultValidation multiline = validateAiResult(jsMultiline, context);
    check(multiline.m_eStatus == AiResultStatus::kOk &&
              multiline.m_jsNormalized["items"][0].value("note", std::string()) ==
                  strMultilineNote &&
              multiline.m_vItems.size() == 1 &&
              multiline.m_vItems[0].m_strNote ==
                  std::optional<std::string>{strMultilineNote},
          "annotation note accepts newlines and tabs");

    // 默认上限：恰好 512 字节通过，513 字节失败。
    Json jsExact = makeAnnotationResult();
    jsExact["items"][0]["note"] = textOf('x', kAiResultMaxNoteBytes);
    check(validateAiResult(jsExact, context).m_eStatus == AiResultStatus::kOk,
          "annotation note at default byte limit accepted");
    Json jsOver = makeAnnotationResult();
    jsOver["items"][0]["note"] = textOf('x', kAiResultMaxNoteBytes + 1);
    checkRejected(jsOver, context, AiResultStatus::kInvalidResult,
                  "annotation note over default byte limit");

    // 未知键仍被拒绝（无 note 的 8 键与有 note 的 9 键两种闭键长度）。
    Json jsUnknown = makeAnnotationResult();
    jsUnknown["items"][0]["extra"] = nullptr;
    checkRejected(jsUnknown, context, AiResultStatus::kInvalidResult,
                  "annotation item unknown key without note");
    jsUnknown["items"][0]["note"] = "x";
    checkRejected(jsUnknown, context, AiResultStatus::kInvalidResult,
                  "annotation item unknown key with note");

    // 多字节边界：上限按 UTF-8 字节计数，而不是字符计数。
    AiResultFrozenContext tight = makeContext(AiResultTaskKind::kAnnotationV1);
    tight.m_nMaxNoteBytes = 4;
    Json jsThree = makeAnnotationResult();
    jsThree["items"][0]["note"] = "你";  // 3 字节 / 1 字符
    check(validateAiResult(jsThree, tight).m_eStatus == AiResultStatus::kOk,
          "annotation note 3 UTF-8 bytes under limit");
    Json jsFour = makeAnnotationResult();
    jsFour["items"][0]["note"] = "你a";  // 4 字节 / 2 字符
    check(validateAiResult(jsFour, tight).m_eStatus == AiResultStatus::kOk,
          "annotation note 4 UTF-8 bytes at limit");
    Json jsSix = makeAnnotationResult();
    jsSix["items"][0]["note"] = "你好";  // 6 字节 / 2 字符：按字符会误放行
    checkRejected(jsSix, tight, AiResultStatus::kInvalidResult,
                  "annotation note multibyte over byte limit");
    Json jsAsciiFour = makeAnnotationResult();
    jsAsciiFour["items"][0]["note"] = "abcd";  // 4 字节 / 4 字符
    check(validateAiResult(jsAsciiFour, tight).m_eStatus == AiResultStatus::kOk,
          "annotation note 4 ASCII bytes at limit");
    Json jsAsciiFive = makeAnnotationResult();
    jsAsciiFive["items"][0]["note"] = "abcde";  // 5 字节
    checkRejected(jsAsciiFive, tight, AiResultStatus::kInvalidResult,
                  "annotation note 5 ASCII bytes over limit");
}

void testAnnotationUnpromotedLabel() {
    const AiResultFrozenContext context = makeContext(AiResultTaskKind::kAnnotationV1);

    // 仅非空 note：合法，clip 标签由 note 承载；规范化不写 label_id。
    Json jsNoteOnly = makeAnnotationResult();
    jsNoteOnly["items"][0].erase("label_id");
    jsNoteOnly["items"][0]["note"] = "未提升标签";
    const AiResultValidation noteOnly = validateAiResult(jsNoteOnly, context);
    check(noteOnly.m_eStatus == AiResultStatus::kOk, "unpromoted label note-only accepted");
    check(!noteOnly.m_jsNormalized["items"][0].contains("label_id") &&
              noteOnly.m_jsNormalized["items"][0].value("note", std::string()) ==
                  "未提升标签",
          "unpromoted label note-only normalized shape");
    check(noteOnly.m_vItems.size() == 1 &&
              noteOnly.m_vItems[0].m_strLabelId.empty() &&
              noteOnly.m_vItems[0].m_strNote ==
                  std::optional<std::string>{"未提升标签"},
          "unpromoted label note-only projection");
    check(noteOnly.m_strCanonicalJson == canonicalJson(jsNoteOnly),
          "unpromoted label note-only canonical bytes");

    // 仅有 label_id、没有 note：旧结果仍合法，规范化字节与摘要保持不变。
    Json jsLabelOnly = makeAnnotationResult();
    const AiResultValidation labelOnly = validateAiResult(jsLabelOnly, context);
    check(labelOnly.m_eStatus == AiResultStatus::kOk &&
              labelOnly.m_strDigest == kAnnotationDigest,
          "legacy label-only result keeps canonical digest");
    check(labelOnly.m_strCanonicalJson == canonicalJson(jsLabelOnly),
          "legacy label-only canonical bytes unchanged");

    // 两者同时存在：旧结果规范化字节逐字不变。
    Json jsBoth = makeAnnotationResult();
    jsBoth["items"][0]["note"] = "带标签备注";
    const AiResultValidation both = validateAiResult(jsBoth, context);
    check(both.m_eStatus == AiResultStatus::kOk && both.m_jsNormalized == jsBoth &&
              both.m_strCanonicalJson == canonicalJson(jsBoth),
          "legacy label+note canonical bytes unchanged");

    // 两者都没有：稳定拒绝。
    Json jsNeither = makeAnnotationResult();
    jsNeither["items"][0].erase("label_id");
    checkRejected(jsNeither, context, AiResultStatus::kLabel,
                  "annotation item needs label_id or note");

    // 缺省 label_id 时空白 note 仍被拒绝。
    for (const std::string &strBlank : {std::string(), std::string(" \t\n\r")}) {
        Json jsBlank = makeAnnotationResult();
        jsBlank["items"][0].erase("label_id");
        jsBlank["items"][0]["note"] = strBlank;
        checkRejected(jsBlank, context, AiResultStatus::kLabel,
                      "annotation blank note without label_id rejected");
    }

    // 空标签白名单：note-only 成功。
    AiResultFrozenContext emptyLabels = context;
    emptyLabels.m_vLabels.clear();
    const AiResultValidation emptyContext = validateAiResult(jsNoteOnly, emptyLabels);
    check(emptyContext.m_eStatus == AiResultStatus::kOk,
          "empty allowed-label set accepts note-only item");
}

void testQcAccepts() {
    const Json jsResult = makeQcReviewResult();
    const Json jsBefore = jsResult;
    const AiResultFrozenContext context = makeContext(AiResultTaskKind::kQcSegmentReviewV2);
    const AiResultValidation result = validateAiResult(jsResult, context);

    check(result.m_eStatus == AiResultStatus::kOk, "QC review accepts fixture");
    check(result.m_strCode == "ok", "QC review success code");
    check(result.m_jsNormalized == jsResult, "QC review normalized equals input");
    check(jsResult == jsBefore, "QC review result immutable");
    check(result.m_strDigest == kQcReviewDigest, "QC review cross-language digest");
    check(result.m_vItems.size() == 3, "QC review projection item count");
    check(result.m_nEvidenceRefCount == 2, "QC review evidence ref count");
    check(result.m_vItems[0].m_strEventId == kEvent1 &&
              result.m_vItems[0].m_strStatus == "SUPPORTED" &&
              result.m_vItems[0].m_strRecommendation == std::nullopt,
          "QC review projection first item");
    check(result.m_vItems[2].m_strStatus == "INSUFFICIENT_EVIDENCE" &&
              result.m_vItems[2].m_vEvidenceIds.empty(),
          "QC review insufficient may have empty evidence");
    check(result.m_mapReferencedEvidence.size() == 2 &&
              result.m_mapReferencedEvidence.contains(kFrameId) &&
              result.m_mapReferencedEvidence.contains(kSignalId),
          "QC review referenced evidence descriptors");
}

void testQcRejects() {
    const AiResultFrozenContext context = makeContext(AiResultTaskKind::kQcSegmentReviewV2);

    Json jsResult = makeQcReviewResult();
    jsResult["items"].erase(jsResult["items"].begin());
    checkRejected(jsResult, context, AiResultStatus::kCoverage, "QC missing segment");

    jsResult = makeQcReviewResult();
    jsResult["items"] = Json::array();
    checkRejected(jsResult, context, AiResultStatus::kCoverage, "QC empty items");

    jsResult = makeQcReviewResult();
    jsResult["items"][1]["event_id"] = kEvent1;
    checkRejected(jsResult, context, AiResultStatus::kCoverage, "QC duplicate event");

    jsResult = makeQcReviewResult();
    jsResult["items"][1]["event_id"] = textOf('f', 32);
    checkRejected(jsResult, context, AiResultStatus::kIdentity, "QC unknown event");

    jsResult = makeQcReviewResult();
    const Json jsDuplicateItem = jsResult["items"][0];
    jsResult["items"].push_back(jsDuplicateItem);
    checkRejected(jsResult, context, AiResultStatus::kCoverage, "QC extra duplicate event");

    jsResult = makeQcReviewResult();
    jsResult["items"][0]["status"] = "OK";
    checkRejected(jsResult, context, AiResultStatus::kStatus, "QC unknown status");

    jsResult = makeQcReviewResult();
    jsResult["items"][0]["evidence_ids"] = Json::array();
    checkRejected(jsResult, context, AiResultStatus::kEvidence,
                  "QC supported requires evidence");

    jsResult = makeQcReviewResult();
    jsResult["items"][0]["evidence_ids"] = Json::array({kFrameId, kFrameId});
    checkRejected(jsResult, context, AiResultStatus::kEvidence,
                  "QC duplicate evidence");

    jsResult = makeQcReviewResult();
    jsResult["items"][0]["evidence_ids"] = Json::array({textOf('f', 32)});
    checkRejected(jsResult, context, AiResultStatus::kEvidence,
                  "QC unknown evidence");

    jsResult = makeQcReviewResult();
    Json jsManyIds = Json::array();
    for (std::size_t nIndex = 1; nIndex <= kAiResultMaxEvidenceIdsPerItem + 1; ++nIndex) {
        jsManyIds.push_back(idOfNumber(nIndex));
    }
    jsResult["items"][0]["evidence_ids"] = jsManyIds;
    checkRejected(jsResult, context, AiResultStatus::kLimit,
                  "QC per-item evidence over limit");

    jsResult = makeQcReviewResult();
    jsResult["items"][0]["conclusion"] = "";
    checkRejected(jsResult, context, AiResultStatus::kInvalidResult,
                  "QC empty conclusion");

    jsResult = makeQcReviewResult();
    jsResult["items"][0]["conclusion"] = textOf('x', kAiResultMaxConclusionChars + 1);
    checkRejected(jsResult, context, AiResultStatus::kInvalidResult,
                  "QC overlong conclusion");

    jsResult = makeQcReviewResult();
    jsResult["items"][1]["recommendation"] = "";
    checkRejected(jsResult, context, AiResultStatus::kInvalidResult,
                  "QC empty recommendation");

    jsResult = makeQcReviewResult();
    jsResult["items"][1]["recommendation"] =
        textOf('x', kAiResultMaxRecommendationChars + 1);
    checkRejected(jsResult, context, AiResultStatus::kInvalidResult,
                  "QC overlong recommendation");

    jsResult = makeQcReviewResult();
    jsResult["items"][0]["confidence"] = true;
    checkRejected(jsResult, context, AiResultStatus::kInvalidResult,
                  "QC bool confidence");

    jsResult = makeQcReviewResult();
    jsResult["limitations"] = Json::array({"TIME_UNCERTAIN"});
    checkRejected(jsResult, context, AiResultStatus::kLimitations,
                  "QC limitation not an actual gap");

    jsResult = makeQcReviewResult();
    jsResult["items"][0]["event_id"] = "not-an-id";
    checkRejected(jsResult, context, AiResultStatus::kIdentity,
                  "QC malformed event id");

    jsResult = makeQcReviewResult();
    jsResult["items"][0]["event_id"] = kEvent1;
    jsResult["items"][0]["extra"] = nullptr;
    checkRejected(jsResult, context, AiResultStatus::kInvalidResult,
                  "QC open item key");

    // QC 任务不接受 note：与任意未知键一样拒绝，行为不因标注分支新增字段而改变。
    jsResult = makeQcReviewResult();
    jsResult["items"][0]["note"] = "caption";
    checkRejected(jsResult, context, AiResultStatus::kInvalidResult,
                  "QC note is an unknown key");

    Json jsOldQc = Json{
        {"schema_version", 1},
        {"task_kind", "QC_ADVISORY"},
        {"episode_id", kEpisodeId},
        {"window_id", kWindowId},
        {"items", Json::array()},
        {"limitations", Json::array()},
    };
    checkRejected(jsOldQc, context, AiResultStatus::kInvalidResult,
                  "old QC_ADVISORY is rejected by v2 lane");
}

void testContextRejects() {
    const Json jsAnnotation = makeAnnotationResult();
    const Json jsQc = makeQcReviewResult();

    AiResultFrozenContext context = makeContext(AiResultTaskKind::kAnnotationV1);
    context.m_strTaskId = "bad";
    checkRejected(jsAnnotation, context, AiResultStatus::kInvalidContext,
                  "context invalid task id");

    context = makeContext(AiResultTaskKind::kAnnotationV1);
    context.m_strEpisodeId = "01";
    checkRejected(jsAnnotation, context, AiResultStatus::kInvalidContext,
                  "context invalid episode id");

    context = makeContext(AiResultTaskKind::kAnnotationV1);
    context.m_u64WindowEndUs = context.m_u64WindowStartUs;
    checkRejected(jsAnnotation, context, AiResultStatus::kInvalidContext,
                  "context empty window");

    context = makeContext(AiResultTaskKind::kAnnotationV1);
    context.m_vEvidence[1].m_strEvidenceId = kFrameId;
    checkRejected(jsAnnotation, context, AiResultStatus::kInvalidContext,
                  "context duplicate evidence");

    context = makeContext(AiResultTaskKind::kAnnotationV1);
    context.m_vEvidence[0].m_strModality = "audio";
    checkRejected(jsAnnotation, context, AiResultStatus::kInvalidContext,
                  "context unknown modality");

    context = makeContext(AiResultTaskKind::kAnnotationV1);
    context.m_vEvidence[0].m_optTimeUs.reset();
    checkRejected(jsAnnotation, context, AiResultStatus::kInvalidContext,
                  "context frame without time");

    context = makeContext(AiResultTaskKind::kAnnotationV1);
    context.m_vEvidence[0].m_strLocator.reset();
    checkRejected(jsAnnotation, context, AiResultStatus::kInvalidContext,
                  "context frame without locator");

    context = makeContext(AiResultTaskKind::kAnnotationV1);
    context.m_vEvidence[0].m_strSha256 = "bad";
    checkRejected(jsAnnotation, context, AiResultStatus::kInvalidContext,
                  "context invalid digest");

    context = makeContext(AiResultTaskKind::kAnnotationV1);
    context.m_vEvidence[0].m_optTimeUs = std::uint64_t{10000001};
    checkRejected(jsAnnotation, context, AiResultStatus::kInvalidContext,
                  "context evidence time outside window");

    // 空标签白名单合法：note-only 候选仍成功；带 label_id 的候选被白名单拒绝。
    context = makeContext(AiResultTaskKind::kAnnotationV1);
    context.m_vLabels.clear();
    Json jsNoteOnly = makeAnnotationResult();
    jsNoteOnly["items"][0].erase("label_id");
    jsNoteOnly["items"][0]["note"] = "未提升标签";
    check(validateAiResult(jsNoteOnly, context).m_eStatus == AiResultStatus::kOk,
          "context empty labels accepts note-only item");
    checkRejected(jsAnnotation, context, AiResultStatus::kLabel,
                  "context empty labels rejects label item");

    context = makeContext(AiResultTaskKind::kAnnotationV1);
    context.m_vLabels.push_back({kLabelInterval, "interval"});
    checkRejected(jsAnnotation, context, AiResultStatus::kInvalidContext,
                  "context duplicate label");

    context = makeContext(AiResultTaskKind::kAnnotationV1);
    context.m_vAllowedArms.clear();
    checkRejected(jsAnnotation, context, AiResultStatus::kInvalidContext,
                  "context empty arms");

    context = makeContext(AiResultTaskKind::kAnnotationV1);
    context.m_nMaxTotalEvidenceRefs = 0;
    checkRejected(jsAnnotation, context, AiResultStatus::kInvalidContext,
                  "context max refs zero");

    context = makeContext(AiResultTaskKind::kQcSegmentReviewV2);
    context.m_vExpectedEventIds.clear();
    checkRejected(jsQc, context, AiResultStatus::kInvalidContext,
                  "context empty expected events");

    context = makeContext(AiResultTaskKind::kQcSegmentReviewV2);
    context.m_vExpectedEventIds.push_back(kEvent1);
    checkRejected(jsQc, context, AiResultStatus::kInvalidContext,
                  "context duplicate expected events");

    context = makeContext(AiResultTaskKind::kQcSegmentReviewV2);
    context.m_vAllowedLimitations = {"UNKNOWN"};
    checkRejected(jsQc, context, AiResultStatus::kInvalidContext,
                  "context unknown limitation");
}

void testDeterminism() {
    const AiResultFrozenContext context = makeContext(AiResultTaskKind::kAnnotationV1);

    Json jsForward;
    jsForward["schema_version"] = 1;
    jsForward["task_kind"] = "ANNOTATION_CANDIDATE";
    jsForward["episode_id"] = kEpisodeId;
    jsForward["window_id"] = kWindowId;
    jsForward["items"] = makeAnnotationResult()["items"];
    jsForward["limitations"] = makeAnnotationResult()["limitations"];

    Json jsReverse;
    jsReverse["limitations"] = makeAnnotationResult()["limitations"];
    jsReverse["items"] = makeAnnotationResult()["items"];
    jsReverse["window_id"] = kWindowId;
    jsReverse["episode_id"] = kEpisodeId;
    jsReverse["task_kind"] = "ANNOTATION_CANDIDATE";
    jsReverse["schema_version"] = 1;

    const AiResultValidation first = validateAiResult(jsForward, context);
    const AiResultValidation second = validateAiResult(jsReverse, context);
    check(first.m_eStatus == AiResultStatus::kOk &&
              second.m_eStatus == AiResultStatus::kOk,
          "determinism both accepted");
    check(first.m_strCanonicalJson == second.m_strCanonicalJson,
          "determinism canonical JSON independent of input order");
    check(first.m_strDigest == second.m_strDigest, "determinism digest");
    check(first.m_strDigest == kAnnotationDigest, "determinism expected digest");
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

    runStage("testAnnotationAccepts", testAnnotationAccepts);
    runStage("testAnnotationRejects", testAnnotationRejects);
    runStage("testAnnotationNote", testAnnotationNote);
    runStage("testAnnotationUnpromotedLabel", testAnnotationUnpromotedLabel);
    runStage("testQcAccepts", testQcAccepts);
    runStage("testQcRejects", testQcRejects);
    runStage("testContextRejects", testContextRejects);
    runStage("testDeterminism", testDeterminism);

    if (g_nFailures != 0) {
        std::cerr << g_nFailures << " / " << g_nChecks << " checks failed\n";
        return 1;
    }
    std::cout << "all " << g_nChecks << " checks passed\n";
    return 0;
}
