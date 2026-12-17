/**
 * @file ai_annotation_provenance.cpp
 * @brief `ai_sources` 的纯对账与提交采纳派生。
 *
 * 本文件只做内存内确定性判断：不读存储/时钟/配置/网络、不调用模型、不修改传入 JSON。
 * 所有失败都发生在构造输出之前，只返回稳定 code、静态文案与可选事件/来源下标。
 */

#include "engine/ai_annotation_provenance.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "common/jsonutil.h"
#include "common/textutil.h"

namespace sp::engine::ai {
namespace {

constexpr const char *kKindInterval = "interval";
constexpr const char *kKindPoint = "point";
constexpr const char *kAttrArm = "arm";
constexpr const char *kAttrObjectId = "object_id";
constexpr const char *kArmLeft = "left";
constexpr const char *kArmRight = "right";
constexpr const char *kArmBoth = "both";
constexpr const char *kRecordEvent = "event";
constexpr const char *kActionAccept = "ACCEPT";
constexpr const char *kActionAdjust = "ADJUST";
constexpr const char *kStateAttached = "ATTACHED";
constexpr const char *kStateRemoved = "REMOVED";
constexpr std::size_t kEvidenceRefsMax = 32;

bool isLowerHex(const std::string &strValue) {
    for (const char cChar : strValue) {
        const bool bDigit = cChar >= '0' && cChar <= '9';
        const bool bLower = cChar >= 'a' && cChar <= 'f';
        if (!bDigit && !bLower) {
            return false;
        }
    }
    return true;
}

bool isId32(const std::string &strValue) {
    return strValue.size() == std::size_t{32} && isLowerHex(strValue);
}

bool isDigest64(const std::string &strValue) {
    return strValue.size() == std::size_t{64} && isLowerHex(strValue);
}

bool isObjectIdText(const std::string &strValue) {
    if (strValue.empty() || strValue.size() > std::size_t{64}) {
        return false;
    }
    for (const char cChar : strValue) {
        const bool bAlpha = (cChar >= 'A' && cChar <= 'Z') || (cChar >= 'a' && cChar <= 'z');
        const bool bDigit = cChar >= '0' && cChar <= '9';
        const bool bOther = cChar == '_' || cChar == '.' || cChar == ':' || cChar == '-';
        if (!bAlpha && !bDigit && !bOther) {
            return false;
        }
    }
    return true;
}

bool hasControlChar(const std::string &strValue) {
    for (const char cChar : strValue) {
        if (static_cast<unsigned char>(cChar) < 0x20U) {
            return true;
        }
    }
    return false;
}

const Json *findField(const Json &jsObject, const char *szKey) {
    const auto iter = jsObject.find(szKey);
    if (iter == jsObject.end()) {
        return nullptr;
    }
    return &(*iter);
}

bool readString(const Json &jsObject, const char *szKey, std::string &strOut) {
    const Json *pValue = findField(jsObject, szKey);
    if (pValue == nullptr || !pValue->is_string()) {
        return false;
    }
    strOut = pValue->get<std::string>();
    return true;
}

bool readU64(const Json &jsObject, const char *szKey, std::uint64_t &u64Out) {
    const Json *pValue = findField(jsObject, szKey);
    if (pValue == nullptr) {
        return false;
    }
    if (pValue->is_number_unsigned()) {
        u64Out = pValue->get<std::uint64_t>();
        return true;
    }
    if (pValue->is_number_integer()) {
        const std::int64_t i64Value = pValue->get<std::int64_t>();
        if (i64Value < 0) {
            return false;
        }
        u64Out = static_cast<std::uint64_t>(i64Value);
        return true;
    }
    return false;
}

bool readI64(const Json &jsObject, const char *szKey, std::int64_t &i64Out) {
    const Json *pValue = findField(jsObject, szKey);
    if (pValue == nullptr) {
        return false;
    }
    if (pValue->is_number_unsigned()) {
        const std::uint64_t u64Value = pValue->get<std::uint64_t>();
        if (u64Value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            return false;
        }
        i64Out = static_cast<std::int64_t>(u64Value);
        return true;
    }
    if (pValue->is_number_integer()) {
        i64Out = pValue->get<std::int64_t>();
        return true;
    }
    return false;
}

/**
 * @brief 归一化事件内容并计算摘要。
 *
 * 输出对象为 `{kind,label_id?,start_us,end_us,attrs,note}`：忽略显示名与
 * record/schema_version/episode_index；attrs 缺省/null 等价空对象且省略 null 成员；
 * note 缺省/null 等价空串。`label_id` 可选：缺省/空串表示 clip 标签尚未提升为项目
 * 标签，输出时不写该键（与导入来源快照逐字一致）；非空时必须仍是 32 位小写十六进制。
 * 该归一化同时用于 source_event 与草稿事件比较。
 */
bool normalizeEventCore(const Json &jsEvent, bool bSourceOnly, Json &jsOut,
                        std::string &strError) {
    if (!jsEvent.is_object()) {
        strError = "事件必须是对象";
        return false;
    }
    static const std::set<std::string> setEventKeys = {
        "schema_version", "episode_index", "record",   "event_id", "kind",
        "label_id",       "label_name",    "start_us", "end_us",   "note",
        "attrs"};
    static const std::set<std::string> setSourceKeys = {"kind",   "label_id", "start_us",
                                                        "end_us", "note",     "attrs"};
    const std::set<std::string> &setAllowed = bSourceOnly ? setSourceKeys : setEventKeys;
    for (auto iter = jsEvent.begin(); iter != jsEvent.end(); ++iter) {
        if (!setAllowed.contains(iter.key())) {
            strError = "事件含未知字段: " + iter.key();
            return false;
        }
    }
    if (!bSourceOnly) {
        const Json *pRecord = findField(jsEvent, "record");
        if (pRecord != nullptr && !pRecord->is_null()) {
            if (!pRecord->is_string() || pRecord->get<std::string>() != kRecordEvent) {
                strError = "事件的 record 只能是 event";
                return false;
            }
        }
        const Json *pSchema = findField(jsEvent, "schema_version");
        if (pSchema != nullptr && !pSchema->is_null()) {
            std::int64_t i64Schema = 0;
            if (!readI64(jsEvent, "schema_version", i64Schema) || i64Schema < 1 ||
                i64Schema > 2) {
                strError = "schema_version 超出支持范围";
                return false;
            }
        }
        const Json *pName = findField(jsEvent, "label_name");
        if (pName != nullptr && !pName->is_null() && !pName->is_string()) {
            strError = "label_name 必须是字符串";
            return false;
        }
    }

    std::string strKind;
    std::string strLabelId;
    if (!readString(jsEvent, "kind", strKind) ||
        (strKind != kKindInterval && strKind != kKindPoint)) {
        strError = "kind 只能是 interval 或 point";
        return false;
    }
    const Json *pLabelId = findField(jsEvent, "label_id");
    if (pLabelId != nullptr && !pLabelId->is_null()) {
        if (!pLabelId->is_string()) {
            strError = "label_id 必须是 32 位小写十六进制";
            return false;
        }
        strLabelId = pLabelId->get<std::string>();
        if (!strLabelId.empty() && !isId32(strLabelId)) {
            strError = "label_id 必须是 32 位小写十六进制";
            return false;
        }
    }
    std::uint64_t u64Start = 0;
    std::uint64_t u64End = 0;
    if (!readU64(jsEvent, "start_us", u64Start) || !readU64(jsEvent, "end_us", u64End)) {
        strError = "start_us/end_us 必须是非负整数微秒";
        return false;
    }
    if (strKind == kKindInterval && u64Start >= u64End) {
        strError = "区间事件要求 start_us < end_us";
        return false;
    }
    if (strKind == kKindPoint && u64Start != u64End) {
        strError = "瞬时事件要求 start_us == end_us";
        return false;
    }

    Json jsAttrs = Json::object();
    const Json *pAttrs = findField(jsEvent, "attrs");
    if (pAttrs != nullptr && !pAttrs->is_null()) {
        if (!pAttrs->is_object()) {
            strError = "attrs 必须是对象或 null";
            return false;
        }
        for (auto iter = pAttrs->begin(); iter != pAttrs->end(); ++iter) {
            if (iter.key() != kAttrArm && iter.key() != kAttrObjectId) {
                strError = "attrs 含未知键: " + iter.key();
                return false;
            }
            if (iter->is_null()) {
                continue;
            }
            if (!iter->is_string()) {
                strError = "attrs." + iter.key() + " 必须是字符串";
                return false;
            }
            const std::string strValue = iter->get<std::string>();
            if (iter.key() == kAttrArm) {
                if (strValue != kArmLeft && strValue != kArmRight && strValue != kArmBoth) {
                    strError = "attrs.arm 只能是 left/right/both";
                    return false;
                }
            } else if (!isObjectIdText(strValue)) {
                strError = "attrs.object_id 必须是 ≤64 字符的 [A-Za-z0-9_.:-] 串";
                return false;
            }
            jsAttrs[iter.key()] = strValue;
        }
    }

    std::string strNote;
    const Json *pNote = findField(jsEvent, "note");
    if (pNote != nullptr && !pNote->is_null()) {
        if (!pNote->is_string()) {
            strError = "note 必须是字符串";
            return false;
        }
        strNote = pNote->get<std::string>();
        std::string strUtf8Error;
        if (!validUtf8(strNote, strUtf8Error)) {
            strError = "note 不是合法 UTF-8";
            return false;
        }
    }

    jsOut = Json{{"kind", strKind},      {"start_us", u64Start},
                 {"end_us", u64End},     {"attrs", jsAttrs},
                 {"note", strNote}};
    if (!strLabelId.empty()) {
        jsOut["label_id"] = strLabelId;
    }
    return true;
}

struct ParsedEvent {
    Json m_jsOriginal;
    std::string m_strEventId;
    Json m_jsNormalized;
    std::string m_strDigest;
};

struct ParsedSource {
    Json m_jsOriginal;
    std::string m_strEventId;
    std::string m_strTaskId;
    std::string m_strWindowId;
    std::string m_strSuggestionId;
    std::string m_strResultDigest;
    Json m_jsSourceEvent;
    std::string m_strSourceEventDigest;
    std::string m_strImportedEventDigest;
    std::string m_strImportAction;
    std::string m_strReason;
    std::string m_strReasonEventDigest;
    bool m_bEdgeConfirmed = false;
    Json m_jsBaselineTarget;
    std::string m_strState;
};

bool parseEvent(const Json &jsEvent, ParsedEvent &parsed, std::string &strError) {
    if (!jsEvent.is_object()) {
        strError = "草稿事件必须是对象";
        return false;
    }
    std::string strEventId;
    if (!readString(jsEvent, "event_id", strEventId) || strEventId.empty() ||
        strEventId.size() > std::size_t{64} || hasControlChar(strEventId)) {
        strError = "event_id 缺失、过长或含控制字符";
        return false;
    }
    Json jsNormalized;
    if (!normalizeEventCore(jsEvent, false, jsNormalized, strError)) {
        return false;
    }
    parsed.m_jsOriginal = jsEvent;
    parsed.m_strEventId = strEventId;
    parsed.m_jsNormalized = std::move(jsNormalized);
    parsed.m_strDigest = jsonDigest(parsed.m_jsNormalized);
    return true;
}

bool validateBaselineTarget(const Json &jsBaseline, std::string &strError) {
    if (!jsBaseline.is_object()) {
        strError = "baseline_target 必须是对象";
        return false;
    }
    static const std::set<std::string> setAllowed = {"base_submission_id",
                                                     "base_annotation_digest",
                                                     "label_revision"};
    for (auto iter = jsBaseline.begin(); iter != jsBaseline.end(); ++iter) {
        if (!setAllowed.contains(iter.key())) {
            strError = "baseline_target 含未知字段: " + iter.key();
            return false;
        }
    }
    const auto iterSubmission = jsBaseline.find("base_submission_id");
    if (iterSubmission == jsBaseline.end()) {
        strError = "baseline_target 缺少 base_submission_id";
        return false;
    }
    if (!iterSubmission->is_null()) {
        if (!iterSubmission->is_string()) {
            strError = "base_submission_id 必须是字符串或 null";
            return false;
        }
        const std::string strSubmission = iterSubmission->get<std::string>();
        if (strSubmission.empty() || strSubmission.size() > std::size_t{256} ||
            hasControlChar(strSubmission)) {
            strError = "base_submission_id 非法";
            return false;
        }
    }
    const auto iterDigest = jsBaseline.find("base_annotation_digest");
    if (iterDigest == jsBaseline.end()) {
        strError = "baseline_target 缺少 base_annotation_digest";
        return false;
    }
    if (!iterDigest->is_null()) {
        if (!iterDigest->is_string() || !isDigest64(iterDigest->get<std::string>())) {
            strError = "base_annotation_digest 必须是 64 位十六进制或 null";
            return false;
        }
    }
    std::uint64_t u64LabelRevision = 0;
    if (!readU64(jsBaseline, "label_revision", u64LabelRevision)) {
        strError = "baseline_target.label_revision 必须是非负整数";
        return false;
    }
    return true;
}

bool parseSource(const Json &jsSource, ParsedSource &parsed, std::string &strError) {
    if (!jsSource.is_object()) {
        strError = "AI 来源必须是对象";
        return false;
    }
    static const std::set<std::string> setAllowed = {
        "event_id",           "task_id",
        "window_id",          "suggestion_id",
        "result_digest",      "source_event",
        "source_event_digest", "imported_event_digest",
        "import_action",      "reason",
        "edge_confirmed",     "baseline_target",
        "state",              "reason_event_digest",
        "review_required",    "evidence_refs"};
    for (auto iter = jsSource.begin(); iter != jsSource.end(); ++iter) {
        if (!setAllowed.contains(iter.key())) {
            strError = "AI 来源含未知字段: " + iter.key();
            return false;
        }
    }

    std::string strEventId;
    std::string strTaskId;
    std::string strWindowId;
    std::string strSuggestionId;
    std::string strResultDigest;
    if (!readString(jsSource, "event_id", strEventId) || !isId32(strEventId)) {
        strError = "来源 event_id 必须是 32 位小写十六进制";
        return false;
    }
    if (!readString(jsSource, "task_id", strTaskId) || !isId32(strTaskId)) {
        strError = "来源 task_id 必须是 32 位小写十六进制";
        return false;
    }
    if (!readString(jsSource, "window_id", strWindowId) || strWindowId.empty() ||
        strWindowId.size() > std::size_t{64} || hasControlChar(strWindowId)) {
        strError = "来源 window_id 非法";
        return false;
    }
    if (!readString(jsSource, "suggestion_id", strSuggestionId) || strSuggestionId.empty() ||
        strSuggestionId.size() > std::size_t{64} || hasControlChar(strSuggestionId)) {
        strError = "来源 suggestion_id 非法";
        return false;
    }
    if (!readString(jsSource, "result_digest", strResultDigest) ||
        !isDigest64(strResultDigest)) {
        strError = "来源 result_digest 必须是 64 位小写十六进制";
        return false;
    }

    const Json *pSourceEvent = findField(jsSource, "source_event");
    if (pSourceEvent == nullptr) {
        strError = "来源缺少 source_event";
        return false;
    }
    Json jsNormalizedSource;
    if (!normalizeEventCore(*pSourceEvent, true, jsNormalizedSource, strError)) {
        return false;
    }
    const std::string strComputedSourceDigest = jsonDigest(jsNormalizedSource);

    std::string strSourceDigest;
    if (!readString(jsSource, "source_event_digest", strSourceDigest) ||
        !isDigest64(strSourceDigest)) {
        strError = "来源 source_event_digest 必须是 64 位小写十六进制";
        return false;
    }
    if (strSourceDigest != strComputedSourceDigest) {
        strError = "source_event 与 source_event_digest 不一致";
        return false;
    }

    std::string strImportedDigest;
    if (!readString(jsSource, "imported_event_digest", strImportedDigest) ||
        !isDigest64(strImportedDigest)) {
        strError = "来源 imported_event_digest 必须是 64 位小写十六进制";
        return false;
    }
    Json jsImported = jsNormalizedSource;
    jsImported["event_id"] = strEventId;
    if (strImportedDigest != jsonDigest(jsImported)) {
        strError = "imported_event_digest 与来源事件不一致";
        return false;
    }

    std::string strImportAction;
    if (!readString(jsSource, "import_action", strImportAction) ||
        (strImportAction != kActionAccept && strImportAction != kActionAdjust)) {
        strError = "来源 import_action 只能是 ACCEPT 或 ADJUST";
        return false;
    }

    std::string strReason;
    if (const Json *pReason = findField(jsSource, "reason"); pReason != nullptr) {
        if (!pReason->is_string()) {
            strError = "来源 reason 必须是字符串";
            return false;
        }
        strReason = pReason->get<std::string>();
        std::string strUtf8Error;
        if (!validUtf8(strReason, strUtf8Error)) {
            strError = "来源 reason 不是合法 UTF-8";
            return false;
        }
        if (strReason.size() > kAiProvenanceMaxReasonBytes) {
            strError = "来源 reason 超过 512 字节";
            return false;
        }
    }

    std::string strReasonDigest;
    if (const Json *pReasonDigest = findField(jsSource, "reason_event_digest");
        pReasonDigest != nullptr) {
        if (!pReasonDigest->is_string() ||
            !isDigest64(pReasonDigest->get<std::string>())) {
            strError = "来源 reason_event_digest 必须是 64 位小写十六进制";
            return false;
        }
        strReasonDigest = pReasonDigest->get<std::string>();
    }
    if (strReason.empty()) {
        if (!strReasonDigest.empty()) {
            strError = "来源没有理由却带 reason_event_digest";
            return false;
        }
    } else if (strReasonDigest.empty()) {
        // 兼容旧记录：理由记录时没有显式内容摘要，按导入时的源内容视为其适用修订。
        strReasonDigest = strSourceDigest;
    }

    bool bEdgeConfirmed = false;
    if (const Json *pEdge = findField(jsSource, "edge_confirmed"); pEdge != nullptr) {
        if (!pEdge->is_boolean()) {
            strError = "来源 edge_confirmed 必须是布尔";
            return false;
        }
        bEdgeConfirmed = pEdge->get<bool>();
    }

    const Json *pBaseline = findField(jsSource, "baseline_target");
    if (pBaseline == nullptr) {
        strError = "来源缺少 baseline_target";
        return false;
    }
    if (!validateBaselineTarget(*pBaseline, strError)) {
        return false;
    }

    if (const Json *pEvidenceRefs = findField(jsSource, "evidence_refs");
        pEvidenceRefs != nullptr) {
        if (!pEvidenceRefs->is_array() || pEvidenceRefs->empty() ||
            pEvidenceRefs->size() > kEvidenceRefsMax) {
            strError = "来源 evidence_refs 必须是 1..32 条数组";
            return false;
        }
        std::set<std::string> setEvidenceIds;
        for (const Json &jsRef : *pEvidenceRefs) {
            if (!jsRef.is_object()) {
                strError = "evidence_ref 必须是对象";
                return false;
            }
            static const std::set<std::string> setRefKeys = {"evidence_id", "sha256",
                                                             "time_us"};
            for (auto iter = jsRef.begin(); iter != jsRef.end(); ++iter) {
                if (!setRefKeys.contains(iter.key())) {
                    strError = "evidence_ref 含未知字段";
                    return false;
                }
            }
            std::string strEvidenceId;
            std::string strSha256;
            if (!readString(jsRef, "evidence_id", strEvidenceId) || !isId32(strEvidenceId)) {
                strError = "evidence_ref.evidence_id 必须是 32 位小写十六进制";
                return false;
            }
            if (!readString(jsRef, "sha256", strSha256) || !isDigest64(strSha256)) {
                strError = "evidence_ref.sha256 必须是 64 位小写十六进制";
                return false;
            }
            if (!setEvidenceIds.insert(strEvidenceId).second) {
                strError = "evidence_ref.evidence_id 重复";
                return false;
            }
            if (const Json *pTime = findField(jsRef, "time_us"); pTime != nullptr) {
                std::uint64_t u64Time = 0;
                if (!readU64(jsRef, "time_us", u64Time)) {
                    strError = "evidence_ref.time_us 必须是非负整数";
                    return false;
                }
            }
        }
    }

    std::string strState = kStateAttached;
    if (const Json *pState = findField(jsSource, "state"); pState != nullptr) {
        if (!pState->is_string()) {
            strError = "来源 state 必须是字符串";
            return false;
        }
        const std::string strStateValue = pState->get<std::string>();
        if (strStateValue != kStateAttached && strStateValue != kStateRemoved) {
            strError = "来源 state 只能是 ATTACHED 或 REMOVED";
            return false;
        }
        strState = strStateValue;
    }
    if (const Json *pReview = findField(jsSource, "review_required"); pReview != nullptr) {
        if (!pReview->is_boolean()) {
            strError = "来源 review_required 必须是布尔";
            return false;
        }
    }

    parsed.m_jsOriginal = jsSource;
    parsed.m_strEventId = strEventId;
    parsed.m_strTaskId = strTaskId;
    parsed.m_strWindowId = strWindowId;
    parsed.m_strSuggestionId = strSuggestionId;
    parsed.m_strResultDigest = strResultDigest;
    parsed.m_jsSourceEvent = std::move(jsNormalizedSource);
    parsed.m_strSourceEventDigest = strSourceDigest;
    parsed.m_strImportedEventDigest = strImportedDigest;
    parsed.m_strImportAction = strImportAction;
    parsed.m_strReason = strReason;
    parsed.m_strReasonEventDigest = strReasonDigest;
    parsed.m_bEdgeConfirmed = bEdgeConfirmed;
    parsed.m_jsBaselineTarget = *pBaseline;
    parsed.m_strState = strState;
    return true;
}

struct ParseFailure {
    AiProvenanceStatus m_eStatus = AiProvenanceStatus::kInvalidInput;
    std::string m_strMessage;
    std::size_t m_nEventIndex = kAiProvenanceNoIndex;
    std::size_t m_nSourceIndex = kAiProvenanceNoIndex;
};

bool parseEvents(const Json &jsEvents, std::vector<ParsedEvent> &vEvents,
                 std::map<std::string, std::size_t> &mapEventIndex, ParseFailure &failure) {
    if (!jsEvents.is_array()) {
        failure.m_eStatus = AiProvenanceStatus::kInvalidInput;
        failure.m_strMessage = "events 必须是数组";
        return false;
    }
    if (jsEvents.size() > kAiProvenanceMaxEvents) {
        failure.m_eStatus = AiProvenanceStatus::kLimit;
        failure.m_strMessage = "事件数量超过草稿上限";
        return false;
    }
    vEvents.reserve(jsEvents.size());
    for (std::size_t nIndex = 0; nIndex < jsEvents.size(); ++nIndex) {
        ParsedEvent parsed;
        std::string strError;
        if (!parseEvent(jsEvents[nIndex], parsed, strError)) {
            failure.m_eStatus = AiProvenanceStatus::kInvalidEvent;
            failure.m_strMessage = std::move(strError);
            failure.m_nEventIndex = nIndex;
            return false;
        }
        if (mapEventIndex.contains(parsed.m_strEventId)) {
            failure.m_eStatus = AiProvenanceStatus::kDuplicateEvent;
            failure.m_strMessage = "草稿事件 event_id 重复";
            failure.m_nEventIndex = nIndex;
            return false;
        }
        mapEventIndex[parsed.m_strEventId] = nIndex;
        vEvents.push_back(std::move(parsed));
    }
    return true;
}

bool parseSources(const Json &jsSources, std::vector<ParsedSource> &vSources,
                  std::map<std::string, std::size_t> &mapSourceByEvent,
                  ParseFailure &failure) {
    if (!jsSources.is_array()) {
        failure.m_eStatus = AiProvenanceStatus::kInvalidInput;
        failure.m_strMessage = "ai_sources 必须是数组";
        return false;
    }
    if (jsSources.size() > kAiProvenanceMaxEvents) {
        failure.m_eStatus = AiProvenanceStatus::kLimit;
        failure.m_strMessage = "AI 来源数量超过草稿上限";
        return false;
    }
    vSources.reserve(jsSources.size());
    for (std::size_t nIndex = 0; nIndex < jsSources.size(); ++nIndex) {
        ParsedSource parsed;
        std::string strError;
        if (!parseSource(jsSources[nIndex], parsed, strError)) {
            failure.m_eStatus = AiProvenanceStatus::kInvalidSource;
            failure.m_strMessage = std::move(strError);
            failure.m_nSourceIndex = nIndex;
            return false;
        }
        if (mapSourceByEvent.contains(parsed.m_strEventId)) {
            failure.m_eStatus = AiProvenanceStatus::kDuplicateSource;
            failure.m_strMessage = "同一 event_id 存在多条 AI 来源";
            failure.m_nSourceIndex = nIndex;
            return false;
        }
        mapSourceByEvent[parsed.m_strEventId] = nIndex;
        vSources.push_back(std::move(parsed));
    }
    return true;
}

bool parseEditReasons(const Json &jsEditReasons,
                      const std::map<std::string, std::size_t> &mapEventIndex,
                      const std::map<std::string, std::size_t> &mapSourceByEvent,
                      std::map<std::string, std::string> &mapReasons,
                      ParseFailure &failure) {
    if (jsEditReasons.is_null()) {
        return true;
    }
    if (!jsEditReasons.is_object()) {
        failure.m_eStatus = AiProvenanceStatus::kInvalidInput;
        failure.m_strMessage = "ai_edit_reasons 必须是对象";
        return false;
    }
    if (jsEditReasons.size() > kAiProvenanceMaxEvents) {
        failure.m_eStatus = AiProvenanceStatus::kLimit;
        failure.m_strMessage = "ai_edit_reasons 条目超过草稿上限";
        return false;
    }
    for (auto iter = jsEditReasons.begin(); iter != jsEditReasons.end(); ++iter) {
        if (!iter->is_string()) {
            failure.m_eStatus = AiProvenanceStatus::kReasonInvalid;
            failure.m_strMessage = "编辑理由必须是字符串";
            return false;
        }
        const std::string strReason = iter->get<std::string>();
        std::string strUtf8Error;
        if (strReason.empty() || !validUtf8(strReason, strUtf8Error)) {
            failure.m_eStatus = AiProvenanceStatus::kReasonInvalid;
            failure.m_strMessage = "编辑理由为空或不是合法 UTF-8";
            return false;
        }
        if (strReason.size() > kAiProvenanceMaxReasonBytes) {
            failure.m_eStatus = AiProvenanceStatus::kReasonInvalid;
            failure.m_strMessage = "编辑理由超过 512 字节";
            return false;
        }
        const auto iterEvent = mapEventIndex.find(iter.key());
        if (iterEvent == mapEventIndex.end()) {
            failure.m_eStatus = AiProvenanceStatus::kReasonUnknownEvent;
            failure.m_strMessage = "编辑理由指向不存在的事件";
            return false;
        }
        if (!mapSourceByEvent.contains(iter.key())) {
            failure.m_eStatus = AiProvenanceStatus::kReasonUnknownEvent;
            failure.m_strMessage = "编辑理由指向没有 AI 来源的事件";
            failure.m_nEventIndex = iterEvent->second;
            return false;
        }
        mapReasons[iter.key()] = strReason;
    }
    return true;
}

std::string codeOf(AiProvenanceStatus eStatus) {
    return aiProvenanceStatusCode(eStatus);
}

}  // namespace

const char *aiProvenanceStatusCode(AiProvenanceStatus eStatus) {
    switch (eStatus) {
        case AiProvenanceStatus::kOk:
            return "ok";
        case AiProvenanceStatus::kInvalidInput:
            return "ai_provenance_invalid_input";
        case AiProvenanceStatus::kInvalidEvent:
            return "ai_provenance_invalid_event";
        case AiProvenanceStatus::kInvalidSource:
            return "ai_provenance_invalid_source";
        case AiProvenanceStatus::kDuplicateEvent:
            return "ai_provenance_duplicate_event";
        case AiProvenanceStatus::kDuplicateSource:
            return "ai_provenance_duplicate_source";
        case AiProvenanceStatus::kLimit:
            return "ai_provenance_limit";
        case AiProvenanceStatus::kReasonInvalid:
            return "ai_provenance_reason_invalid";
        case AiProvenanceStatus::kReasonUnknownEvent:
            return "ai_provenance_reason_unknown_event";
        case AiProvenanceStatus::kStateConflict:
            return "ai_provenance_state_conflict";
        case AiProvenanceStatus::kReasonRequired:
            return "ai_reason_required";
    }
    return "ai_provenance_invalid_input";
}

AiProvenanceReconciliation reconcileAiAnnotationProvenance(const Json &jsStoredSources,
                                                           const Json &jsEvents,
                                                           const Json &jsEditReasons) {
    AiProvenanceReconciliation result;
    const auto makeFailure = [](const ParseFailure &failure) {
        AiProvenanceReconciliation failed;
        failed.m_eStatus = failure.m_eStatus;
        failed.m_strCode = codeOf(failure.m_eStatus);
        failed.m_strMessage = failure.m_strMessage;
        failed.m_nEventIndex = failure.m_nEventIndex;
        failed.m_nSourceIndex = failure.m_nSourceIndex;
        return failed;
    };

    std::vector<ParsedEvent> vEvents;
    std::map<std::string, std::size_t> mapEventIndex;
    ParseFailure failure;
    if (!parseEvents(jsEvents, vEvents, mapEventIndex, failure)) {
        return makeFailure(failure);
    }
    std::vector<ParsedSource> vSources;
    std::map<std::string, std::size_t> mapSourceByEvent;
    if (!parseSources(jsStoredSources, vSources, mapSourceByEvent, failure)) {
        return makeFailure(failure);
    }
    std::map<std::string, std::string> mapReasons;
    if (!parseEditReasons(jsEditReasons, mapEventIndex, mapSourceByEvent, mapReasons,
                          failure)) {
        return makeFailure(failure);
    }

    // 先给所有事件建立默认摘要，再按来源补 ATTACHED/REMOVED 与理由状态。
    for (const ParsedEvent &event : vEvents) {
        result.m_mapEvents[event.m_strEventId] = AiProvenanceEventSummary{};
    }

    for (const ParsedSource &source : vSources) {
        const auto iterEvent = mapEventIndex.find(source.m_strEventId);
        const bool bAttached = iterEvent != mapEventIndex.end();
        bool bAltered = false;
        bool bReviewRequired = false;
        std::string strReason = source.m_strReason;
        std::string strReasonDigest = source.m_strReasonEventDigest;

        if (bAttached) {
            const ParsedEvent &event = vEvents[iterEvent->second];
            bAltered = event.m_strDigest != source.m_strSourceEventDigest;
            const auto iterReason = mapReasons.find(source.m_strEventId);
            if (iterReason != mapReasons.end()) {
                strReason = iterReason->second;
                strReasonDigest = event.m_strDigest;
            } else if (!strReason.empty() && strReasonDigest == event.m_strDigest) {
                strReasonDigest = event.m_strDigest;
            } else {
                strReason.clear();
                strReasonDigest.clear();
                bReviewRequired = bAltered;
            }
            AiProvenanceEventSummary &summary = result.m_mapEvents[source.m_strEventId];
            summary.m_bHasSource = true;
            summary.m_bAttached = true;
            summary.m_bAltered = bAltered;
            summary.m_bReviewRequired = bReviewRequired;
        } else {
            // 已删除：只保留来源并标 REMOVED，事件摘要表不包含不再存在的事件。
        }

        Json jsEntry = source.m_jsOriginal;
        jsEntry["state"] = bAttached ? kStateAttached : kStateRemoved;
        jsEntry["reason"] = strReason;
        if (strReason.empty()) {
            jsEntry.erase("reason_event_digest");
        } else {
            jsEntry["reason_event_digest"] = strReasonDigest;
        }
        jsEntry["review_required"] = bReviewRequired;
        result.m_jsSources.push_back(std::move(jsEntry));
    }

    result.m_eStatus = AiProvenanceStatus::kOk;
    result.m_strCode = codeOf(AiProvenanceStatus::kOk);
    return result;
}

AiAnnotationAdoptionDerivation deriveAiAnnotationAdoptions(const Json &jsStoredSources,
                                                           const Json &jsEvents) {
    AiAnnotationAdoptionDerivation result;
    const auto makeFailure = [](const ParseFailure &failure) {
        AiAnnotationAdoptionDerivation failed;
        failed.m_eStatus = failure.m_eStatus;
        failed.m_strCode = codeOf(failure.m_eStatus);
        failed.m_strMessage = failure.m_strMessage;
        failed.m_nEventIndex = failure.m_nEventIndex;
        failed.m_nSourceIndex = failure.m_nSourceIndex;
        return failed;
    };

    std::vector<ParsedEvent> vEvents;
    std::map<std::string, std::size_t> mapEventIndex;
    ParseFailure failure;
    if (!parseEvents(jsEvents, vEvents, mapEventIndex, failure)) {
        return makeFailure(failure);
    }
    std::vector<ParsedSource> vSources;
    std::map<std::string, std::size_t> mapSourceByEvent;
    if (!parseSources(jsStoredSources, vSources, mapSourceByEvent, failure)) {
        return makeFailure(failure);
    }

    for (std::size_t nSourceIndex = 0; nSourceIndex < vSources.size(); ++nSourceIndex) {
        const ParsedSource &source = vSources[nSourceIndex];
        const auto iterEvent = mapEventIndex.find(source.m_strEventId);
        if (source.m_strState == kStateRemoved) {
            if (iterEvent != mapEventIndex.end()) {
                failure.m_eStatus = AiProvenanceStatus::kStateConflict;
                failure.m_strMessage = "来源已标记 REMOVED 但事件仍存在";
                failure.m_nEventIndex = iterEvent->second;
                failure.m_nSourceIndex = nSourceIndex;
                return makeFailure(failure);
            }
            continue;
        }
        if (iterEvent == mapEventIndex.end()) {
            // 已删除但尚未对账：提交只采纳仍存在的事件，不补写删除事实。
            continue;
        }
        const ParsedEvent &event = vEvents[iterEvent->second];
        AiAnnotationAdoptionDecision decision;
        decision.m_strEventId = source.m_strEventId;
        decision.m_strSourceEventDigest = source.m_strSourceEventDigest;
        decision.m_strCurrentEventDigest = event.m_strDigest;
        if (event.m_strDigest == source.m_strSourceEventDigest) {
            decision.m_strAction = kActionAccept;
        } else if (!source.m_strReason.empty() &&
                   source.m_strReasonEventDigest == event.m_strDigest) {
            decision.m_strAction = kActionAdjust;
            decision.m_strReason = source.m_strReason;
        } else {
            failure.m_eStatus = AiProvenanceStatus::kReasonRequired;
            failure.m_strMessage = "调整后的 AI 来源缺少当前内容修订的编辑理由";
            failure.m_nEventIndex = iterEvent->second;
            failure.m_nSourceIndex = nSourceIndex;
            return makeFailure(failure);
        }
        result.m_vAdoptions.push_back(std::move(decision));
    }

    result.m_eStatus = AiProvenanceStatus::kOk;
    result.m_strCode = codeOf(AiProvenanceStatus::kOk);
    return result;
}

}  // namespace sp::engine::ai
