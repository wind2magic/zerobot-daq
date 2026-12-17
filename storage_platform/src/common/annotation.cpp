/**
 * @file annotation.cpp
 * @brief 标注 JSONL 的校验、序列化与解析。
 *
 * 约束：
 *   - 事件字段走白名单，未知键一律拒绝；新增键必须先升 schema_version。
 *   - 时间字段单位为微秒；payload 中的取值必须在 episode 时长内。
 *   - 序列化按 (start_us, end_us, event_id) 排序，首行恒为 episode 记录。
 *   - 解析只读，v1 文件不写回。
 */

#include "common/annotation.h"

#include <algorithm>
#include <cstdio>
#include <limits>
#include <set>
#include <vector>

#include "common/crypto.h"
#include "common/error.h"
#include "common/textutil.h"

namespace sp {
namespace {

// 32 位小写十六进制（不抛异常，供 bool 校验器使用）。
bool isHexId(const std::string &strValue, size_t nLength) {
    if (strValue.size() != nLength) {
        return false;
    }
    for (char cChar : strValue) {
        const bool bHex = (cChar >= '0' && cChar <= '9') || (cChar >= 'a' && cChar <= 'f');
        if (!bHex) {
            return false;
        }
    }
    return true;
}

// 读取必须存在且非负的整数微秒字段，失败时写错误文案。
//
// - 缺字段与显式 null 报"缺少字段"，类型不符报"必须是整数微秒"。
bool getUint64Field(const Json &jsEvent, const char *szKey, uint64_t &u64Out,
                    std::string &strError) {
    const auto iterField = jsEvent.find(szKey);
    if (iterField == jsEvent.end() || iterField->is_null()) {
        strError = std::string("事件缺少字段 ") + szKey;
        return false;
    }
    if (!iterField->is_number_unsigned() && !iterField->is_number_integer()) {
        strError = std::string(szKey) + " 必须是整数微秒";
        return false;
    }
    if (iterField->is_number_integer() && iterField->get<int64_t>() < 0) {
        strError = std::string(szKey) + " 不能为负";
        return false;
    }
    u64Out = iterField->get<uint64_t>();
    return true;
}

// "#RRGGBB"。
bool isHexColor(const std::string &strColor) {
    if (strColor.size() != 7 || strColor[0] != '#') {
        return false;
    }
    for (size_t nIndex = 1; nIndex < 7; ++nIndex) {
        const char cChar = strColor[nIndex];
        const bool bHex = (cChar >= '0' && cChar <= '9') || (cChar >= 'a' && cChar <= 'f') ||
                          (cChar >= 'A' && cChar <= 'F');
        if (!bHex) {
            return false;
        }
    }
    return true;
}

// 匹配 chunk-<digits>/file-*.ext 形式的相对路径。
//
// - 段号必须全是数字，文件名必须非空并以给定扩展名结尾。
// - strPrefix 为空时用于 videos/<camera>/ 之下的相对路径。
bool matchesChunkFile(const std::string &strRel, const std::string &strPrefix,
                      const std::string &strExtension) {
    if (!strRel.starts_with(strPrefix + "chunk-")) {
        return false;
    }
    const size_t nSlash = strRel.find('/', strPrefix.size());
    if (nSlash == std::string::npos) {
        return false;
    }
    // chunk-N 段必须为非空数字。
    const std::string strChunk = strRel.substr(strPrefix.size(), nSlash - strPrefix.size());
    if (strChunk.size() <= std::string("chunk-").size()) {
        return false;
    }
    for (size_t nIndex = std::string("chunk-").size(); nIndex < strChunk.size(); ++nIndex) {
        if (strChunk[nIndex] < '0' || strChunk[nIndex] > '9') {
            return false;
        }
    }
    const std::string strFile = strRel.substr(nSlash + 1);
    return strFile.starts_with("file-") && strFile.size() > std::string("file-").size() &&
           strFile.ends_with(strExtension);
}

// 相机键只允许 [A-Za-z0-9_.-]，且不能是 "." 或 ".."。
bool isValidCameraKey(const std::string &strKey) {
    if (strKey.empty() || strKey == "." || strKey == "..") {
        return false;
    }
    for (char cChar : strKey) {
        const bool bOk = (cChar >= 'A' && cChar <= 'Z') || (cChar >= 'a' && cChar <= 'z') ||
                         (cChar >= '0' && cChar <= '9') || cChar == '_' || cChar == '-' ||
                         cChar == '.';
        if (!bOk) {
            return false;
        }
    }
    return true;
}

}  // namespace

// 生成 episode 的包内路径：<prefix>episode-%06llu.jsonl。
std::string annotationJsonlPath(const std::string &strPrefix, uint64_t u64EpisodeIndex) {
    char arrName[64];
    std::snprintf(arrName, sizeof(arrName), "episode-%06llu.jsonl",
                  static_cast<unsigned long long>(u64EpisodeIndex));
    return strPrefix + arrName;
}

// 由 v1 前缀推导 v2 前缀；尾部不是 v1/ 时原样返回。
std::string annotationPathPrefixV2(const std::string &strPrefixV1) {
    // 迁移期只配 v1 前缀，v2 由尾部 "v1/" 推导（§11.1 双路径）。
    std::string strTail = "v1/";
    const size_t nPos = strPrefixV1.rfind(strTail);
    if (nPos == std::string::npos || nPos + strTail.size() != strPrefixV1.size()) {
        return strPrefixV1;
    }
    return strPrefixV1.substr(0, nPos) + "v2/";
}

bool isAnnotationFailureReason(const std::string &strReason) {
    // 方案 §6.3「结果与失败原因」的固定词表。
    static const std::set<std::string> setReasons = {
        "missed_grasp",   "slip",           "wrong_object", "wrong_place", "collision",
        "occlusion",      "out_of_reach",   "planning_error", "operator_error",
        "hardware_error", "unknown"};
    return setReasons.contains(strReason);
}

// 返回 episode 记录的四个字段，取值全部为 null。
Json emptyAnnotationEpisodeFields() {
    return Json{{"ontology_version", nullptr},
                {"instruction", nullptr},
                {"outcome", nullptr},
                {"failures", nullptr}};
}

namespace {

// object_id：≤64 字符且只含 [A-Za-z0-9_.:-]（§11.1）。
bool isAnnotationObjectId(const std::string &strValue) {
    if (strValue.empty() || strValue.size() > 64) {
        return false;
    }
    for (char cChar : strValue) {
        const unsigned char uChar = static_cast<unsigned char>(cChar);
        if (!std::isalnum(uChar) && cChar != '_' && cChar != '.' && cChar != ':' &&
            cChar != '-') {
            return false;
        }
    }
    return true;
}

// 事件字段白名单（§11.1）：未知键一律 422，新增键必须升 schema_version。
bool isAllowedEventKey(const std::string &strKey) {
    static const std::set<std::string> setAllowed = {
        "schema_version", "episode_index", "record",        "event_id", "kind",
        "label_id",       "label_name",     "start_us",     "end_us",   "note",
        "attrs"};
    return setAllowed.contains(strKey);
}

}  // namespace

// 校验 episode 记录，失败时写错误文案。
//
// - episode 为 null 视为兼容旧客户端，由写入侧补 null 字段。
// - failures 最多 16 项，reason 必须来自受控词表，at_us 不得超过 episode 时长。
bool validateAnnotationEpisode(const Json &jsEpisode, uint64_t u64DurationUs,
                               std::string &strError) {
    if (jsEpisode.is_null()) {
        return true;  // 未提供 episode 记录：写入侧补 null 字段（旧客户端兼容）
    }
    if (!jsEpisode.is_object()) {
        strError = "episode 必须是对象或 null";
        return false;
    }
    static const std::set<std::string> setAllowed = {
        "schema_version", "record", "episode_index", "ontology_version", "instruction",
        "outcome", "failures"};
    for (auto iter = jsEpisode.begin(); iter != jsEpisode.end(); ++iter) {
        if (!setAllowed.contains(iter.key())) {
            strError = "episode 含未知字段: " + iter.key();
            return false;
        }
    }
    if (jsEpisode.contains("record") && !jsEpisode["record"].is_null() &&
        jsEpisode.value("record", std::string()) != kAnnotationRecordEpisode) {
        strError = "episode.record 只能是 episode";
        return false;
    }
    if (jsEpisode.contains("ontology_version") && !jsEpisode["ontology_version"].is_null()) {
        if (!jsEpisode["ontology_version"].is_string() ||
            jsEpisode["ontology_version"].get<std::string>().size() > 64) {
            strError = "ontology_version 必须是 ≤64 字符的字符串";
            return false;
        }
    }
    if (jsEpisode.contains("instruction") && !jsEpisode["instruction"].is_null()) {
        const Json &jsInstruction = jsEpisode["instruction"];
        if (!jsInstruction.is_object()) {
            strError = "instruction 必须是对象或 null";
            return false;
        }
        for (auto iter = jsInstruction.begin(); iter != jsInstruction.end(); ++iter) {
            if (iter.key() != "text" && iter.key() != "lang" && iter.key() != "source") {
                strError = "instruction 含未知字段: " + iter.key();
                return false;
            }
        }
        if (jsInstruction.contains("text") && !jsInstruction["text"].is_null()) {
            if (!jsInstruction["text"].is_string()) {
                strError = "instruction.text 必须是字符串";
                return false;
            }
            const std::string strText = jsInstruction["text"].get<std::string>();
            if (strText.size() > 1024) {
                strError = "instruction.text 超过 1 KiB";
                return false;
            }
            std::string strUtf8Error;
            if (!strText.empty() && !validUtf8(strText, strUtf8Error)) {
                strError = "instruction.text 不是合法 UTF-8";
                return false;
            }
        }
        if (jsInstruction.contains("lang") && !jsInstruction["lang"].is_null()) {
            if (!jsInstruction["lang"].is_string() ||
                jsInstruction["lang"].get<std::string>().size() > 16) {
                strError = "instruction.lang 必须是 ≤16 字符的字符串";
                return false;
            }
        }
        if (jsInstruction.contains("source") && !jsInstruction["source"].is_null()) {
            const std::string strSource = jsInstruction.value("source", std::string());
            if (strSource != "annotator" && strSource != "dataset" &&
                strSource != "station_sidecar") {
                strError = "instruction.source 只能是 annotator/dataset/station_sidecar";
                return false;
            }
        }
    }
    if (jsEpisode.contains("outcome") && !jsEpisode["outcome"].is_null()) {
        const std::string strOutcome = jsEpisode.value("outcome", std::string());
        if (strOutcome != "success" && strOutcome != "partial_success" &&
            strOutcome != "failure" && strOutcome != "ambiguous") {
            strError = "outcome 只能是 success/partial_success/failure/ambiguous 或 null";
            return false;
        }
    }
    if (jsEpisode.contains("failures") && !jsEpisode["failures"].is_null()) {
        const Json &jsFailures = jsEpisode["failures"];
        if (!jsFailures.is_array()) {
            strError = "failures 必须是数组";
            return false;
        }
        if (jsFailures.size() > 16) {
            strError = "failures 超过 16 项";
            return false;
        }
        for (const Json &jsItem : jsFailures) {
            if (!jsItem.is_object()) {
                strError = "failures 每项必须是对象";
                return false;
            }
            for (auto iter = jsItem.begin(); iter != jsItem.end(); ++iter) {
                if (iter.key() != "reason" && iter.key() != "at_us") {
                    strError = "failures 含未知字段: " + iter.key();
                    return false;
                }
            }
            const std::string strReason = jsItem.value("reason", std::string());
            if (strReason.empty() || strReason.size() > 64) {
                strError = "failures[].reason 缺失或过长";
                return false;
            }
            // §6.3：失败原因取固定词表（服务端校验），客户端不得自造取值。
            if (!isAnnotationFailureReason(strReason)) {
                strError = "failures[].reason 不在受控词表: " + strReason;
                return false;
            }
            if (jsItem.contains("at_us") && !jsItem["at_us"].is_null()) {
                uint64_t u64At = 0;
                if (!getUint64Field(jsItem, "at_us", u64At, strError)) {
                    return false;
                }
                if (u64DurationUs > 0 && u64At > u64DurationUs) {
                    strError = "failures[].at_us 超出 episode 时长";
                    return false;
                }
            }
        }
    }
    return true;
}

// 校验 review 记录，失败时写错误文案。
//
// - decision 分两套取值：事件级决策只接受 ADJUST/RELABEL，其余接受
//   ACCEPT/REJECT_DATA/ESCALATE。
// - 服务端字段（review_id、reviewer_id、各摘要等）不接受客户端提交。
// - ADJUST 必须给出 adjust_basis；rule_ids 最多 16 项，每项 1–16 字符。
bool validateAnnotationReview(const Json &jsReview, bool bEventDecision,
                              std::string &strError) {
    if (!jsReview.is_object()) {
        strError = "review 必须是对象";
        return false;
    }
    static const std::set<std::string> setServerFilled = {
        "review_id", "review_seq", "reviewer_id", "annotator_id", "old_annotation_digest",
        "new_annotation_digest", "submission_id", "created_at", "recorded_at"};
    for (const std::string &strKey : setServerFilled) {
        if (jsReview.contains(strKey)) {
            strError = "review 不接受服务端字段: " + strKey;
            return false;
        }
    }
    static const std::set<std::string> setAllowed = {"decision", "rule_ids", "adjust_basis",
                                                     "reason", "qc_ref"};
    for (auto iter = jsReview.begin(); iter != jsReview.end(); ++iter) {
        if (!setAllowed.contains(iter.key())) {
            strError = "review 含未知字段: " + iter.key();
            return false;
        }
    }
    const std::string strDecision = jsReview.value("decision", std::string());
    if (bEventDecision) {
        if (strDecision != "ADJUST" && strDecision != "RELABEL") {
            strError = "review.decision 只能是 ADJUST 或 RELABEL";
            return false;
        }
    } else if (strDecision != "ACCEPT" && strDecision != "REJECT_DATA" &&
               strDecision != "ESCALATE") {
        strError = "review.decision 只能是 ACCEPT/REJECT_DATA/ESCALATE";
        return false;
    }
    if (jsReview.contains("rule_ids") && !jsReview["rule_ids"].is_null()) {
        const Json &jsRules = jsReview["rule_ids"];
        if (!jsRules.is_array()) {
            strError = "review.rule_ids 必须是数组";
            return false;
        }
        if (jsRules.size() > 16) {
            strError = "review.rule_ids 超过 16 项";
            return false;
        }
        for (const Json &jsRule : jsRules) {
            if (!jsRule.is_string() || jsRule.get<std::string>().empty() ||
                jsRule.get<std::string>().size() > 16) {
                strError = "review.rule_ids 取值非法";
                return false;
            }
        }
    }
    const std::string strBasis = jsReview.value("adjust_basis", std::string());
    if (!strBasis.empty() && strBasis != "visual" && strBasis != "evidence" &&
        strBasis != "other") {
        strError = "review.adjust_basis 只能是 visual/evidence/other";
        return false;
    }
    if (strDecision == "ADJUST" && strBasis.empty()) {
        strError = "ADJUST 决策必须给出 adjust_basis";
        return false;
    }
    if (jsReview.contains("reason") && !jsReview["reason"].is_null()) {
        if (!jsReview["reason"].is_string() ||
            jsReview["reason"].get<std::string>().size() > 512) {
            strError = "review.reason 必须是 ≤512 字节的字符串";
            return false;
        }
    }
    if (jsReview.contains("qc_ref") && !jsReview["qc_ref"].is_null()) {
        const Json &jsQc = jsReview["qc_ref"];
        if (!jsQc.is_object()) {
            strError = "review.qc_ref 必须是对象";
            return false;
        }
        for (auto iter = jsQc.begin(); iter != jsQc.end(); ++iter) {
            if (iter.key() != "package_id" && iter.key() != "version" &&
                iter.key() != "annotation_digest" && iter.key() != "qc_rule_version") {
                strError = "qc_ref 含未知字段: " + iter.key();
                return false;
            }
        }
        const std::string strDigest = jsQc.value("annotation_digest", std::string());
        if (!strDigest.empty() && strDigest.size() != 64) {
            strError = "qc_ref.annotation_digest 必须是 64 位十六进制";
            return false;
        }
    }
    return true;
}

// 校验事件数组，失败时写错误文案。
//
// - 字段、attrs 键与 kind 走白名单；schema_version 必须落在支持区间。
// - event_id 在同一 episode 内唯一，且不含控制字符。
// - interval 要求 start_us < end_us，point 要求两者相等；end_us 不得超出 episode 时长。
bool validateAnnotationEvents(const Json &jsEvents, uint64_t u64DurationUs, int nMaxEvents,
                              size_t nMaxNoteBytes, std::string &strError) {
    if (!jsEvents.is_array()) {
        strError = "events 必须是数组";
        return false;
    }
    if (jsEvents.size() > static_cast<size_t>(nMaxEvents)) {
        strError = "事件数量超过上限 " + std::to_string(nMaxEvents);
        return false;
    }
    std::set<std::string> setEventIds;
    for (const Json &jsEvent : jsEvents) {
        if (!jsEvent.is_object()) {
            strError = "事件必须是对象";
            return false;
        }
        for (auto iter = jsEvent.begin(); iter != jsEvent.end(); ++iter) {
            if (!isAllowedEventKey(iter.key())) {
                strError = "事件含未知字段: " + iter.key();
                return false;
            }
        }
        if (jsEvent.contains("record") && !jsEvent["record"].is_null() &&
            jsEvent.value("record", std::string()) != kAnnotationRecordEvent) {
            strError = "事件的 record 只能是 event";
            return false;
        }
        if (jsEvent.contains("schema_version") && !jsEvent["schema_version"].is_null()) {
            if (!jsEvent["schema_version"].is_number_integer()) {
                strError = "schema_version 必须是整数";
                return false;
            }
            const int nSchema = jsEvent.value("schema_version", 0);
            if (nSchema < kAnnotationJsonlSchemaVersionV1 ||
                nSchema > kAnnotationJsonlSchemaVersion) {
                strError = "schema_version 超出支持范围";
                return false;
            }
        }
        if (jsEvent.contains("attrs") && !jsEvent["attrs"].is_null()) {
            const Json &jsAttrs = jsEvent["attrs"];
            if (!jsAttrs.is_object()) {
                strError = "attrs 必须是对象或 null";
                return false;
            }
            for (auto iter = jsAttrs.begin(); iter != jsAttrs.end(); ++iter) {
                if (iter.key() != kAnnotationAttrArm &&
                    iter.key() != kAnnotationAttrObjectId) {
                    strError = "attrs 含未知键: " + iter.key();
                    return false;
                }
            }
            if (jsAttrs.contains(kAnnotationAttrArm) && !jsAttrs[kAnnotationAttrArm].is_null()) {
                const std::string strArm = jsAttrs.value(kAnnotationAttrArm, std::string());
                if (strArm != "left" && strArm != "right" && strArm != "both") {
                    strError = "attrs.arm 只能是 left/right/both";
                    return false;
                }
            }
            if (jsAttrs.contains(kAnnotationAttrObjectId) &&
                !jsAttrs[kAnnotationAttrObjectId].is_null()) {
                if (!jsAttrs[kAnnotationAttrObjectId].is_string() ||
                    !isAnnotationObjectId(jsAttrs[kAnnotationAttrObjectId].get<std::string>())) {
                    strError = "attrs.object_id 必须是 ≤64 字符的 [A-Za-z0-9_.:-] 串";
                    return false;
                }
            }
        }
        const std::string strEventId = jsEvent.contains("event_id") && jsEvent["event_id"].is_string()
                                           ? jsEvent["event_id"].get<std::string>()
                                           : std::string();
        if (strEventId.empty() || strEventId.size() > 64) {
            strError = "event_id 缺失或过长";
            return false;
        }
        for (char cChar : strEventId) {
            if (static_cast<unsigned char>(cChar) < 0x20) {
                strError = "event_id 含控制字符";
                return false;
            }
        }
        if (!setEventIds.insert(strEventId).second) {
            strError = "event_id 在同一 episode 内必须唯一";
            return false;
        }
        const std::string strKind =
            jsEvent.contains("kind") && jsEvent["kind"].is_string()
                ? jsEvent["kind"].get<std::string>()
                : std::string();
        if (strKind != kAnnotationKindInterval && strKind != kAnnotationKindPoint) {
            strError = "kind 只能是 interval 或 point";
            return false;
        }
        // label_id 可选：缺省/空串表示该事件的 clip 标签尚未提升为项目标签，
        // 由 note 承载标签文本。显式给出时必须仍是 32 位小写十六进制。
        std::string strLabelId;
        if (jsEvent.contains("label_id") && !jsEvent["label_id"].is_null()) {
            if (!jsEvent["label_id"].is_string()) {
                strError = "label_id 必须是 32 位十六进制";
                return false;
            }
            strLabelId = jsEvent["label_id"].get<std::string>();
            if (!strLabelId.empty() && !isHexId(strLabelId, 32)) {
                strError = "label_id 必须是 32 位十六进制";
                return false;
            }
        }
        uint64_t u64Start = 0;
        uint64_t u64End = 0;
        if (!getUint64Field(jsEvent, "start_us", u64Start, strError) ||
            !getUint64Field(jsEvent, "end_us", u64End, strError)) {
            return false;
        }
        if (strKind == kAnnotationKindInterval) {
            if (u64Start >= u64End) {
                strError = "区间事件要求 start_us < end_us";
                return false;
            }
        } else if (u64Start != u64End) {
            strError = "瞬时事件要求 start_us == end_us";
            return false;
        }
        if (u64DurationUs > 0 && u64End > u64DurationUs) {
            strError = "事件时间超出 episode 时长";
            return false;
        }
        if (jsEvent.contains("note") && !jsEvent["note"].is_null()) {
            if (!jsEvent["note"].is_string()) {
                strError = "note 必须是字符串";
                return false;
            }
            const std::string strNote = jsEvent["note"].get<std::string>();
            if (strNote.size() > nMaxNoteBytes) {
                strError = "note 超过长度上限";
                return false;
            }
            std::string strUtf8Error;
            if (!validUtf8(strNote, strUtf8Error)) {
                strError = "note 不是合法 UTF-8";
                return false;
            }
        }
    }
    return true;
}

// 把 episode 与事件序列化为 JSONL 文本，失败时写错误文案。
//
// - 事件按 (start_us, end_us, event_id) 排序，输出与输入顺序无关。
// - label_name 由调用方给的标签表补齐；引用不存在的标签即失败。
bool serializeAnnotationJsonl(uint64_t u64EpisodeIndex, const Json &jsEpisode,
                              const Json &jsEvents,
                              const std::map<std::string, std::string> &mapLabelNames,
                              std::string &strOut, std::string &strError) {
    struct SortKey {
        uint64_t m_u64Start = 0;
        uint64_t m_u64End = 0;
        std::string m_strEventId;
        const Json *m_pEvent = nullptr;
    };
    std::vector<SortKey> vSorted;
    vSorted.reserve(jsEvents.size());
    for (const Json &jsEvent : jsEvents) {
        SortKey key;
        key.m_u64Start = jsEvent.value("start_us", 0ULL);
        key.m_u64End = jsEvent.value("end_us", 0ULL);
        key.m_strEventId = jsEvent.value("event_id", std::string());
        key.m_pEvent = &jsEvent;
        vSorted.push_back(key);
    }
    std::sort(vSorted.begin(), vSorted.end(),
              [](const SortKey &left, const SortKey &right) {
                  if (left.m_u64Start != right.m_u64Start) {
                      return left.m_u64Start < right.m_u64Start;
                  }
                  if (left.m_u64End != right.m_u64End) {
                      return left.m_u64End < right.m_u64End;
                  }
                  return left.m_strEventId < right.m_strEventId;
              });
    strOut.clear();
    // 首行恒为 episode 记录（§11.1），空事件集也写，因此不存在零字节的已提交标注。
    //
    // - 缺省字段写成显式 null：instruction 为 null 表示沿用 LeRobot task 文本。
    // - outcome 为 null 表示待补齐，QC 按 R18 处理。
    Json jsEpisodeLine = {{"schema_version", kAnnotationJsonlSchemaVersion},
                          {"record", kAnnotationRecordEpisode},
                          {"episode_index", u64EpisodeIndex}};
    if (jsEpisode.is_object()) {
        for (const char *szKey : {"ontology_version", "instruction", "outcome"}) {
            if (jsEpisode.contains(szKey) && !jsEpisode[szKey].is_null()) {
                jsEpisodeLine[szKey] = jsEpisode[szKey];
            }
        }
        if (jsEpisode.contains("failures") && jsEpisode["failures"].is_array() &&
            !jsEpisode["failures"].empty()) {
            jsEpisodeLine["failures"] = jsEpisode["failures"];
        }
    }
    if (!jsEpisodeLine.contains("instruction")) {
        jsEpisodeLine["instruction"] = nullptr;
    }
    if (!jsEpisodeLine.contains("outcome")) {
        jsEpisodeLine["outcome"] = nullptr;
    }
    strOut += dumpJson(jsEpisodeLine);
    strOut += '\n';

    for (const SortKey &key : vSorted) {
        const Json &jsEvent = *key.m_pEvent;
        const std::string strLabelId = jsEvent.value("label_id", std::string());
        const auto iterName = mapLabelNames.find(strLabelId);
        if (iterName == mapLabelNames.end()) {
            strError = "事件引用了不存在的标签: " + strLabelId;
            return false;
        }
        Json jsLine = {{"schema_version", kAnnotationJsonlSchemaVersion},
                       {"record", kAnnotationRecordEvent},
                       {"episode_index", u64EpisodeIndex},
                       {"event_id", key.m_strEventId},
                       {"kind", jsEvent.value("kind", std::string())},
                       {"label_id", strLabelId},
                       {"label_name", iterName->second},
                       {"start_us", key.m_u64Start},
                       {"end_us", key.m_u64End},
                       {"note", jsEvent.contains("note") && !jsEvent["note"].is_null()
                                    ? jsEvent["note"].get<std::string>()
                                    : std::string()}};
        // attrs 原样保留（白名单已在校验阶段保证）；缺省不写，避免制造空对象。
        if (jsEvent.contains("attrs") && jsEvent["attrs"].is_object() &&
            !jsEvent["attrs"].empty()) {
            jsLine["attrs"] = jsEvent["attrs"];
        }
        strOut += dumpJson(jsLine);
        strOut += '\n';
    }
    return true;
}

// 解析已发布的 JSONL 文本，内容损坏即抛 internal。
//
// - 每行必须是 JSON 对象，先校验字段类型再取值，空行跳过。
// - 首行是 episode 记录时读入 episode 字段，否则按 v1 兼容处理。
AnnotationJsonlDoc parseAnnotationJsonl(const std::string &strJsonl) {
    AnnotationJsonlDoc doc;
    bool bFirstLine = true;
    size_t nStart = 0;
    while (nStart < strJsonl.size()) {
        const size_t nEnd = strJsonl.find('\n', nStart);
        const std::string strLine =
            strJsonl.substr(nStart, nEnd == std::string::npos ? std::string::npos : nEnd - nStart);
        nStart = nEnd == std::string::npos ? strJsonl.size() : nEnd + 1;
        if (asciiTrim(strLine).empty()) {
            continue;
        }
        Json jsLine;
        try {
            jsLine = parseJsonStrict(strLine, "已发布标注 JSONL");
            if (!jsLine.is_object()) {
                throw err::invalidRequest("每行必须是 JSON 对象");
            }
            for (const char *szKey : {"record", "event_id", "kind", "label_id", "label_name", "note"}) {
                if (jsLine.contains(szKey) && !jsLine[szKey].is_string()) {
                    throw err::invalidRequest(std::string(szKey) + " 必须是字符串");
                }
            }
            for (const char *szKey : {"start_us", "end_us", "schema_version"}) {
                if (!jsLine.contains(szKey)) {
                    continue;
                }
                const uint64_t u64Value = requireUint64(jsLine, szKey, "标注 JSONL");
                if (std::string_view(szKey) == "schema_version" &&
                    u64Value > static_cast<uint64_t>(std::numeric_limits<int>::max())) {
                    throw err::invalidRequest("schema_version 超出范围");
                }
            }
        } catch (const Error &errorLine) {
            throw err::internal(std::string("标注 JSONL 损坏: ") + errorLine.what());
        } catch (const Json::exception &errorLine) {
            throw err::internal(std::string("标注 JSONL 损坏: ") + errorLine.what());
        }
        if (bFirstLine &&
            jsLine.value("record", std::string()) == kAnnotationRecordEpisode) {
            // v2 首行：episode 记录（不写回，只读出）。
            bFirstLine = false;
            doc.m_bHasEpisodeRecord = true;
            doc.m_nSchemaVersion = jsLine.value("schema_version", kAnnotationJsonlSchemaVersion);
            doc.m_jsEpisode = Json{
                {"ontology_version", jsLine.contains("ontology_version")
                                         ? jsLine["ontology_version"] : Json(nullptr)},
                {"instruction", jsLine.contains("instruction") ? jsLine["instruction"]
                                                               : Json(nullptr)},
                {"outcome", jsLine.contains("outcome") ? jsLine["outcome"] : Json(nullptr)},
                {"failures", jsLine.contains("failures") ? jsLine["failures"] : Json(nullptr)}};
            continue;
        }
        bFirstLine = false;
        Json jsEvent = {{"record", kAnnotationRecordEvent},
                        {"event_id", jsLine.value("event_id", std::string())},
                        {"kind", jsLine.value("kind", std::string())},
                        {"label_id", jsLine.value("label_id", std::string())},
                        {"label_name", jsLine.value("label_name", std::string())},
                        {"start_us", jsLine.value("start_us", 0ULL)},
                        {"end_us", jsLine.value("end_us", 0ULL)},
                        {"note", jsLine.value("note", std::string())},
                        {"attrs", jsLine.contains("attrs") ? jsLine["attrs"] : Json(nullptr)}};
        doc.m_jsEvents.push_back(jsEvent);
    }
    if (!doc.m_bHasEpisodeRecord) {
        // v1 上转换（§11.1/§4.3）：事件照旧，episode 各字段为 null，不写回旧版本。
        doc.m_nSchemaVersion = kAnnotationJsonlSchemaVersionV1;
        doc.m_jsEpisode = emptyAnnotationEpisodeFields();
    }
    return doc;
}

// 校验标签数组，失败时写错误文案。
//
// - 名称 1–64 个字符，颜色固定 #RRGGBB；重名按 casefoldName 折叠后比较。
// - label_id 若给出必须是 32 位小写十六进制且不重复；active 必须是布尔。
bool validateAnnotationLabels(const Json &jsLabels, int nMaxLabels, std::string &strError) {
    if (!jsLabels.is_array()) {
        strError = "labels 必须是数组";
        return false;
    }
    if (jsLabels.size() > static_cast<size_t>(nMaxLabels)) {
        strError = "标签数量超过上限 " + std::to_string(nMaxLabels);
        return false;
    }
    std::set<std::string> setNames;
    std::set<std::string> setIds;
    for (const Json &jsLabel : jsLabels) {
        if (!jsLabel.is_object()) {
            strError = "标签必须是对象";
            return false;
        }
        const std::string strName =
            jsLabel.contains("name") && jsLabel["name"].is_string()
                ? jsLabel["name"].get<std::string>()
                : std::string();
        if (strName.empty() || utf8ScalarCount(strName) > 64) {
            strError = "标签名必须为 1–64 个字符";
            return false;
        }
        const std::string strColor =
            jsLabel.contains("color") && jsLabel["color"].is_string()
                ? jsLabel["color"].get<std::string>()
                : std::string();
        if (!isHexColor(strColor)) {
            strError = "标签颜色必须是 #RRGGBB";
            return false;
        }
        if (!setNames.insert(casefoldName(strName)).second) {
            strError = "同一项目内标签名不能重复（按大小写折叠比较）";
            return false;
        }
        if (jsLabel.contains("label_id") && !jsLabel["label_id"].is_null() &&
            !(jsLabel["label_id"].is_string() && jsLabel["label_id"].get<std::string>().empty())) {
            if (!jsLabel["label_id"].is_string() || !isHexId(jsLabel["label_id"].get<std::string>(), 32)) {
                strError = "label_id 必须是 32 位十六进制";
                return false;
            }
            if (!setIds.insert(jsLabel["label_id"].get<std::string>()).second) {
                strError = "label_id 不能重复";
                return false;
            }
        }
        if (jsLabel.contains("active") && !jsLabel["active"].is_boolean()) {
            strError = "active 必须是布尔";
            return false;
        }
    }
    return true;
}

// 校验 Manifest entries 的 role/path/blob_id 三个字段齐备且均为字符串。
bool validateAnnotationManifestEntries(const Json &jsEntries, std::string &strError) {
    if (!jsEntries.is_array()) {
        strError = "Manifest entries 必须是数组";
        return false;
    }
    for (std::size_t nIndex = 0; nIndex < jsEntries.size(); ++nIndex) {
        const Json &jsEntry = jsEntries[nIndex];
        if (!jsEntry.is_object()) {
            strError = "Manifest entries[" + std::to_string(nIndex) + "] 必须是对象";
            return false;
        }
        for (const char *szKey : {"role", "path", "blob_id"}) {
            if (!jsEntry.contains(szKey) || !jsEntry[szKey].is_string()) {
                strError = "Manifest entries[" + std::to_string(nIndex) + "]." + szKey +
                           " 必须是字符串";
                return false;
            }
        }
    }
    strError.clear();
    return true;
}

// 识别 LeRobot v3 数据集根，失败时给出原因。
//
// - 根是 raw 条目中 meta/info.json 之前的部分，必须唯一。
// - 所有 raw 条目必须位于该根下，且至少各有一条 episodes parquet、data parquet
//   与视频 mp4。
bool detectLeRobotV3DatasetRoot(const Json &jsEntries, std::string &strRoot,
                                std::string &strReason) {
    strRoot.clear();
    if (!validateAnnotationManifestEntries(jsEntries, strReason)) {
        return false;
    }
    // 1) 找唯一的数据集根：raw 条目中以 meta/info.json 结尾者。
    std::string strCandidateRoot;
    int nRootCount = 0;
    const std::string strInfoSuffix = "meta/info.json";
    for (const Json &jsEntry : jsEntries) {
        if (jsEntry.value("role", std::string()) != "raw") {
            continue;
        }
        const std::string strPath = jsEntry.value("path", std::string());
        if (strPath.size() >= strInfoSuffix.size() &&
            strPath.compare(strPath.size() - strInfoSuffix.size(), strInfoSuffix.size(),
                            strInfoSuffix) == 0) {
            const std::string strDetectedRoot =
                strPath.substr(0, strPath.size() - strInfoSuffix.size());
            if (strDetectedRoot.empty() || strDetectedRoot.ends_with('/')) {
                if (nRootCount == 0 || strDetectedRoot == strCandidateRoot) {
                    strCandidateRoot = strDetectedRoot;
                }
                ++nRootCount;
            }
        }
    }
    if (nRootCount == 0) {
        strReason = "未找到 meta/info.json（可能不是 LeRobot v3 数据集）";
        return false;
    }
    if (nRootCount > 1) {
        strReason = "存在多个数据集根";
        return false;
    }
    // 2) 全部 raw 条目必须位于同一根下，并满足必需 pattern。
    bool bHasEpisodesParquet = false;
    bool bHasDataParquet = false;
    bool bHasVideo = false;
    for (const Json &jsEntry : jsEntries) {
        if (jsEntry.value("role", std::string()) != "raw") {
            continue;
        }
        const std::string strPath = jsEntry.value("path", std::string());
        if (!strPath.starts_with(strCandidateRoot)) {
            strReason = "raw 条目跨越多个数据集根";
            return false;
        }
        const std::string strRel = strPath.substr(strCandidateRoot.size());
        if (matchesChunkFile(strRel, "meta/episodes/", ".parquet")) {
            bHasEpisodesParquet = true;
        } else if (matchesChunkFile(strRel, "data/", ".parquet")) {
            bHasDataParquet = true;
        } else if (strRel.starts_with("videos/")) {
            const size_t nSlash = strRel.find('/', std::string("videos/").size());
            if (nSlash == std::string::npos) {
                strReason = "videos 路径缺少相机键";
                return false;
            }
            const std::string strCamera = strRel.substr(std::string("videos/").size(),
                                                        nSlash - std::string("videos/").size());
            if (!isValidCameraKey(strCamera)) {
                strReason = "非法相机键: " + strCamera;
                return false;
            }
            if (matchesChunkFile(strRel.substr(nSlash + 1), "", ".mp4")) {
                bHasVideo = true;
            }
        }
    }
    if (!bHasEpisodesParquet || !bHasDataParquet || !bHasVideo) {
        strReason = "缺少必需的 episodes/data parquet 或 videos mp4 条目";
        return false;
    }
    strRoot = strCandidateRoot;
    return true;
}

// 对 raw 条目的 path 到 blob_id 映射取规范 JSON 的 SHA-256。
//
// - 映射先规范化成对象，条目顺序不影响摘要。
std::string rawMappingDigest(const Json &jsEntries) {
    std::string strError;
    if (!validateAnnotationManifestEntries(jsEntries, strError)) {
        throw err::invalidManifest(strError);
    }
    Json jsRaw = Json::object();
    if (jsEntries.is_array()) {
        for (const Json &jsEntry : jsEntries) {
            if (jsEntry.value("role", std::string()) == "raw") {
                jsRaw[jsEntry.value("path", std::string())] =
                    jsEntry.value("blob_id", std::string());
            }
        }
    }
    return sha256Hex(canonicalJson(jsRaw));
}

// 计算删除 v2 路径与旧 v1 路径后应保留的条目数。
//
// - 先整体校验 path 字段再计数；命中次数钳在条目总数内，防止重复路径把结果下溢。
std::size_t annotationRequiredEntryCount(const Json &jsEntries, const std::string &strPathV2,
                                         const std::string &strLegacyV1) {
    if (!jsEntries.is_array()) {
        throw err::invalidManifest("Manifest entries 必须是数组");
    }
    for (const Json &jsEntry : jsEntries) {
        if (!jsEntry.is_object() || !jsEntry.contains("path") || !jsEntry["path"].is_string()) {
            throw err::invalidManifest("Manifest entry.path 必须是字符串");
        }
    }
    const std::size_t nCurrent = jsEntries.size();
    std::size_t nRemoved = 0;
    if (jsEntries.is_array()) {
        for (const Json &jsEntry : jsEntries) {
            const std::string strPath = jsEntry.value("path", std::string());
            if (strPath == strPathV2) {
                ++nRemoved;
            } else if (!strLegacyV1.empty() && strPath == strLegacyV1) {
                ++nRemoved;
            }
        }
    }
    if (nRemoved > nCurrent) {
        nRemoved = nCurrent;  // 防御：路径重复出现时不得下溢
    }
    return nCurrent + 1U - nRemoved;
}

}  // namespace sp
