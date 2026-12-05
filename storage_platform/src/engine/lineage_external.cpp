/**
 * @file lineage_external.cpp
 * @brief 外部记录解析器（实现见 docs/data-lineage-design.md §10.2）。
 *
 * 约束：
 *   - 纯函数：只读已解析 JSON，不访问文件、网络或状态机。
 *   - 关系方向、scope 与角色由 lineage::validateRelationAssertion 按编译期注册表裁决，
 *     解析器只按 §10.3/§17.3 选择端点，不自行放宽注册表。
 *   - 解析器生成的 gap 原因统一为 REFERENCE_MISSING；字段名带 items[i] 前缀便于定位，
 *     payload 自带 gap 保留原原因。
 *   - links 按 (type, from, to, scope, roles)、gaps 按 (field, reason) 排序去重，
 *     同一输入的投影结果逐字节一致。
 */

#include "engine/lineage_external.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

#include "common/pathcheck.h"
#include "common/timeutil.h"
#include "engine/lineage.h"

namespace sp::engine::lineage {
namespace {

constexpr int64_t kMaxSafeInteger = 9007199254740991LL;
constexpr int64_t kPayloadSchemaVersion = 1;
constexpr size_t kMaxLinksPerRecord = kMaxLinksPerFact;
constexpr size_t kMaxGapsPerRecord = kMaxGapsPerFact;
constexpr size_t kMaxItemsPerArray = 10000;
constexpr size_t kMaxSnapshotMembers = 10000;
constexpr size_t kMaxFieldBytes = 256;
constexpr size_t kMaxReasonBytes = 512;
constexpr size_t kMaxPathBytes = 1024;
constexpr size_t kMaxPointerBytes = 2048;
constexpr size_t kMaxPhaseBytes = 64;
constexpr size_t kMaxProgramVersionBytes = 128;
constexpr size_t kMaxProducerComponentBytes = 256;
constexpr size_t kMaxProducerVersionBytes = 128;

constexpr char kCodeInvalidPayload[] = "INVALID_PAYLOAD";
constexpr char kCodeUnsupportedParser[] = "UNSUPPORTED_PARSER";
// 解析器生成的缺口原因：引用或证据尚未到达，与 item_reason 固定值一致。
constexpr char kGapReferenceMissing[] = "REFERENCE_MISSING";

/** @brief 字段存在性：Schema 中可空字段必须出现，扩展字段可以缺失。 */
enum class Presence { kRequired, kOptional };

using PayloadParser = bool (*)(const Json &jsPayload, const Json &jsIndexRecord,
                               const ParseContext &ctx, ParsedRecord &out, std::string &strError);

// ---------------------------------------------------------------------------
// 基础读取与校验
// ---------------------------------------------------------------------------

std::string stringOrEmpty(const Json &jsObject, const char *szField) {
    const auto iter = jsObject.find(szField);
    if (iter == jsObject.end() || !iter->is_string()) {
        return {};
    }
    return iter->get<std::string>();
}

bool isLowerHex(const std::string &strValue, size_t nLength) {
    if (strValue.size() != nLength) {
        return false;
    }
    for (const char cChar : strValue) {
        const bool bDigit = cChar >= '0' && cChar <= '9';
        const bool bLower = cChar >= 'a' && cChar <= 'f';
        if (!bDigit && !bLower) {
            return false;
        }
    }
    return true;
}

bool readInteger(const Json &jsValue, int64_t i64Min, int64_t i64Max, int64_t &i64Out) {
    if (jsValue.is_number_unsigned()) {
        const uint64_t u64Value = jsValue.get<uint64_t>();
        if (u64Value > static_cast<uint64_t>(kMaxSafeInteger)) {
            return false;
        }
        const int64_t i64Value = static_cast<int64_t>(u64Value);
        if (i64Value < i64Min || i64Value > i64Max) {
            return false;
        }
        i64Out = i64Value;
        return true;
    }
    if (jsValue.is_number_integer()) {
        const int64_t i64Value = jsValue.get<int64_t>();
        if (i64Value < i64Min || i64Value > i64Max) {
            return false;
        }
        i64Out = i64Value;
        return true;
    }
    return false;
}

int64_t integerOrZero(const Json &jsObject, const char *szField) {
    const auto iter = jsObject.find(szField);
    if (iter == jsObject.end()) {
        return 0;
    }
    int64_t i64Value = 0;
    if (!readInteger(*iter, -kMaxSafeInteger, kMaxSafeInteger, i64Value)) {
        return 0;
    }
    return i64Value;
}

bool checkExactFields(const Json &jsObject, const std::vector<std::string> &vAllowed,
                      const std::vector<std::string> &vRequired, const std::string &strWhat,
                      std::string &strError) {
    if (!jsObject.is_object()) {
        strError = strWhat + " 必须是对象";
        return false;
    }
    for (auto iter = jsObject.begin(); iter != jsObject.end(); ++iter) {
        if (std::find(vAllowed.begin(), vAllowed.end(), iter.key()) == vAllowed.end()) {
            strError = strWhat + " 含未知字段：" + iter.key();
            return false;
        }
    }
    for (const std::string &strField : vRequired) {
        if (jsObject.find(strField) == jsObject.end()) {
            strError = strWhat + " 缺少字段：" + strField;
            return false;
        }
    }
    return true;
}

bool readStringField(const Json &jsObject, const char *szField, size_t nMinBytes, size_t nMaxBytes,
                     const std::string &strWhat, std::string &strOut, std::string &strError) {
    const auto iter = jsObject.find(szField);
    if (iter == jsObject.end() || !iter->is_string()) {
        strError = strWhat + "." + szField + " 必须是字符串";
        return false;
    }
    const std::string strValue = iter->get<std::string>();
    if (strValue.size() < nMinBytes || strValue.size() > nMaxBytes) {
        strError = strWhat + "." + szField + " 长度越界";
        return false;
    }
    if (!isValidUtf8(strValue)) {
        strError = strWhat + "." + szField + " 不是合法 UTF-8";
        return false;
    }
    strOut = strValue;
    return true;
}

bool readBusinessId(const Json &jsObject, const char *szField, const std::string &strWhat,
                    std::string &strOut, std::string &strError) {
    return readStringField(jsObject, szField, 1, kMaxBusinessIdBytes, strWhat, strOut, strError);
}

bool readSha256(const Json &jsObject, const char *szField, const std::string &strWhat,
                std::string &strOut, std::string &strError) {
    if (!readStringField(jsObject, szField, 64, 64, strWhat, strOut, strError)) {
        return false;
    }
    if (!isLowerHex(strOut, 64)) {
        strError = strWhat + "." + szField + " 必须是 64 位小写十六进制摘要";
        return false;
    }
    return true;
}

bool readEnumField(const Json &jsObject, const char *szField,
                   std::initializer_list<const char *> allowed, const std::string &strWhat,
                   std::string &strOut, std::string &strError) {
    const auto iter = jsObject.find(szField);
    if (iter == jsObject.end() || !iter->is_string()) {
        strError = strWhat + "." + szField + " 必须是字符串";
        return false;
    }
    const std::string strValue = iter->get<std::string>();
    for (const char *szAllowed : allowed) {
        if (strValue == szAllowed) {
            strOut = strValue;
            return true;
        }
    }
    strError = strWhat + "." + szField + " 取值非法：" + strValue;
    return false;
}

bool readTimeField(const Json &jsObject, const char *szField, const std::string &strWhat,
                   std::string &strOut, std::string &strError) {
    if (!readStringField(jsObject, szField, 1, kMaxFieldBytes, strWhat, strOut, strError)) {
        return false;
    }
    if (!parseRfc3339(strOut).has_value()) {
        strError = strWhat + "." + szField + " 不是合法 RFC 3339 时间";
        return false;
    }
    return true;
}

bool sameInstant(const std::string &strLeft, const std::string &strRight) {
    const auto optLeft = parseRfc3339(strLeft);
    const auto optRight = parseRfc3339(strRight);
    return optLeft.has_value() && optRight.has_value() && *optLeft == *optRight;
}

bool validateRelativePath(const std::string &strPath, const std::string &strWhat,
                          std::string &strError) {
    if (strPath.empty() || strPath.size() > kMaxPathBytes || strPath.front() == '/' ||
        !isValidUtf8(strPath)) {
        strError = strWhat + " 不是合法相对路径";
        return false;
    }
    size_t nStart = 0;
    while (nStart <= strPath.size()) {
        const size_t nSlash = strPath.find('/', nStart);
        const size_t nLength = nSlash == std::string::npos ? std::string::npos : nSlash - nStart;
        const std::string strSegment = strPath.substr(nStart, nLength);
        if (strSegment.empty() || strSegment == "." || strSegment == "..") {
            strError = strWhat + " 含空段或点段";
            return false;
        }
        for (const char cChar : strSegment) {
            const unsigned char uChar = static_cast<unsigned char>(cChar);
            if (uChar < 0x20 || uChar == 0x7f || cChar == '\\' || cChar == ':') {
                strError = strWhat + " 含非法字符";
                return false;
            }
        }
        if (nSlash == std::string::npos) {
            break;
        }
        nStart = nSlash + 1;
    }
    return true;
}

bool validateLocator(const Json &jsLocator, const std::string &strWhat, std::string &strError) {
    if (!checkExactFields(jsLocator, {"kind", "value"}, {"kind", "value"}, strWhat, strError)) {
        return false;
    }
    const std::string strKind = stringOrEmpty(jsLocator, "kind");
    if (strKind == "json_pointer") {
        std::string strPointer;
        if (!readStringField(jsLocator, "value", 0, kMaxPointerBytes, strWhat, strPointer,
                             strError)) {
            return false;
        }
        if (!strPointer.empty() && strPointer.front() != '/') {
            strError = strWhat + ".value 必须以 / 开头或为空";
            return false;
        }
        for (size_t n = 0; n < strPointer.size(); ++n) {
            if (strPointer[n] == '~' && (n + 1 >= strPointer.size() ||
                                         (strPointer[n + 1] != '0' && strPointer[n + 1] != '1'))) {
                strError = strWhat + ".value 的 ~ 转义非法";
                return false;
            }
        }
        return true;
    }
    if (strKind == "jsonl_line") {
        int64_t i64Line = 0;
        const auto iter = jsLocator.find("value");
        if (iter == jsLocator.end() || !readInteger(*iter, 1, kMaxSafeInteger, i64Line)) {
            strError = strWhat + ".value 必须是大于 0 的整数";
            return false;
        }
        return true;
    }
    strError = strWhat + ".kind 未知：" + strKind;
    return false;
}

bool validateFileRef(const Json &jsFileRef, const std::string &strWhat, std::string &strError) {
    if (!checkExactFields(jsFileRef, {"file", "sha256"}, {"file", "sha256"}, strWhat, strError)) {
        return false;
    }
    std::string strPath;
    if (!readStringField(jsFileRef, "file", 1, kMaxPathBytes, strWhat, strPath, strError)) {
        return false;
    }
    if (!validateRelativePath(strPath, strWhat + ".file", strError)) {
        return false;
    }
    std::string strSha;
    return readSha256(jsFileRef, "sha256", strWhat, strSha, strError);
}

bool requireEntityRef(const Json &jsRef, const std::string &strWhat, std::string &strError) {
    std::string strRefError;
    if (!validateEntityRef(jsRef, strRefError)) {
        strError = strWhat + " 不是严格 entity_ref：" + strRefError;
        return false;
    }
    return true;
}

bool requireEntityKind(const Json &jsRef, const char *szKind, const std::string &strWhat,
                       std::string &strError) {
    if (stringOrEmpty(jsRef, "kind") != szKind) {
        strError = strWhat + " 的 kind 必须是 " + szKind;
        return false;
    }
    return true;
}

bool requireCheckpointRef(const Json &jsRef, const std::string &strWhat, std::string &strError) {
    if (!requireEntityRef(jsRef, strWhat, strError)) {
        return false;
    }
    return requireEntityKind(jsRef, "checkpoint", strWhat, strError);
}

// ---------------------------------------------------------------------------
// 可空/可选字段读取：kRequired 表示键必须出现（值可为 null）
// ---------------------------------------------------------------------------

bool readIntegerPresence(const Json &jsObject, const char *szField, int64_t i64Min, int64_t i64Max,
                         Presence ePresence, const std::string &strWhat, bool &bPresent,
                         int64_t &i64Out, std::string &strError) {
    bPresent = false;
    i64Out = 0;
    const auto iter = jsObject.find(szField);
    if (iter == jsObject.end()) {
        if (ePresence == Presence::kRequired) {
            strError = strWhat + " 缺少必填字段 " + szField;
            return false;
        }
        return true;
    }
    if (iter->is_null()) {
        return true;
    }
    if (!readInteger(*iter, i64Min, i64Max, i64Out)) {
        strError = strWhat + "." + szField + " 不是范围内的整数";
        return false;
    }
    bPresent = true;
    return true;
}

bool readShaPresence(const Json &jsObject, const char *szField, Presence ePresence,
                     const std::string &strWhat, bool &bPresent, std::string &strOut,
                     std::string &strError) {
    bPresent = false;
    strOut.clear();
    const auto iter = jsObject.find(szField);
    if (iter == jsObject.end()) {
        if (ePresence == Presence::kRequired) {
            strError = strWhat + " 缺少必填字段 " + szField;
            return false;
        }
        return true;
    }
    if (iter->is_null()) {
        return true;
    }
    if (!readSha256(jsObject, szField, strWhat, strOut, strError)) {
        return false;
    }
    bPresent = true;
    return true;
}

bool readStringPresence(const Json &jsObject, const char *szField, size_t nMaxBytes,
                        Presence ePresence, const std::string &strWhat, bool &bPresent,
                        std::string &strOut, std::string &strError) {
    bPresent = false;
    strOut.clear();
    const auto iter = jsObject.find(szField);
    if (iter == jsObject.end()) {
        if (ePresence == Presence::kRequired) {
            strError = strWhat + " 缺少必填字段 " + szField;
            return false;
        }
        return true;
    }
    if (iter->is_null()) {
        return true;
    }
    if (!readStringField(jsObject, szField, 1, nMaxBytes, strWhat, strOut, strError)) {
        return false;
    }
    bPresent = true;
    return true;
}

bool readTimePresence(const Json &jsObject, const char *szField, Presence ePresence,
                      const std::string &strWhat, bool &bPresent, std::string &strOut,
                      std::string &strError) {
    bPresent = false;
    strOut.clear();
    const auto iter = jsObject.find(szField);
    if (iter == jsObject.end()) {
        if (ePresence == Presence::kRequired) {
            strError = strWhat + " 缺少必填字段 " + szField;
            return false;
        }
        return true;
    }
    if (iter->is_null()) {
        return true;
    }
    if (!readTimeField(jsObject, szField, strWhat, strOut, strError)) {
        return false;
    }
    bPresent = true;
    return true;
}

// ---------------------------------------------------------------------------
// 实体引用构造
// ---------------------------------------------------------------------------

Json namedRef(const char *szKind, const std::string &strId) {
    return Json{{"kind", szKind}, {"id", strId}};
}

Json namedRef(const char *szKind, const std::string &strId, const std::string &strDigest) {
    Json jsRef = namedRef(szKind, strId);
    if (!strDigest.empty()) {
        jsRef["digest"] = strDigest;
    }
    return jsRef;
}

Json checkpointRef(const std::string &strRunId, const std::string &strAttemptId, int64_t i64Step,
                   const std::string &strDigest) {
    return Json{{"kind", "checkpoint"}, {"run_id", strRunId}, {"attempt_id", strAttemptId},
                {"step", i64Step},        {"digest", strDigest}};
}

Json evaluationRef(const std::string &strId, const std::string &strDigest) {
    return namedRef("evaluation", strId, strDigest);
}

/** @brief 索引记录选择整个文件时，源文件摘要即该对象的清单摘要。 */
bool wholeObjectDigest(const Json &jsIndexRecord, std::string &strDigest) {
    const auto iterSource = jsIndexRecord.find("source");
    if (iterSource == jsIndexRecord.end() || !iterSource->is_object()) {
        return false;
    }
    const auto iterLocator = iterSource->find("locator");
    if (iterLocator == iterSource->end() || !iterLocator->is_object()) {
        return false;
    }
    if (stringOrEmpty(*iterLocator, "kind") != "json_pointer") {
        return false;
    }
    if (!stringOrEmpty(*iterLocator, "value").empty()) {
        return false;
    }
    const std::string strSha = stringOrEmpty(*iterSource, "sha256");
    if (!isLowerHex(strSha, 64)) {
        return false;
    }
    strDigest = strSha;
    return true;
}

// ---------------------------------------------------------------------------
// 关系与缺口构造
// ---------------------------------------------------------------------------

Json makeLink(const char *szType, const Json &jsFrom, const Json &jsTo, const char *szScope,
              std::vector<std::string> vRoles) {
    std::sort(vRoles.begin(), vRoles.end());
    vRoles.erase(std::unique(vRoles.begin(), vRoles.end()), vRoles.end());
    return Json{{"type", szType},
                {"from", jsFrom},
                {"to", jsTo},
                {"scope", szScope},
                {"input_roles", vRoles}};
}

bool appendLink(Json &jsLinks, const Json &jsLink, std::string &strError) {
    if (jsLinks.size() >= kMaxLinksPerRecord) {
        strError = "投影关系数超过单记录上限 100";
        return false;
    }
    if (!validateRelationAssertion(jsLink, strError)) {
        strError = "关系断言未通过注册表校验：" + strError;
        return false;
    }
    jsLinks.push_back(jsLink);
    return true;
}

bool appendGap(Json &jsGaps, const std::string &strField, const std::string &strReason,
               std::string &strError) {
    if (strField.empty() || strField.size() > kMaxFieldBytes) {
        strError = "gap.field 长度非法";
        return false;
    }
    if (strReason.empty() || strReason.size() > kMaxReasonBytes) {
        strError = "gap.reason 长度非法";
        return false;
    }
    if (jsGaps.size() >= kMaxGapsPerRecord) {
        strError = "缺口数量超过单记录上限";
        return false;
    }
    jsGaps.push_back(Json{{"field", strField}, {"reason", strReason}});
    return true;
}

// ---------------------------------------------------------------------------
// 快照成员视图（只读取已冻结信息）
// ---------------------------------------------------------------------------

struct SnapshotMember {
    std::string m_strEpisodeId;
    Json m_jsRef = nullptr;
    std::string m_strSplit;
};

struct SnapshotView {
    bool m_bKnown = false;
    std::vector<SnapshotMember> m_vMembers;
};

bool isUsageSplit(const std::string &strSplit) {
    return strSplit == "train" || strSplit == "val" || strSplit == "test";
}

void appendSnapshotMember(SnapshotView &view, SnapshotMember member) {
    if (view.m_vMembers.size() >= kMaxSnapshotMembers) {
        return;
    }
    if (member.m_strEpisodeId.empty() && member.m_jsRef.is_null()) {
        return;
    }
    view.m_vMembers.push_back(std::move(member));
}

bool readSnapshotMember(const Json &jsMember, SnapshotMember &member) {
    if (!jsMember.is_object()) {
        return false;
    }
    const auto iterId = jsMember.find("episode_id");
    if (iterId != jsMember.end() && iterId->is_string()) {
        const std::string strId = iterId->get<std::string>();
        if (!strId.empty() && strId.size() <= kMaxBusinessIdBytes && isValidUtf8(strId)) {
            member.m_strEpisodeId = strId;
        }
    }
    const auto iterRef = jsMember.find("episode_ref");
    if (iterRef != jsMember.end() && iterRef->is_object()) {
        std::string strRefError;
        if (validateEntityRef(*iterRef, strRefError) &&
            stringOrEmpty(*iterRef, "kind") == "derived_episode") {
            member.m_jsRef = *iterRef;
        }
    }
    const auto iterSplit = jsMember.find("split");
    if (iterSplit != jsMember.end() && iterSplit->is_string()) {
        const std::string strSplit = iterSplit->get<std::string>();
        if (isUsageSplit(strSplit)) {
            member.m_strSplit = strSplit;
        }
    }
    return !member.m_strEpisodeId.empty() || !member.m_jsRef.is_null();
}

void applySnapshotSplit(SnapshotView &view, const std::string &strKey,
                        const std::string &strSplit) {
    for (SnapshotMember &member : view.m_vMembers) {
        const bool bIdMatch = !member.m_strEpisodeId.empty() && member.m_strEpisodeId == strKey;
        const bool bRefMatch =
            !member.m_jsRef.is_null() && stringOrEmpty(member.m_jsRef, "id") == strKey;
        if (bIdMatch || bRefMatch) {
            member.m_strSplit = strSplit;
        }
    }
}

SnapshotView readSnapshotView(const ParseContext &ctx, const std::string &strSnapshotId) {
    SnapshotView view;
    if (!ctx.m_jsSnapshotContext.is_object() || strSnapshotId.empty()) {
        return view;
    }
    const auto iterEntry = ctx.m_jsSnapshotContext.find(strSnapshotId);
    if (iterEntry == ctx.m_jsSnapshotContext.end() || !iterEntry->is_object()) {
        return view;
    }
    view.m_bKnown = true;
    const Json &jsEntry = *iterEntry;
    const auto iterMembers = jsEntry.find("members");
    if (iterMembers != jsEntry.end() && iterMembers->is_array()) {
        for (const Json &jsMember : *iterMembers) {
            SnapshotMember member;
            if (readSnapshotMember(jsMember, member)) {
                appendSnapshotMember(view, std::move(member));
            }
        }
    }
    const auto iterIds = jsEntry.find("episode_ids");
    if (iterIds != jsEntry.end() && iterIds->is_array()) {
        for (const Json &jsId : *iterIds) {
            if (!jsId.is_string()) {
                continue;
            }
            SnapshotMember member;
            member.m_strEpisodeId = jsId.get<std::string>();
            appendSnapshotMember(view, std::move(member));
        }
    }
    const auto iterDerived = jsEntry.find("derived_episodes");
    if (iterDerived != jsEntry.end() && iterDerived->is_array()) {
        for (const Json &jsRef : *iterDerived) {
            SnapshotMember member;
            member.m_jsRef = jsRef;
            appendSnapshotMember(view, std::move(member));
        }
    }
    const auto iterMap = jsEntry.find("episode_map");
    if (iterMap != jsEntry.end() && iterMap->is_object()) {
        for (auto iter = iterMap->begin(); iter != iterMap->end(); ++iter) {
            SnapshotMember member;
            member.m_strEpisodeId = iter.key();
            member.m_jsRef = iter.value();
            appendSnapshotMember(view, std::move(member));
        }
    }
    const auto iterSplits = jsEntry.find("splits");
    if (iterSplits != jsEntry.end() && iterSplits->is_object()) {
        for (auto iter = iterSplits->begin(); iter != iterSplits->end(); ++iter) {
            if (!iter.value().is_string()) {
                continue;
            }
            const std::string strSplit = iter.value().get<std::string>();
            if (isUsageSplit(strSplit)) {
                applySnapshotSplit(view, iter.key(), strSplit);
            }
        }
    }
    return view;
}

bool sameDerivedIdentity(const Json &jsLeft, const Json &jsRight) {
    return stringOrEmpty(jsLeft, "id") == stringOrEmpty(jsRight, "id") &&
           integerOrZero(jsLeft, "version") == integerOrZero(jsRight, "version") &&
           integerOrZero(jsLeft, "episode_index") == integerOrZero(jsRight, "episode_index");
}

const SnapshotMember *findMemberByRef(const SnapshotView &view, const Json &jsRef) {
    for (const SnapshotMember &member : view.m_vMembers) {
        if (!member.m_jsRef.is_null() && sameDerivedIdentity(member.m_jsRef, jsRef)) {
            return &member;
        }
    }
    return nullptr;
}

const SnapshotMember *findMemberByEpisodeId(const SnapshotView &view,
                                            const std::string &strEpisodeId) {
    for (const SnapshotMember &member : view.m_vMembers) {
        if (!member.m_strEpisodeId.empty() && member.m_strEpisodeId == strEpisodeId) {
            return &member;
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// 索引记录与 payload 通用校验
// ---------------------------------------------------------------------------

bool copyIndexFields(const std::string &strRecordType, const Json &jsIndexRecord,
                     ParsedRecord &out, std::string &strError) {
    static const std::vector<std::string> s_vFields = {
        "record_type", "payload_schema_version", "record_id", "producer", "occurred_at",
        "event_seq", "source", "correction"};
    if (!jsIndexRecord.is_object()) {
        strError = "index_record 必须是对象";
        return false;
    }
    for (auto iter = jsIndexRecord.begin(); iter != jsIndexRecord.end(); ++iter) {
        if (std::find(s_vFields.begin(), s_vFields.end(), iter.key()) == s_vFields.end()) {
            strError = "index_record 含未知字段：" + iter.key();
            return false;
        }
    }
    const auto iterType = jsIndexRecord.find("record_type");
    if (iterType == jsIndexRecord.end() || !iterType->is_string()) {
        strError = "index_record.record_type 缺失";
        return false;
    }
    if (iterType->get<std::string>() != strRecordType) {
        strError = "index_record.record_type 与解析类型不一致";
        return false;
    }
    int64_t i64Version = 0;
    const auto iterVersion = jsIndexRecord.find("payload_schema_version");
    if (iterVersion == jsIndexRecord.end() ||
        !readInteger(*iterVersion, kPayloadSchemaVersion, kPayloadSchemaVersion, i64Version)) {
        strError = "index_record.payload_schema_version 必须为 1";
        return false;
    }
    std::string strRecordId;
    if (!readBusinessId(jsIndexRecord, "record_id", "index_record", strRecordId, strError)) {
        return false;
    }
    const auto iterProducer = jsIndexRecord.find("producer");
    if (iterProducer == jsIndexRecord.end() ||
        !checkExactFields(*iterProducer, {"component", "version"}, {"component", "version"},
                          "index_record.producer", strError)) {
        return false;
    }
    std::string strComponent;
    std::string strProducerVersion;
    if (!readStringField(*iterProducer, "component", 1, kMaxProducerComponentBytes,
                         "index_record.producer", strComponent, strError) ||
        !readStringField(*iterProducer, "version", 1, kMaxProducerVersionBytes,
                         "index_record.producer", strProducerVersion, strError)) {
        return false;
    }
    bool bHasOccurredAt = false;
    std::string strOccurredAt;
    if (!readTimePresence(jsIndexRecord, "occurred_at", Presence::kRequired, "index_record",
                          bHasOccurredAt, strOccurredAt, strError)) {
        return false;
    }
    bool bHasEventSeq = false;
    int64_t i64EventSeq = 0;
    if (!readIntegerPresence(jsIndexRecord, "event_seq", 0, kMaxSafeInteger, Presence::kRequired,
                             "index_record", bHasEventSeq, i64EventSeq, strError)) {
        return false;
    }
    const auto iterCorrection = jsIndexRecord.find("correction");
    if (iterCorrection == jsIndexRecord.end()) {
        strError = "index_record 缺少必填字段 correction";
        return false;
    }
    if (!iterCorrection->is_null()) {
        if (!checkExactFields(*iterCorrection,
                              {"supersedes_record_id", "corrected_by", "corrected_at", "reason"},
                              {"supersedes_record_id", "corrected_by", "corrected_at", "reason"},
                              "index_record.correction", strError)) {
            return false;
        }
        std::string strValue;
        if (!readBusinessId(*iterCorrection, "supersedes_record_id", "index_record.correction",
                            strValue, strError) ||
            !readBusinessId(*iterCorrection, "corrected_by", "index_record.correction", strValue,
                            strError) ||
            !readTimeField(*iterCorrection, "corrected_at", "index_record.correction", strValue,
                           strError) ||
            !readStringField(*iterCorrection, "reason", 1, kMaxReasonBytes,
                             "index_record.correction", strValue, strError)) {
            return false;
        }
    }
    const auto iterSource = jsIndexRecord.find("source");
    if (iterSource == jsIndexRecord.end() ||
        !checkExactFields(*iterSource, {"path", "sha256", "locator"},
                          {"path", "sha256", "locator"}, "index_record.source", strError)) {
        return false;
    }
    std::string strSourcePath;
    std::string strSourceSha;
    if (!readStringField(*iterSource, "path", 1, kMaxPathBytes, "index_record.source",
                         strSourcePath, strError) ||
        !validateRelativePath(strSourcePath, "index_record.source.path", strError) ||
        !readSha256(*iterSource, "sha256", "index_record.source", strSourceSha, strError)) {
        return false;
    }
    const auto iterLocator = iterSource->find("locator");
    if (iterLocator == iterSource->end() ||
        !validateLocator(*iterLocator, "index_record.source.locator", strError)) {
        return false;
    }
    out.m_strRecordId = strRecordId;
    out.m_jsProducer = *iterProducer;
    out.m_jsOccurredAt = jsIndexRecord.at("occurred_at");
    out.m_jsEventSeq = jsIndexRecord.at("event_seq");
    out.m_jsCorrection = *iterCorrection;
    out.m_jsSource = *iterSource;
    return true;
}

bool requirePayloadObject(const Json &jsPayload, const std::string &strWhat,
                          std::string &strError) {
    if (!jsPayload.is_object()) {
        strError = strWhat + " payload 必须是对象";
        return false;
    }
    const auto iter = jsPayload.find("schema_version");
    int64_t i64Version = 0;
    if (iter == jsPayload.end() ||
        !readInteger(*iter, kPayloadSchemaVersion, kPayloadSchemaVersion, i64Version)) {
        strError = strWhat + " payload.schema_version 必须为 1";
        return false;
    }
    return true;
}

bool readGapArray(const Json &jsObject, const char *szField, const std::string &strWhat,
                  Json &jsGaps, std::string &strError) {
    const auto iter = jsObject.find(szField);
    if (iter == jsObject.end() || !iter->is_array()) {
        strError = strWhat + "." + szField + " 必须是数组";
        return false;
    }
    if (iter->size() > kMaxGapsPerRecord) {
        strError = strWhat + "." + szField + " 超过上限";
        return false;
    }
    for (const Json &jsGap : *iter) {
        if (!checkExactFields(jsGap, {"field", "reason"}, {"field", "reason"},
                              strWhat + ".gaps", strError)) {
            return false;
        }
        std::string strField;
        std::string strReason;
        if (!readStringField(jsGap, "field", 1, kMaxFieldBytes, strWhat + ".gaps", strField,
                             strError) ||
            !readStringField(jsGap, "reason", 1, kMaxReasonBytes, strWhat + ".gaps", strReason,
                             strError)) {
            return false;
        }
        if (!appendGap(jsGaps, strField, strReason, strError)) {
            return false;
        }
    }
    return true;
}

bool readCheckpointRefField(const Json &jsObject, const char *szField, const std::string &strWhat,
                            bool &bPresent, Json &jsOut, std::string &strError) {
    bPresent = false;
    jsOut = nullptr;
    const auto iter = jsObject.find(szField);
    if (iter == jsObject.end()) {
        strError = strWhat + " 缺少必填字段 " + szField;
        return false;
    }
    if (iter->is_null()) {
        return true;
    }
    if (!iter->is_object()) {
        strError = strWhat + "." + szField + " 必须是 checkpoint_ref 或 null";
        return false;
    }
    if (!requireCheckpointRef(*iter, strWhat + "." + szField, strError)) {
        return false;
    }
    bPresent = true;
    jsOut = *iter;
    return true;
}

// ---------------------------------------------------------------------------
// 各类型解析器
// ---------------------------------------------------------------------------

bool parseEpisodeSummary(const Json &jsPayload, const Json &jsIndexRecord,
                         const ParseContext &ctx, ParsedRecord &out, std::string &strError) {
    (void)jsIndexRecord;
    (void)ctx;
    static const char *szWhat = "episode_summary";
    if (!requirePayloadObject(jsPayload, szWhat, strError)) {
        return false;
    }
    std::string strEpisodeId;
    std::string strRobotId;
    std::string strStatus;
    if (!readBusinessId(jsPayload, "episode_id", szWhat, strEpisodeId, strError) ||
        !readBusinessId(jsPayload, "robot_id", szWhat, strRobotId, strError) ||
        !readEnumField(jsPayload, "recording_status", {"saved", "not_saved", "summary_only"},
                       szWhat, strStatus, strError)) {
        return false;
    }
    const auto iterBinding = jsPayload.find("deployment_ref");
    if (iterBinding == jsPayload.end() || !iterBinding->is_object()) {
        strError = "episode_summary.deployment_ref 必须是对象";
        return false;
    }
    const Json &jsBinding = *iterBinding;
    const std::string strBindingWhat = "episode_summary.deployment_ref";
    std::string strIdentityStatus;
    if (!readEnumField(jsBinding, "identity_status", {"verified", "missing", "not_applicable"},
                       strBindingWhat, strIdentityStatus, strError)) {
        return false;
    }
    out.m_jsSubject = namedRef("episode", strEpisodeId);
    if (strIdentityStatus == "verified") {
        // service_run_id 是 Schema 字段；service_id 是同义兼容键，二者不一致时拒绝。
        bool bHasServiceRunId = false;
        bool bHasServiceId = false;
        std::string strServiceRunId;
        std::string strServiceId;
        std::string strReleaseId;
        std::string strReleaseSha;
        if (!readStringPresence(jsBinding, "service_run_id", kMaxBusinessIdBytes,
                                Presence::kOptional, strBindingWhat, bHasServiceRunId,
                                strServiceRunId, strError) ||
            !readStringPresence(jsBinding, "service_id", kMaxBusinessIdBytes,
                                Presence::kOptional, strBindingWhat, bHasServiceId, strServiceId,
                                strError)) {
            return false;
        }
        if (!bHasServiceRunId && !bHasServiceId) {
            strError = strBindingWhat + " 缺少必填字段 service_run_id";
            return false;
        }
        if (bHasServiceRunId && bHasServiceId && strServiceRunId != strServiceId) {
            strError = strBindingWhat + ".service_id 与 service_run_id 不一致";
            return false;
        }
        if (!bHasServiceRunId) {
            strServiceRunId = strServiceId;
        }
        if (!readBusinessId(jsBinding, "release_id", strBindingWhat, strReleaseId, strError) ||
            !readSha256(jsBinding, "release_sha256", strBindingWhat, strReleaseSha, strError)) {
            return false;
        }
        bool bHasSource = false;
        std::string strIdentitySource;
        if (!readStringPresence(jsBinding, "identity_source", kMaxFieldBytes, Presence::kOptional,
                                strBindingWhat, bHasSource, strIdentitySource, strError)) {
            return false;
        }
        if (bHasSource && strIdentitySource != "bound_runtime_session") {
            strError = strBindingWhat + ".identity_source 必须是 bound_runtime_session";
            return false;
        }
        if (!bHasSource &&
            !appendGap(out.m_vGaps, "deployment_ref.identity_source", kGapReferenceMissing,
                       strError)) {
            return false;
        }
        return appendLink(out.m_vLinks,
                          makeLink("used_by_episode", namedRef("service", strServiceRunId),
                                   out.m_jsSubject, "RECORD", {}),
                          strError);
    }
    if (strIdentityStatus == "missing") {
        bool bHasReason = false;
        std::string strReason;
        if (!readStringPresence(jsBinding, "missing_reason", kMaxReasonBytes, Presence::kRequired,
                                strBindingWhat, bHasReason, strReason, strError)) {
            return false;
        }
        return appendGap(out.m_vGaps, "deployment_ref.service_run_id", kGapReferenceMissing,
                         strError);
    }
    // not_applicable：纯遥操作等实际未使用模型的情形，明确不建边也不补缺口。
    return true;
}

bool parseTrainingRun(const Json &jsPayload, const Json &jsIndexRecord, const ParseContext &ctx,
                      ParsedRecord &out, std::string &strError) {
    (void)jsIndexRecord;
    (void)ctx;
    static const char *szWhat = "training_run";
    if (!requirePayloadObject(jsPayload, szWhat, strError)) {
        return false;
    }
    std::string strRunId;
    std::string strAttemptId;
    std::string strSnapshotId;
    std::string strSnapshotSha;
    std::string strConfigSha;
    std::string strStatus;
    if (!readBusinessId(jsPayload, "run_id", szWhat, strRunId, strError) ||
        !readBusinessId(jsPayload, "attempt_id", szWhat, strAttemptId, strError) ||
        !readBusinessId(jsPayload, "snapshot_id", szWhat, strSnapshotId, strError) ||
        !readSha256(jsPayload, "snapshot_sha256", szWhat, strSnapshotSha, strError) ||
        !readSha256(jsPayload, "frozen_config_sha256", szWhat, strConfigSha, strError) ||
        !readEnumField(jsPayload, "training_status",
                       {"pending", "running", "succeeded", "failed", "canceled"}, szWhat,
                       strStatus, strError)) {
        return false;
    }
    bool bHasInitialization = false;
    bool bHasResume = false;
    Json jsInitialization = nullptr;
    Json jsResume = nullptr;
    if (!readCheckpointRefField(jsPayload, "initialization", szWhat, bHasInitialization,
                                jsInitialization, strError) ||
        !readCheckpointRefField(jsPayload, "resume_from", szWhat, bHasResume, jsResume,
                                strError) ||
        !readGapArray(jsPayload, "gaps", szWhat, out.m_vGaps, strError)) {
        return false;
    }
    out.m_jsSubject = namedRef("run", strRunId);
    if (!appendLink(out.m_vLinks,
                    makeLink("declared_input_of_run",
                             namedRef("snapshot", strSnapshotId, strSnapshotSha), out.m_jsSubject,
                             "RECORD", {}),
                    strError)) {
        return false;
    }
    if (bHasInitialization &&
        !appendLink(out.m_vLinks,
                    makeLink("initialized_from", out.m_jsSubject, jsInitialization, "RECORD", {}),
                    strError)) {
        return false;
    }
    if (bHasResume &&
        !appendLink(out.m_vLinks,
                    makeLink("resumed_from", out.m_jsSubject, jsResume, "RECORD", {}), strError)) {
        return false;
    }
    return true;
}

bool readContextInventory(const ParseContext &ctx, const std::string &strInventorySha,
                          std::string &strError) {
    if (!ctx.m_jsInventories.is_object() || ctx.m_jsInventories.empty()) {
        return true;
    }
    const auto iter = ctx.m_jsInventories.find(strInventorySha);
    if (iter == ctx.m_jsInventories.end()) {
        return true;
    }
    if (!iter->is_object()) {
        strError = "检查点清单必须是 inventory 对象";
        return false;
    }
    const auto iterVersion = iter->find("schema_version");
    int64_t i64Version = 0;
    if (iterVersion == iter->end() ||
        !readInteger(*iterVersion, kPayloadSchemaVersion, kPayloadSchemaVersion, i64Version)) {
        strError = "检查点清单 schema_version 必须为 1";
        return false;
    }
    const auto iterFiles = iter->find("files");
    if (iterFiles == iter->end() || !iterFiles->is_array() || iterFiles->empty() ||
        iterFiles->size() > kMaxItemsPerArray) {
        strError = "检查点清单 files 必须是 1..10000 项的数组";
        return false;
    }
    for (const Json &jsEntry : *iterFiles) {
        if (!checkExactFields(jsEntry, {"path", "size_bytes", "sha256"},
                              {"path", "size_bytes", "sha256"}, "inventory.files", strError)) {
            return false;
        }
        std::string strPath;
        std::string strSha;
        int64_t i64Size = 0;
        const auto iterSize = jsEntry.find("size_bytes");
        if (!readStringField(jsEntry, "path", 1, kMaxPathBytes, "inventory.files", strPath,
                             strError) ||
            !validateRelativePath(strPath, "inventory.files.path", strError) ||
            iterSize == jsEntry.end() || !readInteger(*iterSize, 0, kMaxSafeInteger, i64Size) ||
            !readSha256(jsEntry, "sha256", "inventory.files", strSha, strError)) {
            return false;
        }
    }
    return true;
}

bool parseCheckpoint(const Json &jsPayload, const Json &jsIndexRecord, const ParseContext &ctx,
                     ParsedRecord &out, std::string &strError) {
    (void)jsIndexRecord;
    static const char *szWhat = "checkpoint";
    if (!requirePayloadObject(jsPayload, szWhat, strError)) {
        return false;
    }
    std::string strRunId;
    std::string strAttemptId;
    std::string strInventoryFile;
    std::string strInventorySha;
    int64_t i64Step = 0;
    if (!readBusinessId(jsPayload, "run_id", szWhat, strRunId, strError) ||
        !readBusinessId(jsPayload, "attempt_id", szWhat, strAttemptId, strError)) {
        return false;
    }
    const auto iterStep = jsPayload.find("step");
    if (iterStep == jsPayload.end() || !readInteger(*iterStep, 0, kMaxSafeInteger, i64Step)) {
        strError = "checkpoint.step 必须是非负整数";
        return false;
    }
    if (!readStringField(jsPayload, "inventory_file", 1, kMaxPathBytes, szWhat, strInventoryFile,
                         strError) ||
        !validateRelativePath(strInventoryFile, "checkpoint.inventory_file", strError) ||
        !readSha256(jsPayload, "inventory_sha256", szWhat, strInventorySha, strError)) {
        return false;
    }
    if (!readContextInventory(ctx, strInventorySha, strError)) {
        return false;
    }
    out.m_jsSubject = checkpointRef(strRunId, strAttemptId, i64Step, strInventorySha);
    return appendLink(out.m_vLinks,
                      makeLink("produced_checkpoint", namedRef("run", strRunId), out.m_jsSubject,
                               "RECORD", {}),
                      strError);
}

bool readUsageRoles(const Json &jsItem, const std::string &strWhat,
                    std::vector<std::string> &vRoles, std::string &strError) {
    static const std::vector<std::string> s_vUsageRoles = {
        "OBSERVATION", "ACTION_TARGET", "INSTRUCTION", "ANNOTATION_TARGET", "UNKNOWN"};
    vRoles.clear();
    const auto iter = jsItem.find("input_roles");
    if (iter == jsItem.end() || (iter->is_array() && iter->empty())) {
        vRoles.emplace_back("UNKNOWN");
        return true;
    }
    if (!iter->is_array()) {
        strError = strWhat + ".input_roles 必须是数组";
        return false;
    }
    for (const Json &jsRole : *iter) {
        if (!jsRole.is_string()) {
            strError = strWhat + ".input_roles 的元素必须是字符串";
            return false;
        }
        const std::string strRole = jsRole.get<std::string>();
        if (std::find(s_vUsageRoles.begin(), s_vUsageRoles.end(), strRole) ==
            s_vUsageRoles.end()) {
            strError = strWhat + ".input_roles 含非法使用角色：" + strRole;
            return false;
        }
        vRoles.push_back(strRole);
    }
    std::sort(vRoles.begin(), vRoles.end());
    vRoles.erase(std::unique(vRoles.begin(), vRoles.end()), vRoles.end());
    return true;
}

bool validateExclusion(const Json &jsExclusion, const std::string &strWhat,
                       std::string &strError) {
    if (!jsExclusion.is_object()) {
        strError = strWhat + " 的元素必须是对象";
        return false;
    }
    std::string strReason;
    if (!readStringField(jsExclusion, "reason", 1, kMaxReasonBytes, strWhat, strReason,
                         strError)) {
        return false;
    }
    const auto iterField = jsExclusion.find("field");
    if (iterField != jsExclusion.end()) {
        std::string strField;
        if (!readStringField(jsExclusion, "field", 1, kMaxFieldBytes, strWhat, strField,
                             strError)) {
            return false;
        }
    }
    for (const char *szNumber : {"source_frame_start", "end_inclusive"}) {
        const auto iterNumber = jsExclusion.find(szNumber);
        if (iterNumber == jsExclusion.end()) {
            continue;
        }
        int64_t i64Value = 0;
        if (!readInteger(*iterNumber, 0, kMaxSafeInteger, i64Value)) {
            strError = strWhat + "." + szNumber + " 必须是非负整数";
            return false;
        }
    }
    return true;
}

bool readExclusions(const Json &jsItem, const std::string &strWhat, bool &bExcluded,
                    std::string &strError) {
    bExcluded = false;
    const auto iter = jsItem.find("exclusions");
    if (iter == jsItem.end() || iter->is_null()) {
        return true;
    }
    if (!iter->is_array()) {
        strError = strWhat + ".exclusions 必须是数组";
        return false;
    }
    if (iter->size() > kMaxGapsPerRecord) {
        strError = strWhat + ".exclusions 超过上限";
        return false;
    }
    for (const Json &jsExclusion : *iter) {
        if (!validateExclusion(jsExclusion, strWhat + ".exclusions", strError)) {
            return false;
        }
    }
    bExcluded = !iter->empty();
    return true;
}

// 解析 items[] 的成员引用；bSkip 为 true 表示引用无法确定（已记缺口）。
bool resolveUsageMember(const Json &jsItem, const std::string &strWhat, const SnapshotView &view,
                        Json &jsGaps, bool &bSkip, Json &jsFrom, std::string &strError) {
    bSkip = false;
    jsFrom = nullptr;
    const auto iterRef = jsItem.find("episode_ref");
    const auto iterId = jsItem.find("episode_id");
    const bool bHasRef = iterRef != jsItem.end() && !iterRef->is_null();
    const bool bHasId = iterId != jsItem.end() && !iterId->is_null();
    if (!bHasRef && !bHasId) {
        strError = strWhat + " 缺少 episode_ref 或 episode_id";
        return false;
    }
    Json jsRef = nullptr;
    if (bHasRef) {
        if (!requireEntityRef(*iterRef, strWhat + ".episode_ref", strError) ||
            !requireEntityKind(*iterRef, "derived_episode", strWhat + ".episode_ref", strError)) {
            return false;
        }
        jsRef = *iterRef;
    }
    if (bHasId) {
        std::string strEpisodeId;
        if (!readBusinessId(jsItem, "episode_id", strWhat, strEpisodeId, strError)) {
            return false;
        }
        const SnapshotMember *pMember = findMemberByEpisodeId(view, strEpisodeId);
        if (pMember != nullptr && !pMember->m_jsRef.is_null()) {
            if (bHasRef && !sameDerivedIdentity(pMember->m_jsRef, jsRef)) {
                strError = strWhat + ".episode_id 与 episode_ref 指向不同派生集";
                return false;
            }
            if (!bHasRef) {
                jsRef = pMember->m_jsRef;
            }
        } else if (!bHasRef) {
            if (!appendGap(jsGaps, strWhat + ".episode_id", kGapReferenceMissing, strError)) {
                return false;
            }
            bSkip = true;
            return true;
        }
    }
    jsFrom = jsRef;
    return true;
}

bool readEvaluationRef(const Json &jsItem, const std::string &strWhat, bool &bPresent, Json &jsOut,
                       std::string &strError) {
    bPresent = false;
    jsOut = nullptr;
    const auto iter = jsItem.find("evaluation_ref");
    if (iter == jsItem.end() || iter->is_null()) {
        return true;
    }
    if (!iter->is_object()) {
        strError = strWhat + ".evaluation_ref 必须是对象或 null";
        return false;
    }
    if (!checkExactFields(*iter, {"kind", "id", "digest"}, {"kind", "id"},
                          strWhat + ".evaluation_ref", strError)) {
        return false;
    }
    if (stringOrEmpty(*iter, "kind") != "evaluation") {
        strError = strWhat + ".evaluation_ref.kind 必须是 evaluation";
        return false;
    }
    std::string strId;
    if (!readBusinessId(*iter, "id", strWhat + ".evaluation_ref", strId, strError)) {
        return false;
    }
    std::string strDigest;
    bool bHasDigest = false;
    if (!readShaPresence(*iter, "digest", Presence::kOptional, strWhat + ".evaluation_ref",
                         bHasDigest, strDigest, strError)) {
        return false;
    }
    jsOut = evaluationRef(strId, bHasDigest ? strDigest : std::string());
    bPresent = true;
    return true;
}

bool parseDataUsage(const Json &jsPayload, const Json &jsIndexRecord, const ParseContext &ctx,
                    ParsedRecord &out, std::string &strError) {
    (void)jsIndexRecord;
    static const char *szWhat = "data_usage";
    if (!requirePayloadObject(jsPayload, szWhat, strError)) {
        return false;
    }
    std::string strRunId;
    std::string strAttemptId;
    std::string strSnapshotId;
    std::string strScope;
    std::string strCoverage;
    if (!readBusinessId(jsPayload, "run_id", szWhat, strRunId, strError) ||
        !readBusinessId(jsPayload, "attempt_id", szWhat, strAttemptId, strError) ||
        !readBusinessId(jsPayload, "snapshot_id", szWhat, strSnapshotId, strError) ||
        !readEnumField(jsPayload, "scope", {"RUN", "CHECKPOINT"}, szWhat, strScope, strError) ||
        !readEnumField(jsPayload, "coverage", {"complete", "partial", "unknown"}, szWhat,
                       strCoverage, strError)) {
        return false;
    }
    bool bHasThroughStep = false;
    int64_t i64ThroughStep = 0;
    if (!readIntegerPresence(jsPayload, "through_step", 0, kMaxSafeInteger, Presence::kRequired,
                             szWhat, bHasThroughStep, i64ThroughStep, strError)) {
        return false;
    }
    bool bHasCheckpointSha = false;
    std::string strCheckpointSha;
    if (!readShaPresence(jsPayload, "checkpoint_inventory_sha256", Presence::kRequired, szWhat,
                         bHasCheckpointSha, strCheckpointSha, strError)) {
        return false;
    }
    bool bHasCoverageReason = false;
    std::string strCoverageReason;
    if (!readStringPresence(jsPayload, "coverage_reason", kMaxReasonBytes, Presence::kRequired,
                            szWhat, bHasCoverageReason, strCoverageReason, strError)) {
        return false;
    }
    const auto iterInherited = jsPayload.find("inherited_usage_refs");
    if (iterInherited == jsPayload.end() || !iterInherited->is_array()) {
        strError = "data_usage.inherited_usage_refs 必须是数组";
        return false;
    }
    if (iterInherited->size() > kMaxItemsPerArray) {
        strError = "data_usage.inherited_usage_refs 超过上限";
        return false;
    }
    for (size_t nIndex = 0; nIndex < iterInherited->size(); ++nIndex) {
        if (!requireEntityRef((*iterInherited)[nIndex],
                              "data_usage.inherited_usage_refs[" + std::to_string(nIndex) + "]",
                              strError)) {
            return false;
        }
    }
    const auto iterItems = jsPayload.find("items");
    if (iterItems == jsPayload.end() || !iterItems->is_array()) {
        strError = "data_usage.items 必须是数组";
        return false;
    }
    if (iterItems->size() > kMaxItemsPerArray) {
        strError = "data_usage.items 超过上限";
        return false;
    }
    // scope 与检查点范围必须一致：CHECKPOINT 需要步数与清单摘要，RUN 只能运行级。
    if (strScope == "CHECKPOINT") {
        if (!bHasThroughStep || !bHasCheckpointSha) {
            strError = "data_usage scope=CHECKPOINT 缺少 through_step 或清单摘要";
            return false;
        }
    } else if (bHasThroughStep || bHasCheckpointSha) {
        strError = "data_usage scope=RUN 不得带 through_step 或清单摘要";
        return false;
    }
    if (strCoverage == "complete" && iterItems->empty()) {
        strError = "data_usage coverage=complete 但 items 为空";
        return false;
    }
    if (strCoverage != "complete" && !bHasCoverageReason &&
        !appendGap(out.m_vGaps, "coverage_reason", kGapReferenceMissing, strError)) {
        return false;
    }
    const Json jsRun = namedRef("run", strRunId);
    Json jsCheckpoint = nullptr;
    if (strScope == "CHECKPOINT") {
        jsCheckpoint = checkpointRef(strRunId, strAttemptId, i64ThroughStep, strCheckpointSha);
    }
    const Json &jsTarget = (strScope == "RUN") ? jsRun : jsCheckpoint;
    const char *szConsumeType = (strScope == "RUN") ? "consumed_by_run" : "consumed_for_train";
    const char *szConsumeScope = (strScope == "RUN") ? "RUN" : "CHECKPOINT";
    const SnapshotView view = readSnapshotView(ctx, strSnapshotId);
    for (size_t nIndex = 0; nIndex < iterItems->size(); ++nIndex) {
        const Json &jsItem = (*iterItems)[nIndex];
        const std::string strItemWhat = "items[" + std::to_string(nIndex) + "]";
        if (!jsItem.is_object()) {
            strError = strItemWhat + " 必须是对象";
            return false;
        }
        std::string strSplit;
        if (!readEnumField(jsItem, "split", {"train", "val", "test"}, strItemWhat, strSplit,
                           strError)) {
            return false;
        }
        bool bSkipItem = false;
        Json jsFrom = nullptr;
        if (!resolveUsageMember(jsItem, strItemWhat, view, out.m_vGaps, bSkipItem, jsFrom,
                                strError)) {
            return false;
        }
        if (bSkipItem) {
            continue;
        }
        std::vector<std::string> vRoles;
        if (!readUsageRoles(jsItem, strItemWhat, vRoles, strError)) {
            return false;
        }
        bool bHasExposure = false;
        int64_t i64Exposures = 0;
        if (!readIntegerPresence(jsItem, "sampling_exposures", 0, kMaxSafeInteger,
                                 Presence::kOptional, strItemWhat, bHasExposure, i64Exposures,
                                 strError)) {
            return false;
        }
        if (!bHasExposure &&
            !appendGap(out.m_vGaps, strItemWhat + ".sampling_exposures", kGapReferenceMissing,
                       strError)) {
            return false;
        }
        bool bExcluded = false;
        if (!readExclusions(jsItem, strItemWhat, bExcluded, strError)) {
            return false;
        }
        Json jsAnnotation = nullptr;
        const auto iterAnnotation = jsItem.find("annotation_ref");
        if (iterAnnotation != jsItem.end() && !iterAnnotation->is_null()) {
            if (!requireEntityRef(*iterAnnotation, strItemWhat + ".annotation_ref", strError) ||
                !requireEntityKind(*iterAnnotation, "annotation", strItemWhat + ".annotation_ref",
                                   strError)) {
                return false;
            }
            jsAnnotation = *iterAnnotation;
        }
        bool bHasEvaluation = false;
        Json jsEvaluation = nullptr;
        if (!readEvaluationRef(jsItem, strItemWhat, bHasEvaluation, jsEvaluation, strError)) {
            return false;
        }
        const bool bHasAnnotationRole =
            std::find(vRoles.begin(), vRoles.end(), "ANNOTATION_TARGET") != vRoles.end();
        const SnapshotMember *pMember = findMemberByRef(view, jsFrom);
        const bool bFrozenSplitMismatch = view.m_bKnown && pMember != nullptr &&
                                          !pMember->m_strSplit.empty() &&
                                          pMember->m_strSplit != strSplit;
        if (bFrozenSplitMismatch &&
            !appendGap(out.m_vGaps, strItemWhat + ".split", kGapReferenceMissing, strError)) {
            return false;
        }
        const bool bPositive = bHasExposure && i64Exposures > 0;
        if (strSplit == "train") {
            if (!bFrozenSplitMismatch && bPositive) {
                if (!appendLink(out.m_vLinks,
                                makeLink(szConsumeType, jsFrom, jsTarget, szConsumeScope, vRoles),
                                strError)) {
                    return false;
                }
                if (bHasAnnotationRole) {
                    if (jsAnnotation.is_null()) {
                        if (!appendGap(out.m_vGaps, strItemWhat + ".annotation_ref",
                                       kGapReferenceMissing, strError)) {
                            return false;
                        }
                    } else if (!appendLink(out.m_vLinks,
                                           makeLink(szConsumeType, jsAnnotation, jsTarget,
                                                    szConsumeScope, {"ANNOTATION_TARGET"}),
                                           strError)) {
                        return false;
                    }
                }
            }
            if (!bFrozenSplitMismatch && bExcluded &&
                !appendLink(out.m_vLinks,
                            makeLink("excluded_from_run", jsFrom, jsRun, strScope.c_str(), vRoles),
                            strError)) {
                return false;
            }
            continue;
        }
        // val/test 只进入评估分支：需要成员在快照内、split 与评估绑定一致。
        bool bConfirmed = !bFrozenSplitMismatch;
        if (view.m_bKnown && pMember == nullptr) {
            bConfirmed = false;
            if (!appendGap(out.m_vGaps, strItemWhat + ".episode_ref", kGapReferenceMissing,
                           strError)) {
                return false;
            }
        } else if (view.m_bKnown && pMember != nullptr && pMember->m_strSplit.empty()) {
            // 冻结成员未给出 split：保留用途声明，但不宣称该用途已确认。
            bConfirmed = false;
            if (!appendGap(out.m_vGaps, strItemWhat + ".split", kGapReferenceMissing, strError)) {
                return false;
            }
        }
        if (!bHasEvaluation) {
            bConfirmed = false;
            if (!appendGap(out.m_vGaps, strItemWhat + ".evaluation_ref", kGapReferenceMissing,
                           strError)) {
                return false;
            }
        }
        if (!bConfirmed) {
            continue;
        }
        const char *szEvaluationType = (strSplit == "val") ? "used_for_val" : "used_for_test";
        if (!appendLink(out.m_vLinks,
                        makeLink(szEvaluationType, jsFrom, jsEvaluation, strScope.c_str(), vRoles),
                        strError)) {
            return false;
        }
        if (bHasAnnotationRole) {
            if (jsAnnotation.is_null()) {
                if (!appendGap(out.m_vGaps, strItemWhat + ".annotation_ref",
                               kGapReferenceMissing, strError)) {
                    return false;
                }
            } else if (!appendLink(out.m_vLinks,
                                   makeLink(szEvaluationType, jsAnnotation, jsEvaluation,
                                            strScope.c_str(), {"ANNOTATION_TARGET"}),
                                   strError)) {
                return false;
            }
        }
    }
    return true;
}

bool parseEvaluation(const Json &jsPayload, const Json &jsIndexRecord, const ParseContext &ctx,
                     ParsedRecord &out, std::string &strError) {
    (void)jsIndexRecord;
    static const char *szWhat = "evaluation";
    if (!requirePayloadObject(jsPayload, szWhat, strError)) {
        return false;
    }
    std::string strEvaluationId;
    std::string strSplit;
    if (!readBusinessId(jsPayload, "evaluation_id", szWhat, strEvaluationId, strError) ||
        !readEnumField(jsPayload, "split", {"val", "test"}, szWhat, strSplit, strError)) {
        return false;
    }
    const auto iterCheckpoint = jsPayload.find("checkpoint_ref");
    if (iterCheckpoint == jsPayload.end() || !iterCheckpoint->is_object()) {
        strError = "evaluation.checkpoint_ref 必须是 checkpoint_ref";
        return false;
    }
    if (!requireCheckpointRef(*iterCheckpoint, "evaluation.checkpoint_ref", strError)) {
        return false;
    }
    const auto iterReport = jsPayload.find("report");
    if (iterReport == jsPayload.end() ||
        !validateFileRef(*iterReport, "evaluation.report", strError)) {
        return false;
    }
    out.m_jsSubject = namedRef("evaluation", strEvaluationId);
    if (!appendLink(out.m_vLinks,
                    makeLink("evaluated_checkpoint", *iterCheckpoint, out.m_jsSubject, "RECORD",
                             {}),
                    strError)) {
        return false;
    }
    std::string strSnapshotId;
    bool bHasSnapshot = false;
    if (!readStringPresence(jsPayload, "snapshot_id", kMaxBusinessIdBytes, Presence::kOptional,
                            szWhat, bHasSnapshot, strSnapshotId, strError)) {
        return false;
    }
    const SnapshotView view = readSnapshotView(ctx, bHasSnapshot ? strSnapshotId : std::string());
    const auto iterItems = jsPayload.find("items");
    if (iterItems == jsPayload.end() || (iterItems->is_array() && iterItems->empty())) {
        return appendGap(out.m_vGaps, "items", kGapReferenceMissing, strError);
    }
    if (!iterItems->is_array()) {
        strError = "evaluation.items 必须是数组";
        return false;
    }
    if (iterItems->size() > kMaxItemsPerArray) {
        strError = "evaluation.items 超过上限";
        return false;
    }
    const char *szEvaluationType = (strSplit == "val") ? "used_for_val" : "used_for_test";
    for (size_t nIndex = 0; nIndex < iterItems->size(); ++nIndex) {
        const Json &jsItem = (*iterItems)[nIndex];
        const std::string strItemWhat = "items[" + std::to_string(nIndex) + "]";
        if (!jsItem.is_object()) {
            strError = strItemWhat + " 必须是对象";
            return false;
        }
        if (stringOrEmpty(jsItem, "split") != strSplit) {
            if (!appendGap(out.m_vGaps, strItemWhat + ".split", kGapReferenceMissing, strError)) {
                return false;
            }
            continue;
        }
        bool bSkipItem = false;
        Json jsFrom = nullptr;
        if (!resolveUsageMember(jsItem, strItemWhat, view, out.m_vGaps, bSkipItem, jsFrom,
                                strError)) {
            return false;
        }
        if (bSkipItem) {
            continue;
        }
        std::vector<std::string> vRoles;
        if (!readUsageRoles(jsItem, strItemWhat, vRoles, strError)) {
            return false;
        }
        if (!appendLink(out.m_vLinks,
                        makeLink(szEvaluationType, jsFrom, out.m_jsSubject, "CHECKPOINT", vRoles),
                        strError)) {
            return false;
        }
    }
    return true;
}

bool validateApproval(const Json &jsApproval, const std::string &strWhat, bool &bApproved,
                      std::string &strError) {
    bApproved = false;
    if (!checkExactFields(jsApproval, {"state", "actor", "at", "reason", "evidence"},
                          {"state", "actor", "at", "reason", "evidence"}, strWhat, strError)) {
        return false;
    }
    std::string strState;
    if (!readEnumField(jsApproval, "state", {"PENDING", "APPROVED", "REJECTED"}, strWhat,
                       strState, strError)) {
        return false;
    }
    bool bHasActor = false;
    std::string strActor;
    if (!readStringPresence(jsApproval, "actor", kMaxBusinessIdBytes, Presence::kOptional,
                            strWhat, bHasActor, strActor, strError)) {
        return false;
    }
    bool bHasAt = false;
    std::string strAt;
    if (!readTimePresence(jsApproval, "at", Presence::kOptional, strWhat, bHasAt, strAt,
                          strError)) {
        return false;
    }
    bool bHasReason = false;
    std::string strReason;
    if (!readStringPresence(jsApproval, "reason", kMaxReasonBytes, Presence::kOptional, strWhat,
                            bHasReason, strReason, strError)) {
        return false;
    }
    const auto iterEvidence = jsApproval.find("evidence");
    if (iterEvidence == jsApproval.end()) {
        strError = strWhat + " 缺少字段：evidence";
        return false;
    }
    const bool bHasEvidence = !iterEvidence->is_null();
    if (bHasEvidence && !validateFileRef(*iterEvidence, strWhat + ".evidence", strError)) {
        return false;
    }
    if (strState != "APPROVED") {
        return true;
    }
    if (!bHasActor || !bHasAt || !bHasEvidence) {
        strError = strWhat + " state=APPROVED 需要 actor/at/evidence";
        return false;
    }
    bApproved = true;
    return true;
}

bool parseCandidate(const Json &jsPayload, const Json &jsIndexRecord, const ParseContext &ctx,
                    ParsedRecord &out, std::string &strError) {
    (void)jsIndexRecord;
    (void)ctx;
    static const char *szWhat = "candidate";
    if (!requirePayloadObject(jsPayload, szWhat, strError)) {
        return false;
    }
    std::string strCandidateId;
    if (!readBusinessId(jsPayload, "candidate_id", szWhat, strCandidateId, strError)) {
        return false;
    }
    const auto iterCheckpoint = jsPayload.find("checkpoint_ref");
    if (iterCheckpoint == jsPayload.end() || !iterCheckpoint->is_object()) {
        strError = "candidate.checkpoint_ref 必须是 checkpoint_ref";
        return false;
    }
    if (!requireCheckpointRef(*iterCheckpoint, "candidate.checkpoint_ref", strError)) {
        return false;
    }
    const auto iterApproval = jsPayload.find("approval");
    if (iterApproval == jsPayload.end() || !iterApproval->is_object()) {
        strError = "candidate.approval 必须是对象";
        return false;
    }
    bool bApproved = false;
    if (!validateApproval(*iterApproval, "candidate.approval", bApproved, strError)) {
        return false;
    }
    out.m_jsSubject = namedRef("candidate", strCandidateId);
    if (!appendLink(out.m_vLinks,
                    makeLink("proposed_as_candidate", *iterCheckpoint, out.m_jsSubject, "RECORD",
                             {}),
                    strError)) {
        return false;
    }
    if (bApproved &&
        !appendLink(out.m_vLinks,
                    makeLink("approved_as_candidate", *iterCheckpoint, out.m_jsSubject, "RECORD",
                             {}),
                    strError)) {
        return false;
    }
    return true;
}

struct ReleaseSourceView {
    std::string m_strRunId;
    std::string m_strSnapshotId;
    std::string m_strCheckpointSha;
    bool m_bHasCandidate = false;
    std::string m_strCandidateId;
    bool m_bHasAttempt = false;
    std::string m_strAttemptId;
    bool m_bHasStep = false;
    int64_t m_nStep = 0;
    bool m_bHasApprovalFile = false;
    std::string m_strApprovalFile;
};

bool readReleaseSource(const Json &jsSource, ReleaseSourceView &source, std::string &strError) {
    const std::string strWhat = "model_release.source";
    if (!jsSource.is_object()) {
        strError = strWhat + " 必须是对象";
        return false;
    }
    if (!readBusinessId(jsSource, "run_id", strWhat, source.m_strRunId, strError) ||
        !readBusinessId(jsSource, "snapshot_id", strWhat, source.m_strSnapshotId, strError) ||
        !readSha256(jsSource, "checkpoint_inventory_sha256", strWhat, source.m_strCheckpointSha,
                    strError)) {
        return false;
    }
    if (!readStringPresence(jsSource, "candidate_id", kMaxBusinessIdBytes, Presence::kOptional,
                            strWhat, source.m_bHasCandidate, source.m_strCandidateId, strError) ||
        !readStringPresence(jsSource, "attempt_id", kMaxBusinessIdBytes, Presence::kOptional,
                            strWhat, source.m_bHasAttempt, source.m_strAttemptId, strError) ||
        !readIntegerPresence(jsSource, "step", 0, kMaxSafeInteger, Presence::kOptional, strWhat,
                             source.m_bHasStep, source.m_nStep, strError)) {
        return false;
    }
    if (!readStringPresence(jsSource, "approval_file", kMaxPathBytes, Presence::kOptional,
                            strWhat, source.m_bHasApprovalFile, source.m_strApprovalFile,
                            strError)) {
        return false;
    }
    if (source.m_bHasApprovalFile &&
        !validateRelativePath(source.m_strApprovalFile, strWhat + ".approval_file", strError)) {
        return false;
    }
    return true;
}

bool requireRuntimeRef(const Json &jsRuntime, const std::string &strWhat,
                       std::string &strRuntimeId, std::string &strManifestSha,
                       std::string &strError) {
    if (!checkExactFields(jsRuntime, {"runtime_id", "manifest_sha256"},
                          {"runtime_id", "manifest_sha256"}, strWhat, strError)) {
        return false;
    }
    return readBusinessId(jsRuntime, "runtime_id", strWhat, strRuntimeId, strError) &&
           readSha256(jsRuntime, "manifest_sha256", strWhat, strManifestSha, strError);
}

bool parseModelRelease(const Json &jsPayload, const Json &jsIndexRecord, const ParseContext &ctx,
                       ParsedRecord &out, std::string &strError) {
    (void)ctx;
    static const char *szWhat = "model_release";
    if (!requirePayloadObject(jsPayload, szWhat, strError)) {
        return false;
    }
    std::string strReleaseId;
    if (!readBusinessId(jsPayload, "release_id", szWhat, strReleaseId, strError)) {
        return false;
    }
    const auto iterSource = jsPayload.find("source");
    if (iterSource == jsPayload.end()) {
        strError = "model_release 缺少必填字段 source";
        return false;
    }
    ReleaseSourceView source;
    if (!readReleaseSource(*iterSource, source, strError)) {
        return false;
    }
    const auto iterInventory = jsPayload.find("model_inventory");
    if (iterInventory == jsPayload.end() ||
        !validateFileRef(*iterInventory, "model_release.model_inventory", strError)) {
        return false;
    }
    const auto iterRuntime = jsPayload.find("runtime");
    if (iterRuntime == jsPayload.end()) {
        strError = "model_release 缺少必填字段 runtime";
        return false;
    }
    std::string strRuntimeId;
    std::string strRuntimeSha;
    const bool bHasRuntime = !iterRuntime->is_null();
    if (bHasRuntime && !requireRuntimeRef(*iterRuntime, "model_release.runtime", strRuntimeId,
                                          strRuntimeSha, strError)) {
        return false;
    }
    if (!readGapArray(jsPayload, "gaps", szWhat, out.m_vGaps, strError)) {
        return false;
    }
    std::string strManifestSha;
    out.m_jsSubject = wholeObjectDigest(jsIndexRecord, strManifestSha)
                          ? namedRef("release", strReleaseId, strManifestSha)
                          : namedRef("release", strReleaseId);
    if (!source.m_bHasCandidate &&
        !appendGap(out.m_vGaps, "source.candidate_id", kGapReferenceMissing, strError)) {
        return false;
    }
    if (source.m_bHasCandidate) {
        if (!source.m_bHasApprovalFile &&
            !appendGap(out.m_vGaps, "source.approval_file", kGapReferenceMissing, strError)) {
            return false;
        }
        if (!appendLink(out.m_vLinks,
                        makeLink("declared_release_source",
                                 namedRef("candidate", source.m_strCandidateId), out.m_jsSubject,
                                 "RECORD", {}),
                        strError)) {
            return false;
        }
    }
    if (source.m_bHasAttempt && source.m_bHasStep) {
        if (!appendLink(out.m_vLinks,
                        makeLink("declared_release_source",
                                 checkpointRef(source.m_strRunId, source.m_strAttemptId,
                                               source.m_nStep, source.m_strCheckpointSha),
                                 out.m_jsSubject, "RECORD", {}),
                        strError)) {
            return false;
        }
    } else if (!source.m_bHasCandidate) {
        // 与 §10.3 一致：未写 attempt_id/step 时只能按 run+清单摘要待补，不猜检查点。
        for (const char *szField : {"source.attempt_id", "source.step"}) {
            if (!appendGap(out.m_vGaps, szField, kGapReferenceMissing, strError)) {
                return false;
            }
        }
    }
    if (bHasRuntime) {
        if (!appendLink(out.m_vLinks,
                        makeLink("requires_runtime", out.m_jsSubject,
                                 namedRef("runtime", strRuntimeId, strRuntimeSha), "RECORD", {}),
                        strError)) {
            return false;
        }
    } else if (!appendGap(out.m_vGaps, "runtime", kGapReferenceMissing, strError)) {
        return false;
    }
    return true;
}

bool parseModelAdaptation(const Json &jsPayload, const Json &jsIndexRecord,
                          const ParseContext &ctx, ParsedRecord &out, std::string &strError) {
    (void)jsIndexRecord;
    static const char *szWhat = "model_adaptation";
    if (!requirePayloadObject(jsPayload, szWhat, strError)) {
        return false;
    }
    std::string strReleaseId;
    std::string strInventorySha;
    std::string strProgramVersion;
    std::string strConfigSha;
    if (!readBusinessId(jsPayload, "release_id", szWhat, strReleaseId, strError) ||
        !readSha256(jsPayload, "model_inventory_sha256", szWhat, strInventorySha, strError) ||
        !readStringField(jsPayload, "program_version", 1, kMaxProgramVersionBytes, szWhat,
                         strProgramVersion, strError) ||
        !readSha256(jsPayload, "config_sha256", szWhat, strConfigSha, strError)) {
        return false;
    }
    const auto iterCheckpoint = jsPayload.find("checkpoint_ref");
    if (iterCheckpoint == jsPayload.end() || !iterCheckpoint->is_object()) {
        strError = "model_adaptation.checkpoint_ref 必须是 checkpoint_ref";
        return false;
    }
    if (!requireCheckpointRef(*iterCheckpoint, "model_adaptation.checkpoint_ref", strError)) {
        return false;
    }
    std::string strReleaseDigest;
    if (ctx.m_jsReleases.is_object() && !ctx.m_jsReleases.empty()) {
        const auto iterRelease = ctx.m_jsReleases.find(strReleaseId);
        if (iterRelease != ctx.m_jsReleases.end() && iterRelease->is_object()) {
            const std::string strKnownSha = stringOrEmpty(*iterRelease, "model_inventory_sha256");
            if (!strKnownSha.empty() && strKnownSha != strInventorySha) {
                // 检查点、发布与模型清单必须一致，不一致只保留缺口，不建适配边。
                return appendGap(out.m_vGaps, "model_inventory_sha256", kGapReferenceMissing,
                                 strError);
            }
            const std::string strManifestSha = stringOrEmpty(*iterRelease, "manifest_sha256");
            if (isLowerHex(strManifestSha, 64)) {
                strReleaseDigest = strManifestSha;
            }
        }
    }
    // 适配记录没有自身实体，主体为 null；唯一事实是到发布的适配来源边。
    return appendLink(out.m_vLinks,
                      makeLink("adapted_to_release", *iterCheckpoint,
                               namedRef("release", strReleaseId, strReleaseDigest), "RECORD", {}),
                      strError);
}

bool parseRuntimeManifest(const Json &jsPayload, const Json &jsIndexRecord,
                          const ParseContext &ctx, ParsedRecord &out, std::string &strError) {
    (void)ctx;
    static const char *szWhat = "runtime_manifest";
    if (!requirePayloadObject(jsPayload, szWhat, strError)) {
        return false;
    }
    std::string strRuntimeId;
    if (!readBusinessId(jsPayload, "runtime_id", szWhat, strRuntimeId, strError)) {
        return false;
    }
    const auto iterIndex = jsPayload.find("files_index");
    if (iterIndex == jsPayload.end() ||
        !validateFileRef(*iterIndex, "runtime_manifest.files_index", strError)) {
        return false;
    }
    std::string strManifestSha;
    out.m_jsSubject = wholeObjectDigest(jsIndexRecord, strManifestSha)
                          ? namedRef("runtime", strRuntimeId, strManifestSha)
                          : namedRef("runtime", strRuntimeId);
    return true;
}

// §12.3：索引 event_seq/occurred_at 非 null 且 payload 有对应字段时必须一致。
bool checkPayloadIndexAgreement(const Json &jsPayload, const Json &jsIndexRecord,
                                std::string &strError) {
    const auto iterPayloadSeq = jsPayload.find("event_seq");
    const auto iterIndexSeq = jsIndexRecord.find("event_seq");
    if (iterPayloadSeq != jsPayload.end() && !iterPayloadSeq->is_null() &&
        iterIndexSeq != jsIndexRecord.end() && !iterIndexSeq->is_null()) {
        int64_t i64PayloadSeq = 0;
        int64_t i64IndexSeq = 0;
        if (!readInteger(*iterPayloadSeq, 0, kMaxSafeInteger, i64PayloadSeq)) {
            strError = "payload.event_seq 必须是非负整数";
            return false;
        }
        if (!readInteger(*iterIndexSeq, 0, kMaxSafeInteger, i64IndexSeq)) {
            strError = "索引 event_seq 必须是非负整数";
            return false;
        }
        if (i64PayloadSeq != i64IndexSeq) {
            strError = "payload.event_seq 与索引记录不一致";
            return false;
        }
    }
    const auto iterPayloadTime = jsPayload.find("occurred_at");
    const auto iterIndexTime = jsIndexRecord.find("occurred_at");
    if (iterPayloadTime != jsPayload.end() && !iterPayloadTime->is_null()) {
        std::string strPayloadTime;
        if (!readTimeField(jsPayload, "occurred_at", "payload", strPayloadTime, strError)) {
            return false;
        }
        if (iterIndexTime != jsIndexRecord.end() && !iterIndexTime->is_null()) {
            const std::string strIndexTime = iterIndexTime->is_string()
                                                 ? iterIndexTime->get<std::string>()
                                                 : std::string();
            if (strIndexTime.empty() || !sameInstant(strPayloadTime, strIndexTime)) {
                strError = "payload.occurred_at 与索引记录不一致";
                return false;
            }
        }
    }
    return true;
}

bool requireEventSeqMatches(const Json &jsIndexRecord, const Json &jsPayload,
                            const std::string &strWhat, std::string &strError) {
    int64_t i64IndexSeq = 0;
    int64_t i64PayloadSeq = 0;
    const auto iterPayload = jsPayload.find("event_seq");
    if (iterPayload == jsPayload.end() ||
        !readInteger(*iterPayload, 0, kMaxSafeInteger, i64PayloadSeq)) {
        strError = strWhat + " payload.event_seq 缺失或不是非负整数";
        return false;
    }
    const auto iterIndex = jsIndexRecord.find("event_seq");
    if (iterIndex == jsIndexRecord.end() || iterIndex->is_null() ||
        !readInteger(*iterIndex, 0, kMaxSafeInteger, i64IndexSeq)) {
        strError = strWhat + " 索引 event_seq 缺失：事件流记录必须给出序号";
        return false;
    }
    if (i64IndexSeq != i64PayloadSeq) {
        strError = strWhat + " 的 event_seq 与索引记录不一致";
        return false;
    }
    return true;
}

bool requireEventTimeMatches(const Json &jsIndexRecord, const Json &jsPayload,
                             const char *szPayloadField, const std::string &strWhat,
                             std::string &strError) {
    std::string strPayloadTime;
    if (!readTimeField(jsPayload, szPayloadField, strWhat, strPayloadTime, strError)) {
        return false;
    }
    bool bHasIndexTime = false;
    std::string strIndexTime;
    if (!readTimePresence(jsIndexRecord, "occurred_at", Presence::kRequired, "index_record",
                          bHasIndexTime, strIndexTime, strError)) {
        return false;
    }
    if (!bHasIndexTime) {
        strError = strWhat + " 索引 occurred_at 缺失：事件流记录必须给出发生时间";
        return false;
    }
    if (!sameInstant(strPayloadTime, strIndexTime)) {
        strError = strWhat + " 的 " + szPayloadField + " 与索引 occurred_at 不一致";
        return false;
    }
    return true;
}

bool parseDeploymentEvent(const Json &jsPayload, const Json &jsIndexRecord,
                          const ParseContext &ctx, ParsedRecord &out, std::string &strError) {
    (void)ctx;
    static const char *szWhat = "deployment_event";
    if (!requirePayloadObject(jsPayload, szWhat, strError)) {
        return false;
    }
    std::string strDeploymentId;
    std::string strRobotId;
    std::string strKind;
    std::string strTargetReleaseId;
    std::string strPhase;
    int64_t i64EventSeq = 0;
    if (!readBusinessId(jsPayload, "deployment_id", szWhat, strDeploymentId, strError) ||
        !readBusinessId(jsPayload, "robot_id", szWhat, strRobotId, strError) ||
        !readEnumField(jsPayload, "kind",
                       {"import", "install", "activate", "start", "stop", "rollback", "observe"},
                       szWhat, strKind, strError) ||
        !readBusinessId(jsPayload, "target_release_id", szWhat, strTargetReleaseId, strError)) {
        return false;
    }
    const auto iterSeq = jsPayload.find("event_seq");
    if (iterSeq == jsPayload.end() || !readInteger(*iterSeq, 0, kMaxSafeInteger, i64EventSeq)) {
        strError = "deployment_event.event_seq 必须是非负整数";
        return false;
    }
    std::string strAt;
    if (!readTimeField(jsPayload, "at", szWhat, strAt, strError) ||
        !readStringField(jsPayload, "phase", 1, kMaxPhaseBytes, szWhat, strPhase, strError)) {
        return false;
    }
    if (!requireEventSeqMatches(jsIndexRecord, jsPayload, szWhat, strError) ||
        !requireEventTimeMatches(jsIndexRecord, jsPayload, "at", szWhat, strError)) {
        return false;
    }
    bool bHasService = false;
    std::string strServiceRunId;
    if (!readStringPresence(jsPayload, "service_run_id", kMaxBusinessIdBytes, Presence::kOptional,
                            szWhat, bHasService, strServiceRunId, strError)) {
        return false;
    }
    out.m_jsSubject = namedRef("deployment", strDeploymentId);
    if (!appendLink(out.m_vLinks,
                    makeLink("targeted_by_deployment", namedRef("release", strTargetReleaseId),
                             out.m_jsSubject, "RECORD", {}),
                    strError)) {
        return false;
    }
    if (bHasService) {
        if (!appendLink(out.m_vLinks,
                        makeLink("operated_service", out.m_jsSubject,
                                 namedRef("service", strServiceRunId), "RECORD", {}),
                        strError)) {
            return false;
        }
    }
    return true;
}

bool parseRuntimeEvent(const Json &jsPayload, const Json &jsIndexRecord, const ParseContext &ctx,
                       ParsedRecord &out, std::string &strError) {
    (void)ctx;
    static const char *szWhat = "runtime_event";
    if (!requirePayloadObject(jsPayload, szWhat, strError)) {
        return false;
    }
    std::string strServiceRunId;
    std::string strRobotId;
    std::string strDeploymentId;
    std::string strEventType;
    std::string strLoadStatus;
    std::string strSelftest;
    int64_t i64EventSeq = 0;
    if (!readBusinessId(jsPayload, "service_run_id", szWhat, strServiceRunId, strError) ||
        !readBusinessId(jsPayload, "robot_id", szWhat, strRobotId, strError) ||
        !readBusinessId(jsPayload, "deployment_id", szWhat, strDeploymentId, strError) ||
        !readEnumField(jsPayload, "event_type",
                       {"loading", "loaded", "ready", "faulted", "exited"}, szWhat, strEventType,
                       strError) ||
        !readEnumField(jsPayload, "load_status", {"pending", "succeeded", "failed"}, szWhat,
                       strLoadStatus, strError) ||
        !readEnumField(jsPayload, "selftest", {"pending", "passed", "failed", "unknown"}, szWhat,
                       strSelftest, strError)) {
        return false;
    }
    const auto iterSeq = jsPayload.find("event_seq");
    if (iterSeq == jsPayload.end() || !readInteger(*iterSeq, 0, kMaxSafeInteger, i64EventSeq)) {
        strError = "runtime_event.event_seq 必须是非负整数";
        return false;
    }
    std::string strObservedAt;
    if (!readTimeField(jsPayload, "observed_at", szWhat, strObservedAt, strError)) {
        return false;
    }
    const auto iterReady = jsPayload.find("ready");
    if (iterReady == jsPayload.end() || !iterReady->is_boolean()) {
        strError = "runtime_event.ready 必须是布尔值";
        return false;
    }
    bool bHasFailureReason = false;
    std::string strFailureReason;
    if (!readStringPresence(jsPayload, "failure_reason", kMaxReasonBytes, Presence::kRequired,
                            szWhat, bHasFailureReason, strFailureReason, strError)) {
        return false;
    }
    if (strEventType == "faulted" && !bHasFailureReason) {
        strError = "runtime_event event_type=faulted 必须给出 failure_reason";
        return false;
    }
    if (!requireEventSeqMatches(jsIndexRecord, jsPayload, szWhat, strError) ||
        !requireEventTimeMatches(jsIndexRecord, jsPayload, "observed_at", szWhat, strError)) {
        return false;
    }
    if (strEventType == "loaded" && strLoadStatus != "succeeded") {
        strError = "runtime_event event_type=loaded 时 load_status 必须为 succeeded";
        return false;
    }
    std::string strReleaseId;
    std::string strReleaseSha;
    std::string strRuntimeId;
    std::string strRuntimeSha;
    std::string strModelInventorySha;
    const bool bLoaded = strEventType == "loaded";
    if (bLoaded) {
        if (!readBusinessId(jsPayload, "release_id", szWhat, strReleaseId, strError) ||
            !readSha256(jsPayload, "release_sha256", szWhat, strReleaseSha, strError) ||
            !readBusinessId(jsPayload, "runtime_id", szWhat, strRuntimeId, strError) ||
            !readSha256(jsPayload, "runtime_manifest_sha256", szWhat, strRuntimeSha, strError) ||
            !readSha256(jsPayload, "model_inventory_sha256", szWhat, strModelInventorySha,
                        strError)) {
            return false;
        }
    } else {
        bool bPresent = false;
        std::string strValue;
        for (const char *szField : {"release_id", "runtime_id"}) {
            if (!readStringPresence(jsPayload, szField, kMaxBusinessIdBytes, Presence::kOptional,
                                    szWhat, bPresent, strValue, strError)) {
                return false;
            }
        }
        for (const char *szField : {"release_sha256", "runtime_manifest_sha256",
                                    "model_inventory_sha256"}) {
            if (!readShaPresence(jsPayload, szField, Presence::kOptional, szWhat, bPresent,
                                 strValue, strError)) {
                return false;
            }
        }
    }
    out.m_jsSubject = namedRef("service", strServiceRunId);
    if (bLoaded &&
        !appendLink(out.m_vLinks,
                    makeLink("loaded_by_service", namedRef("release", strReleaseId, strReleaseSha),
                             out.m_jsSubject, "RECORD", {}),
                    strError)) {
        return false;
    }
    return appendLink(out.m_vLinks,
                      makeLink("operated_service", namedRef("deployment", strDeploymentId),
                               out.m_jsSubject, "RECORD", {}),
                      strError);
}

// ---------------------------------------------------------------------------
// 入口与规范化
// ---------------------------------------------------------------------------

bool finalizeRecord(ParsedRecord &out, std::string &strError) {
    if (!out.m_jsSubject.is_null() && !validateEntityRef(out.m_jsSubject, strError)) {
        strError = "主体不是严格 entity_ref：" + strError;
        return false;
    }
    std::vector<Json> vLinks;
    vLinks.reserve(out.m_vLinks.size());
    for (const Json &jsLink : out.m_vLinks) {
        if (!validateRelationAssertion(jsLink, strError)) {
            strError = "关系断言未通过注册表校验：" + strError;
            return false;
        }
        vLinks.push_back(jsLink);
    }
    if (vLinks.size() > kMaxLinksPerRecord) {
        strError = "投影关系数超过单记录上限 100";
        return false;
    }
    std::sort(vLinks.begin(), vLinks.end(), [](const Json &jsLeft, const Json &jsRight) {
        const std::string strLeftType = stringOrEmpty(jsLeft, "type");
        const std::string strRightType = stringOrEmpty(jsRight, "type");
        if (strLeftType != strRightType) {
            return strLeftType < strRightType;
        }
        const std::string strLeftFrom = canonicalJson(jsLeft.at("from"));
        const std::string strRightFrom = canonicalJson(jsRight.at("from"));
        if (strLeftFrom != strRightFrom) {
            return strLeftFrom < strRightFrom;
        }
        const std::string strLeftTo = canonicalJson(jsLeft.at("to"));
        const std::string strRightTo = canonicalJson(jsRight.at("to"));
        if (strLeftTo != strRightTo) {
            return strLeftTo < strRightTo;
        }
        const std::string strLeftScope = stringOrEmpty(jsLeft, "scope");
        const std::string strRightScope = stringOrEmpty(jsRight, "scope");
        if (strLeftScope != strRightScope) {
            return strLeftScope < strRightScope;
        }
        return canonicalJson(jsLeft.at("input_roles")) < canonicalJson(jsRight.at("input_roles"));
    });
    std::vector<Json> vUniqueLinks;
    std::string strPrevious;
    for (const Json &jsLink : vLinks) {
        const std::string strKey = canonicalJson(jsLink);
        if (!vUniqueLinks.empty() && strKey == strPrevious) {
            continue;
        }
        vUniqueLinks.push_back(jsLink);
        strPrevious = strKey;
    }
    out.m_vLinks = Json(vUniqueLinks);

    std::vector<Json> vGaps;
    vGaps.reserve(out.m_vGaps.size());
    for (const Json &jsGap : out.m_vGaps) {
        std::string strField;
        std::string strReason;
        if (!checkExactFields(jsGap, {"field", "reason"}, {"field", "reason"}, "gap", strError) ||
            !readStringField(jsGap, "field", 1, kMaxFieldBytes, "gap", strField, strError) ||
            !readStringField(jsGap, "reason", 1, kMaxReasonBytes, "gap", strReason, strError)) {
            return false;
        }
        vGaps.push_back(jsGap);
    }
    if (vGaps.size() > kMaxGapsPerRecord) {
        strError = "缺口数量超过单记录上限";
        return false;
    }
    std::sort(vGaps.begin(), vGaps.end(), [](const Json &jsLeft, const Json &jsRight) {
        const std::string strLeftField = stringOrEmpty(jsLeft, "field");
        const std::string strRightField = stringOrEmpty(jsRight, "field");
        if (strLeftField != strRightField) {
            return strLeftField < strRightField;
        }
        return stringOrEmpty(jsLeft, "reason") < stringOrEmpty(jsRight, "reason");
    });
    std::vector<Json> vUniqueGaps;
    for (const Json &jsGap : vGaps) {
        if (!vUniqueGaps.empty() && canonicalJson(jsGap) == canonicalJson(vUniqueGaps.back())) {
            continue;
        }
        vUniqueGaps.push_back(jsGap);
    }
    out.m_vGaps = Json(vUniqueGaps);
    return true;
}

PayloadParser findParser(const std::string &strRecordType) {
    if (strRecordType == "episode_summary") {
        return parseEpisodeSummary;
    }
    if (strRecordType == "training_run") {
        return parseTrainingRun;
    }
    if (strRecordType == "checkpoint") {
        return parseCheckpoint;
    }
    if (strRecordType == "data_usage") {
        return parseDataUsage;
    }
    if (strRecordType == "evaluation") {
        return parseEvaluation;
    }
    if (strRecordType == "candidate") {
        return parseCandidate;
    }
    if (strRecordType == "model_release") {
        return parseModelRelease;
    }
    if (strRecordType == "model_adaptation") {
        return parseModelAdaptation;
    }
    if (strRecordType == "runtime_manifest") {
        return parseRuntimeManifest;
    }
    if (strRecordType == "deployment_event") {
        return parseDeploymentEvent;
    }
    // runtime_loaded 是 §5.3 兼容名，业务流归一为 runtime_event。
    if (strRecordType == "runtime_event" || strRecordType == "runtime_loaded") {
        return parseRuntimeEvent;
    }
    return nullptr;
}

}  // namespace

bool parseExternalRecord(const std::string &strRecordType, const Json &jsPayload,
                         const Json &jsIndexRecord, const ParseContext &ctx, ParsedRecord &out,
                         std::string &strErrorCode, std::string &strErrorMessage) {
    out = ParsedRecord{};
    strErrorCode.clear();
    strErrorMessage.clear();
    std::string strError;
    if (!copyIndexFields(strRecordType, jsIndexRecord, out, strError)) {
        strErrorCode = kCodeInvalidPayload;
        strErrorMessage = strError;
        return false;
    }
    const PayloadParser pParser = findParser(strRecordType);
    if (pParser == nullptr) {
        strErrorCode = kCodeUnsupportedParser;
        strErrorMessage = "未注册的外部记录类型：" + strRecordType;
        return false;
    }
    if (strRecordType == "runtime_loaded" && stringOrEmpty(jsPayload, "event_type") != "loaded") {
        strErrorCode = kCodeInvalidPayload;
        strErrorMessage = "runtime_loaded 只接受 event_type=loaded";
        return false;
    }
    if (!checkPayloadIndexAgreement(jsPayload, jsIndexRecord, strError)) {
        strErrorCode = kCodeInvalidPayload;
        strErrorMessage = strError;
        return false;
    }
    if (!pParser(jsPayload, jsIndexRecord, ctx, out, strError)) {
        strErrorCode = kCodeInvalidPayload;
        strErrorMessage = strError.empty() ? "payload 不满足外部记录字段契约" : strError;
        return false;
    }
    if (!finalizeRecord(out, strError)) {
        strErrorCode = kCodeInvalidPayload;
        strErrorMessage = strError;
        return false;
    }
    out.m_strRecordType = strRecordType;
    out.m_jsPayload = jsPayload;
    return true;
}

}  // namespace sp::engine::lineage
