/**
 * @file ai_task_store.cpp
 * @brief AI 辅助审核/标注任务的单窗口持久化原语实现（Pass-1，未接入公开服务）。
 *
 * 所有写入先在本文件内累积为 `MetaState::RawWrite`，最后只调用一次
 * `AiTaskStoreIo::writeBatch`（生产实现为 MetaState::applyBatch）。读取只经
 * `AiTaskStoreIo::read`（生产实现为 MetaState::getGeneric），不直接访问 RocksDB。
 */

#include "engine/ai_task_store.h"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "engine/ai_config.h"
#include "engine/keycodec.h"

namespace sp::engine::ai {
namespace {

constexpr char kTaskSchema[] = "sp_ai_task_v1";
// v2 在 v1 之上增加冻结执行描述符与规范摘要；旧记录一律按 v1 精确键集解码。
constexpr char kTaskSchemaV2[] = "sp_ai_task_v2";
constexpr char kWindowSchema[] = "sp_ai_window_v1";
constexpr char kCallSchema[] = "sp_ai_call_v1";
constexpr char kPinSchema[] = "sp_ai_pin_v1";
constexpr char kHistorySchema[] = "sp_ai_history_v1";
constexpr char kStoredResultSchema[] = "sp_ai_window_result_v1";

constexpr char kTaskStateQueued[] = "QUEUED";
constexpr char kTaskStateRunning[] = "RUNNING";
constexpr char kTaskStateSucceeded[] = "SUCCEEDED";
constexpr char kTaskStateFailed[] = "FAILED";
constexpr char kTaskStateExpired[] = "EXPIRED";

constexpr char kWindowStatePending[] = "PENDING";
constexpr char kWindowStateRunning[] = "RUNNING";
constexpr char kWindowStateSucceeded[] = "SUCCEEDED";
constexpr char kWindowStateRetryable[] = "RETRYABLE";
constexpr char kWindowStateInvalid[] = "INVALID";
constexpr char kWindowStateMissing[] = "MISSING";
constexpr char kWindowStateConflict[] = "CONFLICT";
constexpr char kWindowStateExpired[] = "EXPIRED";

constexpr char kKindAnnotation[] = "ANNOTATION_CANDIDATE";
constexpr char kKindQc[] = "QC_ADVISORY";

constexpr char kEventCreated[] = "task_created";
constexpr char kEventClaimed[] = "task_claimed";
constexpr char kEventCallAuthorized[] = "call_authorized";
constexpr char kEventWindowRecorded[] = "window_recorded";
constexpr char kEventTaskSucceeded[] = "task_succeeded";
constexpr char kEventTaskFailed[] = "task_failed";

struct TaskRecord {
    AiTaskSnapshot m_snapshot;
    std::string m_strLeaseDigest;
    std::int64_t m_i64LeaseExpiresMs = 0;
};

// 前向声明：冻结描述符的解析复用同一套闭键/身份校验，定义在文件后部的 parseTaskRecord 附近。
bool parseSource(const Json &jsSource, AiSourceRef &source);

/* ------------------------------------------------------------------------- */
/* 基础校验与键布局                                                          */
/* ------------------------------------------------------------------------- */

bool isBoundedText(const std::string &strValue, std::size_t nMaxBytes, bool bAllowSlash) {
    if (strValue.empty() || strValue.size() > nMaxBytes) return false;
    for (unsigned char byValue : strValue) {
        if (byValue < 0x20 || byValue == 0x7F) return false;
        if (!bAllowSlash && byValue == '/') return false;
    }
    return true;
}

bool isLowerHex(std::string_view vText, std::size_t nLength) {
    if (vText.size() != nLength) return false;
    for (char chValue : vText) {
        const bool bDigit = chValue >= '0' && chValue <= '9';
        const bool bLower = chValue >= 'a' && chValue <= 'f';
        if (!bDigit && !bLower) return false;
    }
    return true;
}

bool parseDecimalIndex(const std::string &strValue, std::uint64_t &u64Out) {
    if (strValue.empty() || strValue.size() > 20) return false;
    if (strValue.size() > 1 && strValue.front() == '0') return false;
    for (char chValue : strValue) {
        if (chValue < '0' || chValue > '9') return false;
    }
    u64Out = 0;
    const auto result = std::from_chars(strValue.data(), strValue.data() + strValue.size(),
                                        u64Out);
    return result.ec == std::errc() && result.ptr == strValue.data() + strValue.size();
}

bool isPositive(std::uint64_t u64Value) { return u64Value > 0; }

std::string keyTask(const std::string &strProjectId, const std::string &strTaskId) {
    return "ai/task/" + encodeSegment(strProjectId) + "/" + encodeSegment(strTaskId);
}

std::string keyWindow(const std::string &strProjectId, const std::string &strTaskId,
                      const std::string &strWindowId) {
    return "ai/window/" + encodeSegment(strProjectId) + "/" + encodeSegment(strTaskId) + "/" +
           encodeSegment(strWindowId);
}

std::string keyAttempt(const std::string &strProjectId, const std::string &strTaskId,
                       std::uint64_t u64Attempt) {
    return "ai/attempt/" + encodeSegment(strProjectId) + "/" + encodeSegment(strTaskId) + "/" +
           encodeUint64(u64Attempt);
}

std::string keyCall(const std::string &strProjectId, const std::string &strTaskId,
                    const std::string &strCallId) {
    return "ai/call/" + encodeSegment(strProjectId) + "/" + encodeSegment(strTaskId) + "/" +
           encodeSegment(strCallId);
}

std::string keyResult(const std::string &strProjectId, const std::string &strTaskId,
                      const std::string &strWindowId) {
    return "ai/result/" + encodeSegment(strProjectId) + "/" + encodeSegment(strTaskId) + "/" +
           encodeSegment(strWindowId);
}

std::string keyTombstone(const std::string &strProjectId, const std::string &strTaskId) {
    return "ai/tombstone/" + encodeSegment(strProjectId) + "/" + encodeSegment(strTaskId);
}

std::string keyPin(const std::string &strProjectId, const std::string &strPackageId,
                   std::uint64_t u64Version) {
    return "ai/pin/" + encodeSegment(strProjectId) + "/" + encodeSegment(strPackageId) + "/" +
           encodeUint64(u64Version);
}

std::string historyPrefix(const std::string &strProjectId, const std::string &strTaskId) {
    return "ai/history/" + encodeSegment(strProjectId) + "/" + encodeSegment(strTaskId) + "/";
}

std::string keyHistory(const std::string &strProjectId, const std::string &strTaskId,
                       std::uint64_t u64Seq) {
    return historyPrefix(strProjectId, strTaskId) + encodeUint64(u64Seq);
}

/* ------------------------------------------------------------------------- */
/* JSON 读取小工具（严格类型；未知字段由 checkFields 拒绝）                   */
/* ------------------------------------------------------------------------- */

bool jsonString(const Json &jsObject, const char *szKey, std::string &strOut) {
    const auto iter = jsObject.find(szKey);
    if (iter == jsObject.end() || !iter->is_string()) return false;
    strOut = iter->get<std::string>();
    return true;
}

bool jsonUint64(const Json &jsObject, const char *szKey, std::uint64_t &u64Out) {
    const auto iter = jsObject.find(szKey);
    if (iter == jsObject.end()) return false;
    if (iter->is_number_unsigned()) {
        u64Out = iter->get<std::uint64_t>();
        return true;
    }
    if (iter->is_number_integer()) {
        const std::int64_t i64Value = iter->get<std::int64_t>();
        if (i64Value < 0) return false;
        u64Out = static_cast<std::uint64_t>(i64Value);
        return true;
    }
    return false;
}

bool jsonInt64(const Json &jsObject, const char *szKey, std::int64_t &i64Out) {
    const auto iter = jsObject.find(szKey);
    if (iter == jsObject.end()) return false;
    if (iter->is_number_integer()) {
        i64Out = iter->get<std::int64_t>();
        return true;
    }
    if (iter->is_number_unsigned()) {
        const std::uint64_t u64Value = iter->get<std::uint64_t>();
        if (u64Value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            return false;
        }
        i64Out = static_cast<std::int64_t>(u64Value);
        return true;
    }
    return false;
}

bool jsonNullableString(const Json &jsObject, const char *szKey,
                        std::optional<std::string> &optOut) {
    const auto iter = jsObject.find(szKey);
    if (iter == jsObject.end()) return false;
    if (iter->is_null()) {
        optOut.reset();
        return true;
    }
    if (!iter->is_string()) return false;
    optOut = iter->get<std::string>();
    return true;
}

bool jsonNullableInt64(const Json &jsObject, const char *szKey, bool &bHas,
                       std::int64_t &i64Out) {
    const auto iter = jsObject.find(szKey);
    if (iter == jsObject.end()) return false;
    if (iter->is_null()) {
        bHas = false;
        i64Out = 0;
        return true;
    }
    bHas = true;
    if (iter->is_number_integer()) {
        i64Out = iter->get<std::int64_t>();
        return true;
    }
    if (iter->is_number_unsigned()) {
        const std::uint64_t u64Value = iter->get<std::uint64_t>();
        if (u64Value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            return false;
        }
        i64Out = static_cast<std::int64_t>(u64Value);
        return true;
    }
    return false;
}

bool parseStoredJson(const std::string &strValue, Json &jsOut) {
    try {
        jsOut = parseJsonStrict(strValue, "ai_task_store_record");
        return true;
    } catch (const std::exception &) {
        return false;
    }
}

template <typename T> bool fieldsOk(const Json &jsObject, const std::vector<std::string> &vKeys,
                                    const T &fnWhat) {
    (void)fnWhat;
    if (!jsObject.is_object()) return false;
    for (const std::string &strKey : vKeys) {
        if (!jsObject.contains(strKey)) return false;
    }
    return jsObject.size() == vKeys.size();
}

/* ------------------------------------------------------------------------- */
/* 编码                                                                      */
/* ------------------------------------------------------------------------- */

const char *taskKindCode(AiTaskKind eKind) {
    return eKind == AiTaskKind::kQcAdvisory ? kKindQc : kKindAnnotation;
}

const char *taskStateCode(AiTaskState eState) {
    switch (eState) {
        case AiTaskState::kQueued:
            return kTaskStateQueued;
        case AiTaskState::kRunning:
            return kTaskStateRunning;
        case AiTaskState::kSucceeded:
            return kTaskStateSucceeded;
        case AiTaskState::kFailed:
            return kTaskStateFailed;
        case AiTaskState::kExpired:
            return kTaskStateExpired;
    }
    return kTaskStateQueued;
}

const char *windowStateCode(AiWindowState eState) {
    switch (eState) {
        case AiWindowState::kPending:
            return kWindowStatePending;
        case AiWindowState::kRunning:
            return kWindowStateRunning;
        case AiWindowState::kSucceeded:
            return kWindowStateSucceeded;
        case AiWindowState::kRetryable:
            return kWindowStateRetryable;
        case AiWindowState::kInvalid:
            return kWindowStateInvalid;
        case AiWindowState::kMissing:
            return kWindowStateMissing;
        case AiWindowState::kConflict:
            return kWindowStateConflict;
        case AiWindowState::kExpired:
            return kWindowStateExpired;
    }
    return kWindowStatePending;
}

const char *outcomeCode(AiWindowOutcome eOutcome) {
    switch (eOutcome) {
        case AiWindowOutcome::kSucceeded:
            return "SUCCEEDED";
        case AiWindowOutcome::kRetryable:
            return "RETRYABLE";
        case AiWindowOutcome::kInvalid:
            return "INVALID";
        case AiWindowOutcome::kMissing:
            return "MISSING";
    }
    return "INVALID";
}

bool parseTaskKind(const std::string &strValue, AiTaskKind &eOut) {
    if (strValue == kKindAnnotation) {
        eOut = AiTaskKind::kAnnotationCandidate;
        return true;
    }
    if (strValue == kKindQc) {
        eOut = AiTaskKind::kQcAdvisory;
        return true;
    }
    return false;
}

bool parseTaskState(const std::string &strValue, AiTaskState &eOut) {
    if (strValue == kTaskStateQueued) {
        eOut = AiTaskState::kQueued;
        return true;
    }
    if (strValue == kTaskStateRunning) {
        eOut = AiTaskState::kRunning;
        return true;
    }
    if (strValue == kTaskStateSucceeded) {
        eOut = AiTaskState::kSucceeded;
        return true;
    }
    if (strValue == kTaskStateFailed) {
        eOut = AiTaskState::kFailed;
        return true;
    }
    if (strValue == kTaskStateExpired) {
        eOut = AiTaskState::kExpired;
        return true;
    }
    return false;
}

bool parseWindowState(const std::string &strValue, AiWindowState &eOut) {
    if (strValue == kWindowStatePending) {
        eOut = AiWindowState::kPending;
        return true;
    }
    if (strValue == kWindowStateRunning) {
        eOut = AiWindowState::kRunning;
        return true;
    }
    if (strValue == kWindowStateSucceeded) {
        eOut = AiWindowState::kSucceeded;
        return true;
    }
    if (strValue == kWindowStateRetryable) {
        eOut = AiWindowState::kRetryable;
        return true;
    }
    if (strValue == kWindowStateInvalid) {
        eOut = AiWindowState::kInvalid;
        return true;
    }
    if (strValue == kWindowStateMissing) {
        eOut = AiWindowState::kMissing;
        return true;
    }
    if (strValue == kWindowStateConflict) {
        eOut = AiWindowState::kConflict;
        return true;
    }
    if (strValue == kWindowStateExpired) {
        eOut = AiWindowState::kExpired;
        return true;
    }
    return false;
}

Json sourceJson(const AiSourceRef &source) {
    return Json{{"package_id", source.m_strPackageId},
                {"version", source.m_u64Version},
                {"manifest_digest", source.m_strManifestDigest}};
}

Json resultRefJson(const AiResultRef &ref) {
    return Json{{"package_id", ref.m_strPackageId},
                {"version", ref.m_u64Version},
                {"manifest_digest", ref.m_strManifestDigest},
                {"result_digest", ref.m_strResultDigest}};
}

Json targetJson(const AiTargetCommand &target) {
    if (target.m_eKind == AiTaskKind::kQcAdvisory) {
        return Json{
            {"kind", "qc"},
            {"submission_id", target.m_quality.m_strSubmissionId},
            {"annotation_digest", target.m_quality.m_strAnnotationDigest},
            {"round", target.m_quality.m_u64Round},
            {"qc_ref",
             Json{{"package_id", target.m_quality.m_qcRef.m_strPackageId},
                  {"version", target.m_quality.m_qcRef.m_u64Version},
                  {"manifest_digest", target.m_quality.m_qcRef.m_strManifestDigest},
                  {"annotation_digest", target.m_quality.m_qcRef.m_strAnnotationDigest},
                  {"rules_version", target.m_quality.m_qcRef.m_strRulesVersion},
                  {"report_sha256", target.m_quality.m_qcRef.m_strReportSha256.empty()
                                        ? Json(nullptr)
                                        : Json(target.m_quality.m_qcRef.m_strReportSha256)}}}};
    }
    const auto &ann = target.m_annotation;
    return Json{
        {"kind", "annotation"},
        {"base_submission_id",
         ann.m_optBaseSubmissionId.has_value() ? Json(*ann.m_optBaseSubmissionId) : Json(nullptr)},
        {"base_annotation_digest",
         ann.m_optBaseAnnotationDigest.has_value() ? Json(*ann.m_optBaseAnnotationDigest)
                                                   : Json(nullptr)},
        {"label_revision", ann.m_u64LabelRevision}};
}

bool targetEquals(const AiTargetCommand &lhs, const AiTargetCommand &rhs) {
    if (lhs.m_eKind != rhs.m_eKind) return false;
    if (lhs.m_eKind == AiTaskKind::kAnnotationCandidate) {
        return lhs.m_annotation.m_optBaseSubmissionId ==
                   rhs.m_annotation.m_optBaseSubmissionId &&
               lhs.m_annotation.m_optBaseAnnotationDigest ==
                   rhs.m_annotation.m_optBaseAnnotationDigest &&
               lhs.m_annotation.m_u64LabelRevision ==
                   rhs.m_annotation.m_u64LabelRevision;
    }
    return lhs.m_quality.m_strSubmissionId == rhs.m_quality.m_strSubmissionId &&
           lhs.m_quality.m_strAnnotationDigest == rhs.m_quality.m_strAnnotationDigest &&
           lhs.m_quality.m_u64Round == rhs.m_quality.m_u64Round &&
           lhs.m_quality.m_qcRef == rhs.m_quality.m_qcRef;
}

Json pinRefJson(const AiPinRef &ref) {
    return Json{{"kind", ref.m_strKind},
                {"task_id", ref.m_strTaskId},
                {"window_id", ref.m_strWindowId.empty() ? Json(nullptr)
                                                        : Json(ref.m_strWindowId)}};
}

bool pinRefLess(const AiPinRef &lhs, const AiPinRef &rhs) {
    if (lhs.m_strKind != rhs.m_strKind) return lhs.m_strKind < rhs.m_strKind;
    if (lhs.m_strTaskId != rhs.m_strTaskId) return lhs.m_strTaskId < rhs.m_strTaskId;
    return lhs.m_strWindowId < rhs.m_strWindowId;
}

Json qcSegmentJson(const AiQcSegment &segment) {
    return Json{{"event_id", segment.m_strEventId},
                {"start_us", segment.m_u64StartUs},
                {"end_us", segment.m_u64EndUs}};
}

Json qcSegmentsJson(const std::vector<AiQcSegment> &vSegments) {
    Json js = Json::array();
    for (const AiQcSegment &segment : vSegments) js.push_back(qcSegmentJson(segment));
    return js;
}

Json qcAnnotationJson(const AiTaskSnapshot &snap) {
    if (snap.m_strQcAnnotationBlobId.empty() && snap.m_strQcAnnotationPath.empty() &&
        snap.m_strQcAnnotationSha256.empty()) {
        return nullptr;
    }
    return Json{{"blob_id", snap.m_strQcAnnotationBlobId},
                {"path", snap.m_strQcAnnotationPath},
                {"sha256", snap.m_strQcAnnotationSha256}};
}

// ---- cv29 冻结执行描述符（与 worker ai_task_plan.py 闭键契约逐字对齐） ----

bool isDescriptorIdentity(const std::string &strValue, std::size_t nMaxBytes) {
    if (!isBoundedText(strValue, nMaxBytes, false)) return false;
    return strValue.find(':') == std::string::npos &&
           strValue.find('?') == std::string::npos &&
           strValue.find('#') == std::string::npos &&
           strValue.find('\\') == std::string::npos &&
           strValue.find("..") == std::string::npos &&
           strValue.find("://") == std::string::npos;
}

bool isSafeRelativePath(const std::string &strValue, std::size_t nMaxBytes) {
    if (strValue.empty() || strValue.size() > nMaxBytes) return false;
    if (strValue.front() == '/' || strValue.front() == '\\') return false;
    if (strValue.find('\\') != std::string::npos ||
        strValue.find("://") != std::string::npos) {
        return false;
    }
    for (unsigned char byValue : strValue) {
        if (byValue < 0x20 || byValue > 0x7E) return false;
    }
    std::size_t nStart = 0;
    while (nStart <= strValue.size()) {
        const std::size_t nSlash = strValue.find('/', nStart);
        const std::string strPart =
            strValue.substr(nStart, nSlash == std::string::npos ? std::string::npos
                                                                : nSlash - nStart);
        if (strPart.empty() || strPart == "." || strPart == "..") return false;
        if (nSlash == std::string::npos) break;
        nStart = nSlash + 1;
    }
    return true;
}

bool isValidUtf8(const std::string &strValue) {
    std::size_t nIndex = 0;
    while (nIndex < strValue.size()) {
        const unsigned char byFirst = static_cast<unsigned char>(strValue[nIndex]);
        std::size_t nLength = 0;
        std::uint32_t u32Code = 0;
        if (byFirst < 0x80) {
            nLength = 1;
            u32Code = byFirst;
        } else if ((byFirst & 0xE0) == 0xC0) {
            nLength = 2;
            u32Code = byFirst & 0x1F;
        } else if ((byFirst & 0xF0) == 0xE0) {
            nLength = 3;
            u32Code = byFirst & 0x0F;
        } else if ((byFirst & 0xF8) == 0xF0) {
            nLength = 4;
            u32Code = byFirst & 0x07;
        } else {
            return false;
        }
        if (nIndex + nLength > strValue.size()) return false;
        for (std::size_t nOffset = 1; nOffset < nLength; ++nOffset) {
            const unsigned char byNext =
                static_cast<unsigned char>(strValue[nIndex + nOffset]);
            if ((byNext & 0xC0) != 0x80) return false;
            u32Code = (u32Code << 6) | (byNext & 0x3F);
        }
        if ((nLength == 2 && u32Code < 0x80) || (nLength == 3 && u32Code < 0x800) ||
            (nLength == 4 && u32Code < 0x10000) || u32Code > 0x10FFFF ||
            (u32Code >= 0xD800 && u32Code <= 0xDFFF)) {
            return false;
        }
        nIndex += nLength;
    }
    return true;
}

bool isLabelDisplayName(const std::string &strValue) {
    if (strValue.empty() || strValue.size() > 128 || !isValidUtf8(strValue)) return false;
    for (unsigned char byValue : strValue) {
        if (byValue < 0x20 || byValue == 0x7F) return false;
    }
    return true;
}

bool isObjectIdText(const std::string &strValue) {
    if (strValue.empty() || strValue.size() > 64) return false;
    for (char chValue : strValue) {
        const bool bAlnum = (chValue >= 'a' && chValue <= 'z') ||
                            (chValue >= 'A' && chValue <= 'Z') ||
                            (chValue >= '0' && chValue <= '9');
        if (!bAlnum && chValue != '_' && chValue != '.' && chValue != ':' &&
            chValue != '-') {
            return false;
        }
    }
    return true;
}

bool isFrozenArm(const std::string &strValue) {
    return strValue == "left" || strValue == "right" || strValue == "both";
}

bool isSafeDoubleTemperature(const Json &jsValue) {
    if (jsValue.is_null()) return true;
    if (!jsValue.is_number()) return false;
    const double dValue = jsValue.get<double>();
    return std::isfinite(dValue) && dValue >= 0.0 && dValue <= 2.0;
}

std::vector<std::string> sortedUniqueIds(const std::vector<std::string> &vInput,
                                         bool &bOk) {
    std::set<std::string> setIds;
    std::vector<std::string> vOut;
    for (const std::string &strId : vInput) {
        if (!isAiStoreId(strId) || !setIds.insert(strId).second) {
            bOk = false;
            return {};
        }
        vOut.push_back(strId);
    }
    std::sort(vOut.begin(), vOut.end());
    return vOut;
}

Json frozenSegmentsJson(const std::vector<AiFrozenQcSegment> &vSegments) {
    Json js = Json::array();
    for (const AiFrozenQcSegment &segment : vSegments) {
        js.push_back(Json{
            {"event_id", segment.m_strEventId},
            {"kind", segment.m_strKind},
            {"label_id", segment.m_strLabelId},
            {"label_name", segment.m_strLabelName},
            {"start_us", segment.m_u64StartUs},
            {"end_us", segment.m_u64EndUs},
            {"attrs", Json{{"arm", segment.m_optArm.has_value()
                                       ? Json(*segment.m_optArm)
                                       : Json(nullptr)},
                           {"object_id", segment.m_optObjectId.has_value()
                                             ? Json(*segment.m_optObjectId)
                                             : Json(nullptr)}}}});
    }
    return js;
}

const std::vector<std::string> kExecutionKeys = {
    "task_id", "window_id", "task_kind", "episode_id", "start_us", "end_us",
    "source", "preview", "preview_source_version", "preview_index", "camera",
    "input_manifest_digest", "workspace_raw_digest", "model_profile",
    "labels", "label_names", "arms", "qc_segments", "qc_annotation"};
// 同步整集描述符把单相机 `camera` 替换为三路 `cameras`；旧键集与摘要不变。
const std::vector<std::string> kExecutionKeysSync = {
    "task_id", "window_id", "task_kind", "episode_id", "start_us", "end_us",
    "source", "preview", "preview_source_version", "preview_index", "cameras",
    "input_manifest_digest", "workspace_raw_digest", "model_profile",
    "labels", "label_names", "arms", "qc_segments", "qc_annotation"};
const std::vector<std::string> kModelProfileKeys = {
    "protocol", "output_mode", "base_url", "model", "expected_response_model",
    "max_output_tokens", "temperature", "chat_token_field"};
const std::vector<std::string> kQcSegmentKeys = {
    "event_id", "kind", "label_id", "label_name", "start_us", "end_us", "attrs"};

Json frozenQcAnnotationJson(const std::optional<AiFrozenQcAnnotation> &optAnnotation) {
    if (!optAnnotation.has_value()) return nullptr;
    return Json{{"path", optAnnotation->m_strPath},
                {"blob_id", optAnnotation->m_strBlobId},
                {"sha256", optAnnotation->m_strSha256}};
}

Json frozenCameraJson(const AiFrozenCameraRef &camera) {
    return Json{{"camera_key", camera.m_strCameraKey},
                {"preview_blob_id", camera.m_strPreviewBlobId},
                {"preview_sha256", camera.m_strPreviewSha256}};
}

}  // namespace

Json aiFrozenDescriptorJson(const AiFrozenExecutionDescriptor &descriptor) {
    Json jsLabelNames = Json::object();
    for (const auto &[strId, strName] : descriptor.m_vLabelNames) {
        jsLabelNames[strId] = strName;
    }
    Json jsSegments = frozenSegmentsJson(descriptor.m_vQcSegments);
    Json jsModel = {
        {"protocol", descriptor.m_model.m_strProtocol},
        {"output_mode", descriptor.m_model.m_strOutputMode},
        {"base_url", descriptor.m_model.m_strBaseUrl},
        {"model", descriptor.m_model.m_strModel},
        {"expected_response_model", descriptor.m_model.m_strExpectedResponseModel},
        {"max_output_tokens", descriptor.m_model.m_u64MaxOutputTokens},
        {"temperature", descriptor.m_model.m_optTemperature.has_value()
                            ? Json(*descriptor.m_model.m_optTemperature)
                            : Json(nullptr)},
        {"chat_token_field", descriptor.m_model.m_strChatTokenField}};
    Json js = Json{
        {"task_id", descriptor.m_strTaskId},
        {"window_id", descriptor.m_strWindowId},
        {"task_kind", taskKindCode(descriptor.m_eKind)},
        {"episode_id", descriptor.m_strEpisodeId},
        {"start_us", descriptor.m_u64StartUs},
        {"end_us", descriptor.m_u64EndUs},
        {"source", Json{{"package_id", descriptor.m_source.m_strPackageId},
                        {"version", descriptor.m_source.m_u64Version},
                        {"manifest_digest", descriptor.m_source.m_strManifestDigest}}},
        {"preview", Json{{"package_id", descriptor.m_preview.m_strPackageId},
                         {"version", descriptor.m_preview.m_u64Version},
                         {"manifest_digest", descriptor.m_preview.m_strManifestDigest}}},
        {"preview_source_version", descriptor.m_u64PreviewSourceVersion},
        {"preview_index", Json{{"blob_id", descriptor.m_previewIndex.m_strBlobId},
                               {"sha256", descriptor.m_previewIndex.m_strSha256}}},
        {"input_manifest_digest", descriptor.m_strInputManifestDigest},
        {"workspace_raw_digest", descriptor.m_strWorkspaceRawDigest},
        {"model_profile", std::move(jsModel)},
        {"labels", Json{{"interval", Json(descriptor.m_vIntervalLabelIds)},
                        {"point", Json(descriptor.m_vPointLabelIds)}}},
        {"label_names", std::move(jsLabelNames)},
        {"arms", Json(descriptor.m_vArms)},
        {"qc_segments", std::move(jsSegments)},
        {"qc_annotation", frozenQcAnnotationJson(descriptor.m_optQcAnnotation)}};
    if (descriptor.m_vCameras.empty()) {
        js["camera"] = frozenCameraJson(descriptor.m_camera);
    } else {
        Json jsCameras = Json::array();
        for (const AiFrozenCameraRef &camera : descriptor.m_vCameras) {
            jsCameras.push_back(frozenCameraJson(camera));
        }
        js["cameras"] = std::move(jsCameras);
    }
    return js;
}

bool aiFrozenDescriptorIsSync(const AiFrozenExecutionDescriptor &descriptor) {
    return !descriptor.m_vCameras.empty();
}

std::string aiFrozenDescriptorDigest(const AiFrozenExecutionDescriptor &descriptor) {
    return jsonDigest(aiFrozenDescriptorJson(descriptor));
}

bool validateAiFrozenDescriptor(const AiFrozenExecutionDescriptor &descriptor,
                                std::string &strMessage) {
    auto fail = [&strMessage](const char *szMessage) {
        strMessage = szMessage;
        return false;
    };
    if (!isAiStoreId(descriptor.m_strTaskId) ||
        !isAiStoreId(descriptor.m_strWindowId)) {
        return fail("descriptor: task/window id 非法");
    }
    if (descriptor.m_eKind != AiTaskKind::kAnnotationCandidate &&
        descriptor.m_eKind != AiTaskKind::kQcAdvisory) {
        return fail("descriptor: task_kind 非法");
    }
    std::uint64_t u64Episode = 0;
    if (!parseDecimalIndex(descriptor.m_strEpisodeId, u64Episode)) {
        return fail("descriptor: episode_id 非法");
    }
    if (descriptor.m_u64StartUs >= descriptor.m_u64EndUs ||
        descriptor.m_u64EndUs > kAiTaskStoreMaxEpisodeDurationUs ||
        descriptor.m_u64EndUs - descriptor.m_u64StartUs >
            kAiTaskStoreMaxWindowDurationUs) {
        return fail("descriptor: 窗口越界");
    }
    if (!isDescriptorIdentity(descriptor.m_source.m_strPackageId, 128) ||
        !isPositive(descriptor.m_source.m_u64Version) ||
        !isAiStoreDigest(descriptor.m_source.m_strManifestDigest)) {
        return fail("descriptor: source 身份非法");
    }
    if (!isDescriptorIdentity(descriptor.m_preview.m_strPackageId, 128) ||
        !isPositive(descriptor.m_preview.m_u64Version) ||
        !isAiStoreDigest(descriptor.m_preview.m_strManifestDigest)) {
        return fail("descriptor: preview 身份非法");
    }
    if (!isPositive(descriptor.m_u64PreviewSourceVersion) ||
        descriptor.m_u64PreviewSourceVersion >
            static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return fail("descriptor: preview_source_version 非法");
    }
    if (!isAiStoreId(descriptor.m_previewIndex.m_strBlobId) ||
        !isAiStoreDigest(descriptor.m_previewIndex.m_strSha256)) {
        return fail("descriptor: preview_index 身份非法");
    }
    auto cameraOk = [](const AiFrozenCameraRef &camera) {
        return isDescriptorIdentity(camera.m_strCameraKey, 64) &&
               isAiStoreId(camera.m_strPreviewBlobId) &&
               isAiStoreDigest(camera.m_strPreviewSha256);
    };
    if (descriptor.m_vCameras.empty()) {
        if (!cameraOk(descriptor.m_camera)) {
            return fail("descriptor: camera 身份非法");
        }
    } else {
        if (descriptor.m_vCameras.size() != kAiFrozenSyncCameraCount) {
            return fail("descriptor: cameras 必须恰好三路");
        }
        std::set<std::string> setCameraKeys;
        std::set<std::string> setCameraBlobIds;
        for (const AiFrozenCameraRef &camera : descriptor.m_vCameras) {
            if (!cameraOk(camera) ||
                !setCameraKeys.insert(camera.m_strCameraKey).second ||
                !setCameraBlobIds.insert(camera.m_strPreviewBlobId).second ||
                camera.m_strPreviewBlobId ==
                    descriptor.m_previewIndex.m_strBlobId) {
                return fail("descriptor: cameras 身份非法、重复或复用了预览索引 Blob");
            }
        }
        if (descriptor.m_camera.m_strCameraKey.empty() == false ||
            descriptor.m_camera.m_strPreviewBlobId.empty() == false ||
            descriptor.m_camera.m_strPreviewSha256.empty() == false) {
            return fail("descriptor: 同步描述符不得同时携带单相机");
        }
    }
    if (!isAiStoreDigest(descriptor.m_strInputManifestDigest) ||
        !isAiStoreDigest(descriptor.m_strWorkspaceRawDigest)) {
        return fail("descriptor: 摘要非法");
    }
    const AiFrozenModelProfile &model = descriptor.m_model;
    if (model.m_strProtocol != "openai_response" &&
        model.m_strProtocol != "chat_completions") {
        return fail("descriptor: protocol 非法");
    }
    if (!isSupportedOpenAiOutputMode(model.m_strOutputMode)) {
        return fail("descriptor: output_mode 非法");
    }
    if (model.m_strBaseUrl != kOpenAiCanonicalBaseUrl &&
        model.m_strBaseUrl != kOpenAiNamedBaseUrl) {
        return fail("descriptor: base_url 非法");
    }
    auto modelNameOk = [](const std::string &strName) {
        if (!isBoundedText(strName, kOpenAiModelMaxBytes, false)) return false;
        std::string strLower = strName;
        for (char &chValue : strLower) {
            chValue = static_cast<char>(std::tolower(static_cast<unsigned char>(chValue)));
        }
        return strLower.find("latest") == std::string::npos;
    };
    if (!modelNameOk(model.m_strModel) || !modelNameOk(model.m_strExpectedResponseModel)) {
        return fail("descriptor: model 名称非法");
    }
    if (model.m_u64MaxOutputTokens == 0 || model.m_u64MaxOutputTokens > 32768) {
        return fail("descriptor: max_output_tokens 越界");
    }
    if (model.m_optTemperature.has_value() &&
        !(std::isfinite(*model.m_optTemperature) && *model.m_optTemperature >= 0.0 &&
          *model.m_optTemperature <= 2.0)) {
        return fail("descriptor: temperature 越界");
    }
    if (model.m_strChatTokenField != kOpenAiChatTokenFieldMaxTokens &&
        model.m_strChatTokenField != kOpenAiChatTokenFieldMaxCompletionTokens) {
        return fail("descriptor: chat_token_field 非法");
    }
    if (model.m_strProtocol == kOpenAiChatCompletionsProtocol &&
        model.m_strBaseUrl == kOpenAiNamedBaseUrl &&
        model.m_strChatTokenField != kOpenAiChatTokenFieldMaxTokens) {
        return fail("descriptor: R4 Chat 必须使用 max_tokens");
    }

    bool bIdsOk = true;
    const std::vector<std::string> vInterval =
        sortedUniqueIds(descriptor.m_vIntervalLabelIds, bIdsOk);
    if (!bIdsOk) return fail("descriptor: interval label id 非法");
    const std::vector<std::string> vPoint =
        sortedUniqueIds(descriptor.m_vPointLabelIds, bIdsOk);
    if (!bIdsOk) return fail("descriptor: point label id 非法");
    std::set<std::string> setUnion(vInterval.begin(), vInterval.end());
    setUnion.insert(vPoint.begin(), vPoint.end());

    std::map<std::string, std::string> mapNames;
    for (const auto &[strId, strName] : descriptor.m_vLabelNames) {
        if (!isAiStoreId(strId) || !isLabelDisplayName(strName) ||
            !mapNames.emplace(strId, strName).second) {
            return fail("descriptor: label_names 非法");
        }
    }
    if (mapNames.size() != setUnion.size()) {
        return fail("descriptor: label_names 未精确覆盖标签 ID");
    }
    for (const std::string &strId : setUnion) {
        if (mapNames.find(strId) == mapNames.end()) {
            return fail("descriptor: label_names 缺少标签 ID");
        }
    }

    std::set<std::string> setArms;
    for (const std::string &strArm : descriptor.m_vArms) {
        if (!isFrozenArm(strArm) || !setArms.insert(strArm).second) {
            return fail("descriptor: arms 非法");
        }
    }

    std::set<std::string> setEventIds;
    for (const AiFrozenQcSegment &segment : descriptor.m_vQcSegments) {
        if (!isAiStoreId(segment.m_strEventId) ||
            !setEventIds.insert(segment.m_strEventId).second) {
            return fail("descriptor: qc segment 事件 ID 非法或重复");
        }
        if (segment.m_strKind != "interval" && segment.m_strKind != "point") {
            return fail("descriptor: qc segment kind 非法");
        }
        if (!isAiStoreId(segment.m_strLabelId) || !isLabelDisplayName(segment.m_strLabelName)) {
            return fail("descriptor: qc segment 标签非法");
        }
        if (segment.m_strKind == "interval" && segment.m_u64StartUs >= segment.m_u64EndUs) {
            return fail("descriptor: interval segment 时间非法");
        }
        if (segment.m_strKind == "point" && segment.m_u64StartUs != segment.m_u64EndUs) {
            return fail("descriptor: point segment 时间非法");
        }
        if (segment.m_u64StartUs < descriptor.m_u64StartUs ||
            segment.m_u64EndUs > descriptor.m_u64EndUs) {
            return fail("descriptor: qc segment 不在窗口内");
        }
        if (segment.m_optArm.has_value() && !isFrozenArm(*segment.m_optArm)) {
            return fail("descriptor: qc segment arm 非法");
        }
        if (segment.m_optObjectId.has_value() && !isObjectIdText(*segment.m_optObjectId)) {
            return fail("descriptor: qc segment object_id 非法");
        }
    }
    if (descriptor.m_vQcSegments.size() > kAiTaskStoreMaxQcSegments) {
        return fail("descriptor: qc segment 超过上限");
    }
    if (descriptor.m_optQcAnnotation.has_value() &&
        (!isSafeRelativePath(descriptor.m_optQcAnnotation->m_strPath, 512) ||
         !isAiStoreId(descriptor.m_optQcAnnotation->m_strBlobId) ||
         !isAiStoreDigest(descriptor.m_optQcAnnotation->m_strSha256))) {
        return fail("descriptor: qc_annotation 非法");
    }

    if (descriptor.m_eKind == AiTaskKind::kAnnotationCandidate) {
        if (!descriptor.m_vCameras.empty()) {
            return fail("descriptor: 标注任务不得使用同步相机组");
        }
        // 标签白名单可为空（未提升 clip 标签以 note 表达）；arms 仍必须非空。
        if (descriptor.m_vArms.empty()) {
            return fail("descriptor: 标注任务缺少 arms");
        }
        if (!descriptor.m_vQcSegments.empty() || descriptor.m_optQcAnnotation.has_value()) {
            return fail("descriptor: 标注任务不得携带 QC 段/工件");
        }
    } else {
        if (!setUnion.empty() || !descriptor.m_vArms.empty()) {
            return fail("descriptor: QC 任务不得携带标注标签/arms");
        }
        if (descriptor.m_vQcSegments.empty() || !descriptor.m_optQcAnnotation.has_value()) {
            return fail("descriptor: QC 任务缺少段或工件");
        }
    }
    return true;
}

bool parseAiFrozenDescriptorJson(const Json &jsDescriptor,
                                 AiFrozenExecutionDescriptor &descriptor) {
    const bool bSyncShape =
        jsDescriptor.is_object() && jsDescriptor.contains("cameras") &&
        !jsDescriptor.contains("camera");
    if (!fieldsOk(jsDescriptor, bSyncShape ? kExecutionKeysSync : kExecutionKeys, nullptr)) {
        return false;
    }
    AiFrozenExecutionDescriptor out;
    std::string strKind;
    if (!jsonString(jsDescriptor, "task_id", out.m_strTaskId) ||
        !jsonString(jsDescriptor, "window_id", out.m_strWindowId) ||
        !jsonString(jsDescriptor, "task_kind", strKind) ||
        !parseTaskKind(strKind, out.m_eKind) ||
        !jsonString(jsDescriptor, "episode_id", out.m_strEpisodeId) ||
        !jsonUint64(jsDescriptor, "start_us", out.m_u64StartUs) ||
        !jsonUint64(jsDescriptor, "end_us", out.m_u64EndUs)) {
        return false;
    }
    const auto iterSource = jsDescriptor.find("source");
    if (iterSource == jsDescriptor.end() || !parseSource(*iterSource, out.m_source)) {
        return false;
    }
    const auto iterPreview = jsDescriptor.find("preview");
    if (iterPreview == jsDescriptor.end() ||
        !fieldsOk(*iterPreview, {"package_id", "version", "manifest_digest"}, nullptr) ||
        !jsonString(*iterPreview, "package_id", out.m_preview.m_strPackageId) ||
        !jsonUint64(*iterPreview, "version", out.m_preview.m_u64Version) ||
        !jsonString(*iterPreview, "manifest_digest", out.m_preview.m_strManifestDigest) ||
        !jsonUint64(jsDescriptor, "preview_source_version", out.m_u64PreviewSourceVersion)) {
        return false;
    }
    const auto iterIndex = jsDescriptor.find("preview_index");
    if (iterIndex == jsDescriptor.end() ||
        !fieldsOk(*iterIndex, {"blob_id", "sha256"}, nullptr) ||
        !jsonString(*iterIndex, "blob_id", out.m_previewIndex.m_strBlobId) ||
        !jsonString(*iterIndex, "sha256", out.m_previewIndex.m_strSha256)) {
        return false;
    }
    if (bSyncShape) {
        const auto iterCameras = jsDescriptor.find("cameras");
        if (iterCameras == jsDescriptor.end() || !iterCameras->is_array()) return false;
        for (const Json &jsCamera : *iterCameras) {
            if (!fieldsOk(jsCamera, {"camera_key", "preview_blob_id", "preview_sha256"},
                          nullptr)) {
                return false;
            }
            AiFrozenCameraRef camera;
            if (!jsonString(jsCamera, "camera_key", camera.m_strCameraKey) ||
                !jsonString(jsCamera, "preview_blob_id", camera.m_strPreviewBlobId) ||
                !jsonString(jsCamera, "preview_sha256", camera.m_strPreviewSha256)) {
                return false;
            }
            out.m_vCameras.push_back(std::move(camera));
        }
    } else {
        const auto iterCamera = jsDescriptor.find("camera");
        if (iterCamera == jsDescriptor.end() ||
            !fieldsOk(*iterCamera, {"camera_key", "preview_blob_id", "preview_sha256"},
                      nullptr) ||
            !jsonString(*iterCamera, "camera_key", out.m_camera.m_strCameraKey) ||
            !jsonString(*iterCamera, "preview_blob_id", out.m_camera.m_strPreviewBlobId) ||
            !jsonString(*iterCamera, "preview_sha256", out.m_camera.m_strPreviewSha256)) {
            return false;
        }
    }
    if (!jsonString(jsDescriptor, "input_manifest_digest", out.m_strInputManifestDigest) ||
        !jsonString(jsDescriptor, "workspace_raw_digest", out.m_strWorkspaceRawDigest)) {
        return false;
    }
    const auto iterModel = jsDescriptor.find("model_profile");
    if (iterModel == jsDescriptor.end() ||
        !fieldsOk(*iterModel, kModelProfileKeys, nullptr) ||
        !jsonString(*iterModel, "protocol", out.m_model.m_strProtocol) ||
        !jsonString(*iterModel, "output_mode", out.m_model.m_strOutputMode) ||
        !jsonString(*iterModel, "base_url", out.m_model.m_strBaseUrl) ||
        !jsonString(*iterModel, "model", out.m_model.m_strModel) ||
        !jsonString(*iterModel, "expected_response_model",
                    out.m_model.m_strExpectedResponseModel) ||
        !jsonUint64(*iterModel, "max_output_tokens", out.m_model.m_u64MaxOutputTokens) ||
        !jsonString(*iterModel, "chat_token_field", out.m_model.m_strChatTokenField)) {
        return false;
    }
    const auto iterTemperature = iterModel->find("temperature");
    if (iterTemperature == iterModel->end() || !isSafeDoubleTemperature(*iterTemperature)) {
        return false;
    }
    if (!iterTemperature->is_null()) {
        out.m_model.m_optTemperature = iterTemperature->get<double>();
    }
    const auto iterLabels = jsDescriptor.find("labels");
    const auto iterNames = jsDescriptor.find("label_names");
    const auto iterArms = jsDescriptor.find("arms");
    const auto iterSegments = jsDescriptor.find("qc_segments");
    const auto iterQcAnnotation = jsDescriptor.find("qc_annotation");
    if (iterLabels == jsDescriptor.end() || !iterLabels->is_object() ||
        !fieldsOk(*iterLabels, {"interval", "point"}, nullptr) ||
        iterNames == jsDescriptor.end() || !iterNames->is_object() ||
        iterArms == jsDescriptor.end() || !iterArms->is_array() ||
        iterSegments == jsDescriptor.end() || !iterSegments->is_array() ||
        iterQcAnnotation == jsDescriptor.end()) {
        return false;
    }
    auto parseIdArray = [](const Json &jsArray, std::vector<std::string> &vOut) {
        if (!jsArray.is_array()) return false;
        vOut.clear();
        for (const Json &jsItem : jsArray) {
            if (!jsItem.is_string()) return false;
            vOut.push_back(jsItem.get<std::string>());
        }
        return true;
    };
    if (!parseIdArray(*iterLabels->find("interval"), out.m_vIntervalLabelIds) ||
        !parseIdArray(*iterLabels->find("point"), out.m_vPointLabelIds) ||
        !parseIdArray(*iterArms, out.m_vArms)) {
        return false;
    }
    for (const auto &item : iterNames->items()) {
        if (!item.value().is_string()) return false;
        out.m_vLabelNames.emplace_back(item.key(), item.value().get<std::string>());
    }
    std::sort(out.m_vLabelNames.begin(), out.m_vLabelNames.end());
    for (const Json &jsSegment : *iterSegments) {
        if (!fieldsOk(jsSegment, kQcSegmentKeys, nullptr)) return false;
        AiFrozenQcSegment segment;
        if (!jsonString(jsSegment, "event_id", segment.m_strEventId) ||
            !jsonString(jsSegment, "kind", segment.m_strKind) ||
            !jsonString(jsSegment, "label_id", segment.m_strLabelId) ||
            !jsonString(jsSegment, "label_name", segment.m_strLabelName) ||
            !jsonUint64(jsSegment, "start_us", segment.m_u64StartUs) ||
            !jsonUint64(jsSegment, "end_us", segment.m_u64EndUs)) {
            return false;
        }
        const auto iterAttrs = jsSegment.find("attrs");
        if (iterAttrs == jsSegment.end() ||
            !fieldsOk(*iterAttrs, {"arm", "object_id"}, nullptr) ||
            !jsonNullableString(*iterAttrs, "arm", segment.m_optArm) ||
            !jsonNullableString(*iterAttrs, "object_id", segment.m_optObjectId)) {
            return false;
        }
        out.m_vQcSegments.push_back(std::move(segment));
    }
    if (iterQcAnnotation->is_null()) {
        out.m_optQcAnnotation.reset();
    } else {
        if (!fieldsOk(*iterQcAnnotation, {"path", "blob_id", "sha256"}, nullptr)) {
            return false;
        }
        AiFrozenQcAnnotation annotation;
        if (!jsonString(*iterQcAnnotation, "path", annotation.m_strPath) ||
            !jsonString(*iterQcAnnotation, "blob_id", annotation.m_strBlobId) ||
            !jsonString(*iterQcAnnotation, "sha256", annotation.m_strSha256)) {
            return false;
        }
        out.m_optQcAnnotation = std::move(annotation);
    }
    std::string strMessage;
    if (!validateAiFrozenDescriptor(out, strMessage)) return false;
    descriptor = std::move(out);
    return true;
}

namespace {

std::string encodeTask(const TaskRecord &record) {    const AiTaskSnapshot &snap = record.m_snapshot;
    Json js{{"schema", kTaskSchema},
            {"project_id", snap.m_strProjectId},
            {"task_id", snap.m_strTaskId},
            {"window_id", snap.m_strWindowId},
            {"kind", taskKindCode(snap.m_eKind)},
            {"state", taskStateCode(snap.m_eState)},
            {"source", sourceJson(snap.m_source)},
            {"input_manifest_digest", snap.m_strInputManifestDigest},
            {"preview", Json{{"package_id", snap.m_strPreviewPackageId},
                             {"version", snap.m_u64PreviewVersion},
                             {"manifest_digest", snap.m_strPreviewManifestDigest}}},
            {"episode_id", snap.m_strEpisodeId},
            {"start_us", snap.m_u64StartUs},
            {"end_us", snap.m_u64EndUs},
            {"target", targetJson(snap.m_target)},
            {"model_profile",
             Json{{"id", snap.m_strModelProfileId},
                  {"revision", snap.m_u64ModelProfileRevision}}},
            {"prompt", Json{{"id", snap.m_strPromptId}, {"revision", snap.m_u64PromptRevision}}},
            {"service_config_digest", snap.m_strServiceConfigDigest},
            {"request_parameters_digest", snap.m_strRequestParametersDigest},
            {"consent_digest", snap.m_strConsentDigest},
            {"qc_annotation", qcAnnotationJson(snap)},
            {"qc_segments", qcSegmentsJson(snap.m_vQcSegments)},
            {"created_by", snap.m_strCreatedBy},
            {"created_at_ms", snap.m_i64CreatedAtMs},
            {"attempt", snap.m_u64Attempt},
            {"max_attempts", snap.m_u64MaxAttempts},
            {"calls_used", snap.m_u64CallsUsed},
            {"max_http_calls", snap.m_u64MaxHttpCalls},
            {"owner_user_id", snap.m_strOwnerUserId},
            {"lease_digest", record.m_strLeaseDigest},
            {"lease_expires_ms", record.m_i64LeaseExpiresMs},
            {"started_at_ms",
             snap.m_bHasStartedAt ? Json(snap.m_i64StartedAtMs) : Json(nullptr)},
            {"completed_at_ms",
             snap.m_bHasCompletedAt ? Json(snap.m_i64CompletedAtMs) : Json(nullptr)},
            {"revision", snap.m_u64Revision},
            {"history_seq", snap.m_u64HistorySeq},
            {"expires_at_ms", snap.m_i64ExpiresAtMs},
            {"retain_until_ms", snap.m_i64RetainUntilMs}};
    if (snap.m_optFrozenDescriptor.has_value()) {
        js["schema"] = kTaskSchemaV2;
        js["frozen_descriptor"] = aiFrozenDescriptorJson(*snap.m_optFrozenDescriptor);
        js["frozen_descriptor_digest"] =
            aiFrozenDescriptorDigest(*snap.m_optFrozenDescriptor);
    }
    return canonicalJson(js);
}

std::string encodeWindow(const AiWindowSnapshot &window) {
    Json js{{"schema", kWindowSchema},
            {"project_id", window.m_strProjectId},
            {"task_id", window.m_strTaskId},
            {"window_id", window.m_strWindowId},
            {"episode_id", window.m_strEpisodeId},
            {"start_us", window.m_u64StartUs},
            {"end_us", window.m_u64EndUs},
            {"state", windowStateCode(window.m_eState)},
            {"attempt", window.m_u64Attempt},
            {"call_id", window.m_strCallId.empty() ? Json(nullptr) : Json(window.m_strCallId)},
            {"result", window.m_optResult.has_value() ? resultRefJson(*window.m_optResult)
                                                       : Json(nullptr)},
            {"result_digest", window.m_strResultDigest},
            {"error_code", window.m_strErrorCode.empty() ? Json(nullptr)
                                                          : Json(window.m_strErrorCode)},
            {"revision", window.m_u64Revision}};
    return canonicalJson(js);
}

std::string encodePin(const AiPinRecord &pin) {
    Json jsRefs = Json::array();
    for (const AiPinRef &ref : pin.m_vRefs) {
        jsRefs.push_back(pinRefJson(ref));
    }
    Json js{{"schema", kPinSchema},
            {"project_id", pin.m_strProjectId},
            {"package_id", pin.m_strPackageId},
            {"version", pin.m_u64Version},
            {"refs", std::move(jsRefs)}};
    return canonicalJson(js);
}

std::string encodeHistory(const AiHistoryEntry &entry, const std::string &strProjectId,
                          const std::string &strTaskId) {
    Json js{{"schema", kHistorySchema},
            {"project_id", strProjectId},
            {"task_id", strTaskId},
            {"seq", entry.m_u64Seq},
            {"event", entry.m_strEvent},
            {"revision", entry.m_u64Revision},
            {"at_ms", entry.m_i64AtMs},
            {"attempt", entry.m_u64Attempt},
            {"window_id",
             entry.m_strWindowId.empty() ? Json(nullptr) : Json(entry.m_strWindowId)},
            {"call_id", entry.m_strCallId.empty() ? Json(nullptr) : Json(entry.m_strCallId)},
            {"state", entry.m_strState.empty() ? Json(nullptr) : Json(entry.m_strState)},
            {"error_code",
             entry.m_strErrorCode.empty() ? Json(nullptr) : Json(entry.m_strErrorCode)},
            {"result_digest",
             entry.m_strResultDigest.empty() ? Json(nullptr) : Json(entry.m_strResultDigest)}};
    return canonicalJson(js);
}

void appendHistory(std::vector<MetaState::RawWrite> &vWrites, TaskRecord &task,
                   const std::string &strEvent, std::int64_t i64AtMs,
                   const std::string &strState, const std::string &strWindowId,
                   const std::string &strCallId, const std::string &strErrorCode,
                   const std::string &strResultDigest) {
    AiHistoryEntry entry;
    entry.m_u64Seq = task.m_snapshot.m_u64HistorySeq + 1;
    entry.m_strEvent = strEvent;
    entry.m_u64Revision = task.m_snapshot.m_u64Revision;
    entry.m_i64AtMs = i64AtMs;
    entry.m_u64Attempt = task.m_snapshot.m_u64Attempt;
    entry.m_strWindowId = strWindowId;
    entry.m_strCallId = strCallId;
    entry.m_strState = strState;
    entry.m_strErrorCode = strErrorCode;
    entry.m_strResultDigest = strResultDigest;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(),
        keyHistory(task.m_snapshot.m_strProjectId, task.m_snapshot.m_strTaskId, entry.m_u64Seq),
        encodeHistory(entry, task.m_snapshot.m_strProjectId, task.m_snapshot.m_strTaskId)));
    task.m_snapshot.m_u64HistorySeq = entry.m_u64Seq;
}

/* ------------------------------------------------------------------------- */
/* 解析                                                                      */
/* ------------------------------------------------------------------------- */

bool parseSource(const Json &jsSource, AiSourceRef &source) {
    if (!fieldsOk(jsSource,
                  {"package_id", "version", "manifest_digest"},
                  nullptr)) {
        return false;
    }
    return jsonString(jsSource, "package_id", source.m_strPackageId) &&
           jsonUint64(jsSource, "version", source.m_u64Version) &&
           jsonString(jsSource, "manifest_digest", source.m_strManifestDigest);
}

bool parseResultRef(const Json &jsRef, AiResultRef &ref) {
    if (!fieldsOk(jsRef,
                  {"package_id", "version", "manifest_digest", "result_digest"}, nullptr)) {
        return false;
    }
    return jsonString(jsRef, "package_id", ref.m_strPackageId) &&
           jsonUint64(jsRef, "version", ref.m_u64Version) &&
           jsonString(jsRef, "manifest_digest", ref.m_strManifestDigest) &&
           jsonString(jsRef, "result_digest", ref.m_strResultDigest);
}

bool parseTarget(const Json &jsTarget, AiTargetCommand &target) {
    if (!jsTarget.is_object()) return false;
    std::string strKind;
    if (!jsonString(jsTarget, "kind", strKind)) return false;
    if (strKind == "annotation") {
        if (!fieldsOk(jsTarget,
                      {"kind", "base_submission_id", "base_annotation_digest",
                       "label_revision"},
                      nullptr)) {
            return false;
        }
        target.m_eKind = AiTaskKind::kAnnotationCandidate;
        if (!jsonNullableString(jsTarget, "base_submission_id",
                                target.m_annotation.m_optBaseSubmissionId) ||
            !jsonNullableString(jsTarget, "base_annotation_digest",
                                target.m_annotation.m_optBaseAnnotationDigest) ||
            !jsonUint64(jsTarget, "label_revision",
                        target.m_annotation.m_u64LabelRevision)) {
            return false;
        }
        return true;
    }
    if (strKind == "qc") {
        if (!fieldsOk(jsTarget,
                      {"kind", "submission_id", "annotation_digest", "round", "qc_ref"},
                      nullptr)) {
            return false;
        }
        target.m_eKind = AiTaskKind::kQcAdvisory;
        Json jsRef;
        if (!jsonString(jsTarget, "submission_id", target.m_quality.m_strSubmissionId) ||
            !jsonString(jsTarget, "annotation_digest",
                        target.m_quality.m_strAnnotationDigest) ||
            !jsonUint64(jsTarget, "round", target.m_quality.m_u64Round)) {
            return false;
        }
        const auto iterRef = jsTarget.find("qc_ref");
        if (iterRef == jsTarget.end() || !iterRef->is_object()) return false;
        jsRef = *iterRef;
        if (!fieldsOk(jsRef,
                      {"package_id", "version", "manifest_digest", "annotation_digest",
                       "rules_version", "report_sha256"},
                      nullptr)) {
            return false;
        }
        if (!jsonString(jsRef, "package_id", target.m_quality.m_qcRef.m_strPackageId) ||
            !jsonUint64(jsRef, "version", target.m_quality.m_qcRef.m_u64Version) ||
            !jsonString(jsRef, "manifest_digest",
                        target.m_quality.m_qcRef.m_strManifestDigest) ||
            !jsonString(jsRef, "annotation_digest",
                        target.m_quality.m_qcRef.m_strAnnotationDigest) ||
            !jsonString(jsRef, "rules_version",
                        target.m_quality.m_qcRef.m_strRulesVersion)) {
            return false;
        }
        std::optional<std::string> optReportSha;
        if (!jsonNullableString(jsRef, "report_sha256", optReportSha)) return false;
        target.m_quality.m_qcRef.m_strReportSha256 = optReportSha.value_or(std::string());
        return target.m_quality.m_qcRef.m_strReportSha256.empty() ||
               isAiStoreDigest(target.m_quality.m_qcRef.m_strReportSha256);
    }
    return false;
}

bool parseQcSegments(const Json &jsSegments, std::vector<AiQcSegment> &vOut) {
    if (!jsSegments.is_array() || jsSegments.size() > kAiTaskStoreMaxQcSegments) {
        return false;
    }
    std::set<std::string> setIds;
    vOut.clear();
    for (const Json &jsItem : jsSegments) {
        if (!fieldsOk(jsItem, {"event_id", "start_us", "end_us"}, nullptr)) return false;
        AiQcSegment segment;
        if (!jsonString(jsItem, "event_id", segment.m_strEventId) ||
            !jsonUint64(jsItem, "start_us", segment.m_u64StartUs) ||
            !jsonUint64(jsItem, "end_us", segment.m_u64EndUs) ||
            !isAiStoreId(segment.m_strEventId) ||
            segment.m_u64StartUs > segment.m_u64EndUs ||
            !setIds.insert(segment.m_strEventId).second) {
            return false;
        }
        vOut.push_back(std::move(segment));
    }
    return true;
}

bool parseQcAnnotation(const Json &jsAnnotation, AiTaskSnapshot &snap) {
    if (jsAnnotation.is_null()) return true;
    if (!fieldsOk(jsAnnotation, {"blob_id", "path", "sha256"}, nullptr)) return false;
    return jsonString(jsAnnotation, "blob_id", snap.m_strQcAnnotationBlobId) &&
           jsonString(jsAnnotation, "path", snap.m_strQcAnnotationPath) &&
           jsonString(jsAnnotation, "sha256", snap.m_strQcAnnotationSha256);
}

bool parseTaskRecord(const std::string &strValue, TaskRecord &record) {
    Json js;
    if (!parseStoredJson(strValue, js)) return false;
    std::string strSchema;
    if (!jsonString(js, "schema", strSchema) ||
        (strSchema != kTaskSchema && strSchema != kTaskSchemaV2)) {
        return false;
    }
    const bool bV2 = strSchema == kTaskSchemaV2;
    std::vector<std::string> vKeys = {
        "schema", "project_id", "task_id", "window_id", "kind", "state", "source",
        "input_manifest_digest", "episode_id", "start_us", "end_us", "target",
        "model_profile", "prompt", "service_config_digest",
        "request_parameters_digest", "consent_digest", "preview", "qc_annotation",
        "qc_segments", "created_by", "created_at_ms", "attempt", "max_attempts",
        "calls_used",
        "max_http_calls", "owner_user_id", "lease_digest", "lease_expires_ms",
        "started_at_ms", "completed_at_ms", "revision", "history_seq",
        "expires_at_ms", "retain_until_ms"};
    if (bV2) {
        vKeys.push_back("frozen_descriptor");
        vKeys.push_back("frozen_descriptor_digest");
    }
    if (!fieldsOk(js, vKeys, nullptr)) return false;
    std::string strKind;
    std::string strState;
    AiTaskSnapshot &snap = record.m_snapshot;
    if (!jsonString(js, "project_id", snap.m_strProjectId) ||
        !jsonString(js, "task_id", snap.m_strTaskId) ||
        !jsonString(js, "window_id", snap.m_strWindowId) ||
        !jsonString(js, "kind", strKind) || !parseTaskKind(strKind, snap.m_eKind) ||
        !jsonString(js, "state", strState) || !parseTaskState(strState, snap.m_eState)) {
        return false;
    }
    const auto iterSource = js.find("source");
    if (iterSource == js.end() || !parseSource(*iterSource, snap.m_source)) return false;
    const auto iterPreview = js.find("preview");
    if (iterPreview == js.end() || !iterPreview->is_object() ||
        !fieldsOk(*iterPreview, {"package_id", "version", "manifest_digest"}, nullptr) ||
        !jsonString(*iterPreview, "package_id", snap.m_strPreviewPackageId) ||
        !jsonUint64(*iterPreview, "version", snap.m_u64PreviewVersion) ||
        !jsonString(*iterPreview, "manifest_digest", snap.m_strPreviewManifestDigest)) {
        return false;
    }
    const auto iterTarget = js.find("target");
    if (iterTarget == js.end() || !parseTarget(*iterTarget, snap.m_target) ||
        snap.m_target.m_eKind != snap.m_eKind) {
        return false;
    }
    if (!jsonString(js, "input_manifest_digest", snap.m_strInputManifestDigest) ||
        !jsonString(js, "episode_id", snap.m_strEpisodeId) ||
        !jsonUint64(js, "start_us", snap.m_u64StartUs) ||
        !jsonUint64(js, "end_us", snap.m_u64EndUs) ||
        !jsonString(js, "service_config_digest", snap.m_strServiceConfigDigest) ||
        !jsonString(js, "request_parameters_digest", snap.m_strRequestParametersDigest) ||
        !jsonString(js, "consent_digest", snap.m_strConsentDigest) ||
        !jsonString(js, "created_by", snap.m_strCreatedBy) ||
        !jsonInt64(js, "created_at_ms", snap.m_i64CreatedAtMs) ||
        !jsonUint64(js, "attempt", snap.m_u64Attempt) ||
        !jsonUint64(js, "max_attempts", snap.m_u64MaxAttempts) ||
        !jsonUint64(js, "calls_used", snap.m_u64CallsUsed) ||
        !jsonUint64(js, "max_http_calls", snap.m_u64MaxHttpCalls) ||
        !jsonString(js, "owner_user_id", snap.m_strOwnerUserId) ||
        !jsonString(js, "lease_digest", record.m_strLeaseDigest) ||
        !jsonInt64(js, "lease_expires_ms", record.m_i64LeaseExpiresMs) ||
        !jsonNullableInt64(js, "started_at_ms", snap.m_bHasStartedAt, snap.m_i64StartedAtMs) ||
        !jsonNullableInt64(js, "completed_at_ms", snap.m_bHasCompletedAt,
                           snap.m_i64CompletedAtMs) ||
        !jsonUint64(js, "revision", snap.m_u64Revision) ||
        !jsonUint64(js, "history_seq", snap.m_u64HistorySeq) ||
        !jsonInt64(js, "expires_at_ms", snap.m_i64ExpiresAtMs) ||
        !jsonInt64(js, "retain_until_ms", snap.m_i64RetainUntilMs)) {
        return false;
    }
    const auto iterQcAnnotation = js.find("qc_annotation");
    const auto iterQcSegments = js.find("qc_segments");
    if (iterQcAnnotation == js.end() || iterQcSegments == js.end() ||
        !parseQcAnnotation(*iterQcAnnotation, snap) ||
        !parseQcSegments(*iterQcSegments, snap.m_vQcSegments)) {
        return false;
    }
    const auto iterProfile = js.find("model_profile");
    if (iterProfile == js.end() || !iterProfile->is_object()) return false;
    if (!fieldsOk(*iterProfile, {"id", "revision"}, nullptr) ||
        !jsonString(*iterProfile, "id", snap.m_strModelProfileId) ||
        !jsonUint64(*iterProfile, "revision", snap.m_u64ModelProfileRevision)) {
        return false;
    }
    const auto iterPrompt = js.find("prompt");
    if (iterPrompt == js.end() || !iterPrompt->is_object()) return false;
    if (!fieldsOk(*iterPrompt, {"id", "revision"}, nullptr) ||
        !jsonString(*iterPrompt, "id", snap.m_strPromptId) ||
        !jsonUint64(*iterPrompt, "revision", snap.m_u64PromptRevision)) {
        return false;
    }
    snap.m_optFrozenDescriptor.reset();
    if (bV2) {
        const auto iterDescriptor = js.find("frozen_descriptor");
        const auto iterDigest = js.find("frozen_descriptor_digest");
        if (iterDescriptor == js.end() || iterDigest == js.end() ||
            !iterDigest->is_string()) {
            return false;
        }
        AiFrozenExecutionDescriptor descriptor;
        if (!parseAiFrozenDescriptorJson(*iterDescriptor, descriptor)) return false;
        if (iterDigest->get<std::string>() != aiFrozenDescriptorDigest(descriptor)) {
            return false;
        }
        // 描述符身份必须与任务快照逐字一致，禁止记录层出现两套事实。
        if (descriptor.m_strTaskId != snap.m_strTaskId ||
            descriptor.m_strWindowId != snap.m_strWindowId ||
            descriptor.m_eKind != snap.m_eKind ||
            descriptor.m_strEpisodeId != snap.m_strEpisodeId ||
            descriptor.m_u64StartUs != snap.m_u64StartUs ||
            descriptor.m_u64EndUs != snap.m_u64EndUs ||
            !(descriptor.m_source == snap.m_source) ||
            descriptor.m_preview.m_strPackageId != snap.m_strPreviewPackageId ||
            descriptor.m_preview.m_u64Version != snap.m_u64PreviewVersion ||
            descriptor.m_preview.m_strManifestDigest != snap.m_strPreviewManifestDigest ||
            descriptor.m_strInputManifestDigest != snap.m_strInputManifestDigest) {
            return false;
        }
        snap.m_optFrozenDescriptor = std::move(descriptor);
    }
    return true;
}

bool parseWindowRecord(const std::string &strValue, AiWindowSnapshot &window) {
    Json js;
    if (!parseStoredJson(strValue, js)) return false;
    if (!fieldsOk(js,
                  {"schema", "project_id", "task_id", "window_id", "episode_id", "start_us",
                   "end_us", "state", "attempt", "call_id", "result", "result_digest",
                   "error_code", "revision"},
                  nullptr)) {
        return false;
    }
    std::string strSchema;
    std::string strState;
    if (!jsonString(js, "schema", strSchema) || strSchema != kWindowSchema) return false;
    if (!jsonString(js, "project_id", window.m_strProjectId) ||
        !jsonString(js, "task_id", window.m_strTaskId) ||
        !jsonString(js, "window_id", window.m_strWindowId) ||
        !jsonString(js, "episode_id", window.m_strEpisodeId) ||
        !jsonUint64(js, "start_us", window.m_u64StartUs) ||
        !jsonUint64(js, "end_us", window.m_u64EndUs) ||
        !jsonString(js, "state", strState) || !parseWindowState(strState, window.m_eState) ||
        !jsonUint64(js, "attempt", window.m_u64Attempt) ||
        !jsonString(js, "result_digest", window.m_strResultDigest) ||
        !jsonUint64(js, "revision", window.m_u64Revision)) {
        return false;
    }
    std::optional<std::string> optCallId;
    if (!jsonNullableString(js, "call_id", optCallId)) return false;
    window.m_strCallId = optCallId.value_or(std::string());
    std::optional<std::string> optErrorCode;
    if (!jsonNullableString(js, "error_code", optErrorCode)) return false;
    window.m_strErrorCode = optErrorCode.value_or(std::string());
    const auto iterResult = js.find("result");
    if (iterResult == js.end()) return false;
    if (iterResult->is_null()) {
        window.m_optResult.reset();
    } else {
        AiResultRef ref;
        if (!parseResultRef(*iterResult, ref)) return false;
        window.m_optResult = std::move(ref);
    }
    return true;
}

bool parsePinRecord(const std::string &strValue, AiPinRecord &pin) {
    Json js;
    if (!parseStoredJson(strValue, js)) return false;
    if (!fieldsOk(js, {"schema", "project_id", "package_id", "version", "refs"}, nullptr)) {
        return false;
    }
    std::string strSchema;
    if (!jsonString(js, "schema", strSchema) || strSchema != kPinSchema) return false;
    if (!jsonString(js, "project_id", pin.m_strProjectId) ||
        !jsonString(js, "package_id", pin.m_strPackageId) ||
        !jsonUint64(js, "version", pin.m_u64Version)) {
        return false;
    }
    const auto iterRefs = js.find("refs");
    if (iterRefs == js.end() || !iterRefs->is_array()) return false;
    pin.m_vRefs.clear();
    for (const Json &jsRef : *iterRefs) {
        if (!fieldsOk(jsRef, {"kind", "task_id", "window_id"}, nullptr)) return false;
        AiPinRef ref;
        if (!jsonString(jsRef, "kind", ref.m_strKind) ||
            !jsonString(jsRef, "task_id", ref.m_strTaskId)) {
            return false;
        }
        std::optional<std::string> optWindowId;
        if (!jsonNullableString(jsRef, "window_id", optWindowId)) return false;
        ref.m_strWindowId = optWindowId.value_or(std::string());
        if ((ref.m_strKind != "task" && ref.m_strKind != "preview" &&
             ref.m_strKind != "result" && ref.m_strKind != "qc_target") ||
            !isAiStoreId(ref.m_strTaskId) ||
            (!ref.m_strWindowId.empty() && !isAiStoreId(ref.m_strWindowId))) {
            return false;
        }
        pin.m_vRefs.push_back(std::move(ref));
    }
    if (pin.m_vRefs.size() > kAiTaskStoreMaxPinRefs) return false;
    for (std::size_t nIndex = 1; nIndex < pin.m_vRefs.size(); ++nIndex) {
        if (!pinRefLess(pin.m_vRefs[nIndex - 1], pin.m_vRefs[nIndex])) return false;
    }
    return true;
}

bool parseHistoryEntry(const std::string &strValue, const std::string &strProjectId,
                       const std::string &strTaskId, AiHistoryEntry &entry) {
    Json js;
    if (!parseStoredJson(strValue, js)) return false;
    if (!fieldsOk(js,
                  {"schema", "project_id", "task_id", "seq", "event", "revision", "at_ms",
                   "attempt", "window_id", "call_id", "state", "error_code",
                   "result_digest"},
                  nullptr)) {
        return false;
    }
    std::string strSchema;
    std::string strStoredProject;
    std::string strStoredTask;
    if (!jsonString(js, "schema", strSchema) || strSchema != kHistorySchema) return false;
    if (!jsonString(js, "project_id", strStoredProject) ||
        strStoredProject != strProjectId ||
        !jsonString(js, "task_id", strStoredTask) || strStoredTask != strTaskId ||
        !jsonUint64(js, "seq", entry.m_u64Seq) ||
        !jsonString(js, "event", entry.m_strEvent) ||
        !jsonUint64(js, "revision", entry.m_u64Revision) ||
        !jsonInt64(js, "at_ms", entry.m_i64AtMs) ||
        !jsonUint64(js, "attempt", entry.m_u64Attempt)) {
        return false;
    }
    std::optional<std::string> opt;
    if (!jsonNullableString(js, "window_id", opt)) return false;
    entry.m_strWindowId = opt.value_or(std::string());
    if (!jsonNullableString(js, "call_id", opt)) return false;
    entry.m_strCallId = opt.value_or(std::string());
    if (!jsonNullableString(js, "state", opt)) return false;
    entry.m_strState = opt.value_or(std::string());
    if (!jsonNullableString(js, "error_code", opt)) return false;
    entry.m_strErrorCode = opt.value_or(std::string());
    if (!jsonNullableString(js, "result_digest", opt)) return false;
    entry.m_strResultDigest = opt.value_or(std::string());
    return true;
}

/* ------------------------------------------------------------------------- */
/* 响应构造                                                                  */
/* ------------------------------------------------------------------------- */

AiTaskCreateResult createFailure(AiStoreStatus eStatus, const std::string &strMessage) {
    AiTaskCreateResult result;
    result.m_eStatus = eStatus;
    result.m_strCode = aiStoreStatusCode(eStatus);
    result.m_strMessage = strMessage;
    return result;
}

AiTaskClaimResult claimFailure(AiStoreStatus eStatus, const std::string &strMessage) {
    AiTaskClaimResult result;
    result.m_eStatus = eStatus;
    result.m_strCode = aiStoreStatusCode(eStatus);
    result.m_strMessage = strMessage;
    return result;
}

AiWindowCallResult callFailure(AiStoreStatus eStatus, const std::string &strMessage) {
    AiWindowCallResult result;
    result.m_eStatus = eStatus;
    result.m_strCode = aiStoreStatusCode(eStatus);
    result.m_strMessage = strMessage;
    return result;
}

AiWindowResultResult resultFailure(AiStoreStatus eStatus, const std::string &strMessage) {
    AiWindowResultResult result;
    result.m_eStatus = eStatus;
    result.m_strCode = aiStoreStatusCode(eStatus);
    result.m_strMessage = strMessage;
    return result;
}

AiTaskFinalizeResult finalizeFailure(AiStoreStatus eStatus, const std::string &strMessage) {
    AiTaskFinalizeResult result;
    result.m_eStatus = eStatus;
    result.m_strCode = aiStoreStatusCode(eStatus);
    result.m_strMessage = strMessage;
    return result;
}

/* ------------------------------------------------------------------------- */
/* 输入校验                                                                  */
/* ------------------------------------------------------------------------- */

bool validateTarget(const AiTargetCommand &target, std::string &strMessage) {
    if (target.m_eKind == AiTaskKind::kAnnotationCandidate) {
        if (!target.m_quality.m_strSubmissionId.empty() ||
            !target.m_quality.m_strAnnotationDigest.empty() ||
            target.m_quality.m_u64Round != 0 ||
            !target.m_quality.m_qcRef.m_strPackageId.empty() ||
            target.m_quality.m_qcRef.m_u64Version != 0 ||
            !target.m_quality.m_qcRef.m_strManifestDigest.empty() ||
            !target.m_quality.m_qcRef.m_strAnnotationDigest.empty() ||
            !target.m_quality.m_qcRef.m_strRulesVersion.empty()) {
            strMessage = "annotation target 混入 QC 字段";
            return false;
        }
        const auto &ann = target.m_annotation;
        if (ann.m_u64LabelRevision == 0) {
            strMessage = "label_revision 必须大于 0";
            return false;
        }
        if (ann.m_optBaseSubmissionId.has_value() !=
            ann.m_optBaseAnnotationDigest.has_value()) {
            strMessage = "基准 submission 与摘要必须同时存在或同时为 null";
            return false;
        }
        if (ann.m_optBaseSubmissionId.has_value()) {
            if (!isAiStoreId(*ann.m_optBaseSubmissionId) ||
                !isAiStoreDigest(*ann.m_optBaseAnnotationDigest)) {
                strMessage = "基准 submission/摘要形状非法";
                return false;
            }
        }
        return true;
    }
    if (!target.m_annotation.m_optBaseSubmissionId.has_value() &&
        !target.m_annotation.m_optBaseAnnotationDigest.has_value() &&
        target.m_annotation.m_u64LabelRevision == 0) {
        const auto &qc = target.m_quality;
        if (!isAiStoreId(qc.m_strSubmissionId) ||
            !isAiStoreDigest(qc.m_strAnnotationDigest) || qc.m_u64Round == 0) {
            strMessage = "QC target 的 submission/摘要/round 非法";
            return false;
        }
        if (!isBoundedText(qc.m_qcRef.m_strPackageId, 128, false) ||
            !isPositive(qc.m_qcRef.m_u64Version) ||
            !isAiStoreDigest(qc.m_qcRef.m_strManifestDigest) ||
            !isAiStoreDigest(qc.m_qcRef.m_strAnnotationDigest) ||
            !isBoundedText(qc.m_qcRef.m_strRulesVersion, 128, false)) {
            strMessage = "qc_ref 报告指针非法";
            return false;
        }
        return true;
    }
    strMessage = "QC target 混入 annotation 字段";
    return false;
}

bool validateQcArtifact(const AiTaskCreateCommand &command, std::string &strMessage) {
    const bool bHasArtifact = !command.m_strQcAnnotationBlobId.empty() ||
                              !command.m_strQcAnnotationPath.empty() ||
                              !command.m_strQcAnnotationSha256.empty();
    if (command.m_eKind == AiTaskKind::kAnnotationCandidate) {
        if (bHasArtifact || !command.m_vQcSegments.empty()) {
            strMessage = "标注任务不得携带 QC 工件/segment";
            return false;
        }
        return true;
    }
    if (!bHasArtifact && command.m_vQcSegments.empty()) {
        // 旧/未冻结任务允许创建，但成功结果保持锁定。
        return true;
    }
    if (!isBoundedText(command.m_strQcAnnotationBlobId, 128, false) ||
        !isBoundedText(command.m_strQcAnnotationPath, 1024, true) ||
        !isAiStoreDigest(command.m_strQcAnnotationSha256) ||
        command.m_strQcAnnotationSha256 !=
            command.m_target.m_quality.m_strAnnotationDigest) {
        strMessage = "QC 标注工件身份非法";
        return false;
    }
    if (command.m_vQcSegments.size() > kAiTaskStoreMaxQcSegments) {
        strMessage = "QC segment 数量超限";
        return false;
    }
    std::set<std::string> setIds;
    for (const AiQcSegment &segment : command.m_vQcSegments) {
        if (!isAiStoreId(segment.m_strEventId) ||
            segment.m_u64StartUs > segment.m_u64EndUs ||
            segment.m_u64StartUs < command.m_u64StartUs ||
            segment.m_u64EndUs > command.m_u64EndUs ||
            !setIds.insert(segment.m_strEventId).second) {
            strMessage = "QC segment 事件/边界/重复非法";
            return false;
        }
    }
    return true;
}

bool validateWindow(const AiTaskCreateCommand &command, std::string &strMessage) {
    std::uint64_t u64EpisodeIndex = 0;
    if (!parseDecimalIndex(command.m_strEpisodeId, u64EpisodeIndex)) {
        strMessage = "episode_id 必须是规范十进制索引";
        return false;
    }
    if (command.m_u64EpisodeDurationUs == 0 ||
        command.m_u64EpisodeDurationUs > kAiTaskStoreMaxEpisodeDurationUs) {
        strMessage = "episode 时长超出有界范围";
        return false;
    }
    if (command.m_u64StartUs >= command.m_u64EndUs ||
        command.m_u64EndUs > command.m_u64EpisodeDurationUs) {
        strMessage = "窗口必须非空且落在已核验 Episode 时长内";
        return false;
    }
    if (command.m_u64EndUs - command.m_u64StartUs > kAiTaskStoreMaxWindowDurationUs) {
        strMessage = "窗口超过单窗时长上限";
        return false;
    }
    if (aiWindowId(command.m_strTaskId, command.m_strEpisodeId, command.m_u64StartUs,
                   command.m_u64EndUs) != command.m_strWindowId) {
        strMessage = "window_id 与固定 JCS 摘要不一致";
        return false;
    }
    return true;
}

bool validateCreate(const AiTaskCreateCommand &command, std::string &strMessage) {
    if (!isBoundedText(command.m_strProjectId, 128, false) ||
        !isAiStoreId(command.m_strTaskId) || !isAiStoreId(command.m_strWindowId) ||
        !isBoundedText(command.m_strCreatedBy, 128, false) ||
        command.m_i64CreatedAtMs <= 0) {
        strMessage = "project/task/window/created_by/time 形状非法";
        return false;
    }
    if (command.m_eKind != command.m_target.m_eKind) {
        strMessage = "kind 与 target 不一致";
        return false;
    }
    if (!isBoundedText(command.m_source.m_strPackageId, 128, false) ||
        !isPositive(command.m_source.m_u64Version) ||
        !isAiStoreDigest(command.m_source.m_strManifestDigest)) {
        strMessage = "source_ref 非法";
        return false;
    }
    if (!isBoundedText(command.m_strPreviewPackageId, 128, false) ||
        !isPositive(command.m_u64PreviewVersion) ||
        !isAiStoreDigest(command.m_strPreviewManifestDigest)) {
        strMessage = "preview_ref 非法";
        return false;
    }
    if (!isAiStoreDigest(command.m_strInputManifestDigest) ||
        !isBoundedText(command.m_strModelProfileId, 128, false) ||
        !isPositive(command.m_u64ModelProfileRevision) ||
        !isBoundedText(command.m_strPromptId, 128, false) ||
        !isPositive(command.m_u64PromptRevision) ||
        !isAiStoreDigest(command.m_strServiceConfigDigest) ||
        !isAiStoreDigest(command.m_strRequestParametersDigest) ||
        !isAiStoreDigest(command.m_strConsentDigest)) {
        strMessage = "配置/Profile/Prompt/consent 摘要非法";
        return false;
    }
    return validateTarget(command.m_target, strMessage) &&
           validateWindow(command, strMessage) &&
           validateQcArtifact(command, strMessage);
}

bool validateLease(const std::string &strLeaseDigest, std::int64_t i64NowMs,
                   std::int64_t i64LeaseExpiresMs, std::string &strMessage) {
    if (!isAiStoreDigest(strLeaseDigest) || i64NowMs <= 0 || i64LeaseExpiresMs <= i64NowMs) {
        strMessage = "lease 摘要或时间非法";
        return false;
    }
    if (i64LeaseExpiresMs - i64NowMs > kAiTaskStoreMaxLeaseMs) {
        strMessage = "lease 超过上限";
        return false;
    }
    return true;
}

bool validateClaim(const AiTaskClaimCommand &command, std::string &strMessage) {
    if (!isBoundedText(command.m_strProjectId, 128, false) ||
        !isAiStoreId(command.m_strTaskId) ||
        !isBoundedText(command.m_strOwnerUserId, 128, false)) {
        strMessage = "claim 身份形状非法";
        return false;
    }
    return validateLease(command.m_strLeaseDigest, command.m_i64NowMs,
                         command.m_i64LeaseExpiresMs, strMessage);
}

bool validateCall(const AiWindowCallCommand &command, std::string &strMessage) {
    if (!isBoundedText(command.m_strProjectId, 128, false) ||
        !isAiStoreId(command.m_strTaskId) || !isAiStoreId(command.m_strWindowId) ||
        !isBoundedText(command.m_strOwnerUserId, 128, false) ||
        command.m_u64Attempt == 0 || !isAiStoreDigest(command.m_strLeaseDigest) ||
        !isAiStoreId(command.m_strCallKey) ||
        !isAiStoreDigest(command.m_strRequestDigest) || command.m_i64NowMs <= 0) {
        strMessage = "begin-call 身份/摘要形状非法";
        return false;
    }
    if (!command.m_strEvidenceManifestDigest.empty() || !command.m_strEvidenceManifestJson.empty()) {
        // 旧 v1 证据锚保持 16 KiB；只有同步整集 v2 清单获得有界 32 KiB。
        const std::size_t nMaxManifestBytes =
            command.m_strEvidenceManifestJson.find("\"schema_version\":2") !=
                    std::string::npos
                ? 32768U
                : 16384U;
        if (!isAiStoreDigest(command.m_strEvidenceManifestDigest) ||
            command.m_strEvidenceManifestJson.empty() ||
            command.m_strEvidenceManifestJson.size() > nMaxManifestBytes) {
            strMessage = "begin-call 证据锚清单形状非法";
            return false;
        }
    }
    return true;
}

bool validateResult(const AiWindowResultCommand &command, std::string &strMessage) {
    if (!isBoundedText(command.m_strProjectId, 128, false) ||
        !isAiStoreId(command.m_strTaskId) || !isAiStoreId(command.m_strWindowId) ||
        !isBoundedText(command.m_strOwnerUserId, 128, false) ||
        command.m_u64Attempt == 0 || !isAiStoreDigest(command.m_strLeaseDigest) ||
        !isAiStoreId(command.m_strCallKey) || command.m_i64NowMs <= 0) {
        strMessage = "window result 身份形状非法";
        return false;
    }
    if (command.m_eOutcome == AiWindowOutcome::kSucceeded) {
        if (!command.m_strErrorCode.empty()) {
            strMessage = "成功结果不得携带 error_code";
            return false;
        }
        const bool bInlineEvidence = !command.m_strResultJson.empty() ||
                                     !command.m_strResultDigest.empty() ||
                                     !command.m_strProjectionJson.empty();
        if (bInlineEvidence) {
            if (command.m_optResult.has_value() || command.m_strResultJson.empty() ||
                command.m_strResultJson.size() > (2U << 20) ||
                !isAiStoreDigest(command.m_strResultDigest) ||
                command.m_strProjectionJson.empty() ||
                command.m_strProjectionJson.size() > (4U << 20) ||
                !isAiStoreDigest(command.m_strRequestDigest) ||
                !isAiStoreDigest(command.m_strEvidenceManifestDigest)) {
                strMessage = "内联成功结果/摘要/投影非法";
                return false;
            }
            return true;
        }
        if (!command.m_optResult.has_value()) {
            strMessage = "成功结果必须带内联规范化结果或唯一结果引用";
            return false;
        }
        const AiResultRef &ref = *command.m_optResult;
        if (!isBoundedText(ref.m_strPackageId, 128, false) ||
            !isPositive(ref.m_u64Version) ||
            !isAiStoreDigest(ref.m_strManifestDigest) ||
            !isAiStoreDigest(ref.m_strResultDigest)) {
            strMessage = "结果引用摘要非法";
            return false;
        }
        return true;
    }
    if (command.m_optResult.has_value() || command.m_strErrorCode.empty() ||
        !isBoundedText(command.m_strErrorCode, 128, false)) {
        strMessage = "失败结果不得携带结果引用，且必须给有界 error_code";
        return false;
    }
    return true;
}

bool validateFinalize(const AiTaskFinalizeCommand &command, std::string &strMessage) {
    if (!isBoundedText(command.m_strProjectId, 128, false) ||
        !isAiStoreId(command.m_strTaskId) ||
        !isBoundedText(command.m_strOwnerUserId, 128, false) ||
        command.m_u64Attempt == 0 || !isAiStoreDigest(command.m_strLeaseDigest) ||
        command.m_i64NowMs <= 0) {
        strMessage = "finalize 身份形状非法";
        return false;
    }
    return true;
}

/* ------------------------------------------------------------------------- */
/* 读取                                                                      */
/* ------------------------------------------------------------------------- */

bool readTask(AiTaskStoreIo &io, const std::string &strProjectId,
              const std::string &strTaskId, TaskRecord &record, AiStoreStatus &eStatus,
              std::string &strMessage) {
    const AiTaskStoreRead raw = io.read(keyTask(strProjectId, strTaskId));
    if (!raw.m_bOk) {
        eStatus = AiStoreStatus::kStorageFailure;
        strMessage = "读取任务失败";
        return false;
    }
    if (!raw.m_bFound) {
        eStatus = AiStoreStatus::kNotFound;
        strMessage = "任务不存在";
        return false;
    }
    if (!parseTaskRecord(raw.m_strValue, record)) {
        eStatus = AiStoreStatus::kConflict;
        strMessage = "存储的任务记录不合法";
        return false;
    }
    if (record.m_snapshot.m_strProjectId != strProjectId ||
        record.m_snapshot.m_strTaskId != strTaskId) {
        eStatus = AiStoreStatus::kConflict;
        strMessage = "任务记录身份与键不一致";
        return false;
    }
    return true;
}

bool readWindow(AiTaskStoreIo &io, const std::string &strProjectId,
                const std::string &strTaskId, const std::string &strWindowId,
                AiWindowSnapshot &window, AiStoreStatus &eStatus, std::string &strMessage) {
    const AiTaskStoreRead raw = io.read(keyWindow(strProjectId, strTaskId, strWindowId));
    if (!raw.m_bOk) {
        eStatus = AiStoreStatus::kStorageFailure;
        strMessage = "读取窗口失败";
        return false;
    }
    if (!raw.m_bFound) {
        eStatus = AiStoreStatus::kNotFound;
        strMessage = "窗口不存在";
        return false;
    }
    if (!parseWindowRecord(raw.m_strValue, window) ||
        window.m_strProjectId != strProjectId || window.m_strTaskId != strTaskId ||
        window.m_strWindowId != strWindowId) {
        eStatus = AiStoreStatus::kConflict;
        strMessage = "存储的窗口记录不合法";
        return false;
    }
    return true;
}

bool leaseMatches(const TaskRecord &task, const std::string &strOwnerUserId,
                  std::uint64_t u64Attempt, const std::string &strLeaseDigest,
                  std::int64_t i64NowMs, AiStoreStatus &eStatus, std::string &strMessage) {
    if (task.m_snapshot.m_eState != AiTaskState::kRunning) {
        eStatus = AiStoreStatus::kStateConflict;
        strMessage = "任务不在运行态";
        return false;
    }
    if (task.m_snapshot.m_u64Attempt != u64Attempt) {
        eStatus = AiStoreStatus::kLeaseConflict;
        strMessage = "attempt 已过期";
        return false;
    }
    if (task.m_snapshot.m_strOwnerUserId != strOwnerUserId ||
        task.m_strLeaseDigest != strLeaseDigest) {
        eStatus = AiStoreStatus::kLeaseConflict;
        strMessage = "owner 或 lease 不匹配";
        return false;
    }
    if (i64NowMs >= task.m_i64LeaseExpiresMs) {
        eStatus = AiStoreStatus::kLeaseExpired;
        strMessage = "lease 已过期";
        return false;
    }
    return true;
}

std::string resultDigestOf(const AiWindowResultCommand &command) {
    if (command.m_eOutcome == AiWindowOutcome::kSucceeded &&
        !command.m_strResultDigest.empty()) {
        return command.m_strResultDigest;
    }
    Json jsRef = command.m_optResult.has_value() ? resultRefJson(*command.m_optResult)
                                                 : Json(nullptr);
    return jsonDigest(Json{{"outcome", outcomeCode(command.m_eOutcome)},
                           {"result", std::move(jsRef)},
                           {"error_code", command.m_strErrorCode}});
}

/* ------------------------------------------------------------------------- */
/* pin                                                                       */
/* ------------------------------------------------------------------------- */

bool addPinRef(const AiPinRecord &pin, const AiPinRef &ref, AiPinRecord &out,
               bool &bChanged) {
    out = pin;
    for (const AiPinRef &existing : out.m_vRefs) {
        if (existing == ref) {
            bChanged = false;
            return true;
        }
    }
    out.m_vRefs.push_back(ref);
    std::sort(out.m_vRefs.begin(), out.m_vRefs.end(), pinRefLess);
    if (out.m_vRefs.size() > kAiTaskStoreMaxPinRefs) return false;
    bChanged = true;
    return true;
}

struct PinAddition {
    std::string m_strPackageId;
    std::uint64_t m_u64Version = 0;
    AiPinRef m_ref;
};

struct PinUpdate {
    AiPinRecord m_pin;
    bool m_bChanged = false;
};

/**
 * @brief 把同一批的 pin 引用合并成每个 (project,package,version) 至多一条写。
 *
 * 同一包/版本的多条引用（source task、QC target 或 result）合并到同一个 pin 记录，
 * 只产生一条 rawPut；不同包/版本各一条。任一条读取失败或 pin 引用数超限都整体失败，
 * 调用方不得写任务/窗口/历史。
 */
bool preparePinWrites(AiTaskStoreIo &io, const std::string &strProjectId,
                      const std::vector<PinAddition> &vAdditions,
                      std::vector<MetaState::RawWrite> &vWrites, AiStoreStatus &eStatus,
                      std::string &strMessage) {
    std::map<std::string, PinUpdate> mapUpdates;
    for (const PinAddition &addition : vAdditions) {
        const std::string strKey =
            keyPin(strProjectId, addition.m_strPackageId, addition.m_u64Version);
        auto iter = mapUpdates.find(strKey);
        if (iter == mapUpdates.end()) {
            PinUpdate update;
            update.m_pin.m_strProjectId = strProjectId;
            update.m_pin.m_strPackageId = addition.m_strPackageId;
            update.m_pin.m_u64Version = addition.m_u64Version;
            const AiTaskStoreRead raw = io.read(strKey);
            if (!raw.m_bOk) {
                eStatus = AiStoreStatus::kStorageFailure;
                strMessage = "读取 pin 失败";
                return false;
            }
            if (raw.m_bFound) {
                if (!parsePinRecord(raw.m_strValue, update.m_pin) ||
                    update.m_pin.m_strProjectId != strProjectId ||
                    update.m_pin.m_strPackageId != addition.m_strPackageId ||
                    update.m_pin.m_u64Version != addition.m_u64Version) {
                    eStatus = AiStoreStatus::kConflict;
                    strMessage = "既有 pin 记录不合法";
                    return false;
                }
            }
            iter = mapUpdates.emplace(strKey, std::move(update)).first;
        }
        AiPinRecord nextPin;
        bool bChanged = false;
        if (!addPinRef(iter->second.m_pin, addition.m_ref, nextPin, bChanged)) {
            eStatus = AiStoreStatus::kCapacityExceeded;
            strMessage = "pin 引用数超限";
            return false;
        }
        if (bChanged) {
            iter->second.m_pin = std::move(nextPin);
            iter->second.m_bChanged = true;
        }
    }
    for (const auto &pairUpdate : mapUpdates) {
        if (pairUpdate.second.m_bChanged) {
            vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), pairUpdate.first,
                                                encodePin(pairUpdate.second.m_pin)));
        }
    }
    return true;
}

}  // namespace

/* ------------------------------------------------------------------------- */
/* 公共基础                                                                  */
/* ------------------------------------------------------------------------- */

const char *aiTaskKindCode(AiTaskKind eKind) { return taskKindCode(eKind); }
const char *aiTaskStateCode(AiTaskState eState) { return taskStateCode(eState); }
const char *aiWindowStateCode(AiWindowState eState) { return windowStateCode(eState); }

const char *aiStoreStatusCode(AiStoreStatus eStatus) {
    switch (eStatus) {
        case AiStoreStatus::kApplied:
            return "applied";
        case AiStoreStatus::kReplayed:
            return "replayed";
        case AiStoreStatus::kFound:
            return "found";
        case AiStoreStatus::kNotFound:
            return "not_found";
        case AiStoreStatus::kConflict:
            return "conflict";
        case AiStoreStatus::kInvalidRequest:
            return "invalid_request";
        case AiStoreStatus::kLeaseConflict:
            return "ai_lease_conflict";
        case AiStoreStatus::kLeaseExpired:
            return "ai_lease_expired";
        case AiStoreStatus::kBudgetExhausted:
            return "ai_budget_exceeded";
        case AiStoreStatus::kResultConflict:
            return "ai_result_conflict";
        case AiStoreStatus::kStateConflict:
            return "ai_invalid_state";
        case AiStoreStatus::kCapacityExceeded:
            return "ai_capacity_exceeded";
        case AiStoreStatus::kNotExpired:
            return "ai_not_expired";
        case AiStoreStatus::kResultRetained:
            return "ai_result_retained";
        case AiStoreStatus::kStorageFailure:
            return "storage_failure";
    }
    return "storage_failure";
}

const char *aiTaskExpireScanStatusCode(AiTaskExpireScanStatus eStatus) {
    switch (eStatus) {
        case AiTaskExpireScanStatus::kOk:
            return "ok";
        case AiTaskExpireScanStatus::kInvalidRequest:
            return "invalid_request";
        case AiTaskExpireScanStatus::kScanFailure:
            return "storage_failure";
        case AiTaskExpireScanStatus::kCorruptRecord:
            return "ai_task_corrupt";
        case AiTaskExpireScanStatus::kByteLimitExceeded:
            return "ai_task_oversized";
    }
    return "storage_failure";
}

bool isAiStoreId(const std::string &strValue) { return isLowerHex(strValue, 32); }
bool isAiStoreDigest(const std::string &strValue) { return isLowerHex(strValue, 64); }

std::string aiWindowId(const std::string &strTaskId, const std::string &strEpisodeId,
                       std::uint64_t u64StartUs, std::uint64_t u64EndUs) {
    return jsonDigest(Json{{"task_id", strTaskId},
                           {"episode_id", strEpisodeId},
                           {"start_us", u64StartUs},
                           {"end_us", u64EndUs}})
        .substr(0, 32);
}

std::string aiTaskCreateId(const std::string &strProjectId,
                           const std::string &strActorUserId,
                           const std::string &strIdempotencyKey) {
    return jsonDigest(Json{{"op", "ai_task_create_v1"},
                           {"project_id", strProjectId},
                           {"actor_user_id", strActorUserId},
                           {"idempotency_key", strIdempotencyKey}})
        .substr(0, 32);
}

std::string aiTaskReceiptKey(const std::string &strProjectId,
                             const std::string &strTaskId) {
    return "ai/receipt/" + encodeSegment(strProjectId) + "/" + encodeSegment(strTaskId);
}

bool aiNormalizeModalities(const Json &jsModalities, std::vector<std::string> &vOut) {
    if (!jsModalities.is_array() || jsModalities.empty() || jsModalities.size() > 4) {
        return false;
    }
    static const std::vector<std::string> s_vAllowed = {"action", "image", "state", "text"};
    vOut.clear();
    for (const Json &jsValue : jsModalities) {
        if (!jsValue.is_string()) return false;
        const std::string strValue = jsValue.get<std::string>();
        if (std::find(s_vAllowed.begin(), s_vAllowed.end(), strValue) == s_vAllowed.end()) {
            return false;
        }
        if (std::find(vOut.begin(), vOut.end(), strValue) != vOut.end()) return false;
        vOut.push_back(strValue);
    }
    std::sort(vOut.begin(), vOut.end());
    return !vOut.empty();
}

std::string aiTaskConsentDigest(const std::string &strProjectId, const std::string &strActor,
                                std::uint64_t u64ConfigRevision,
                                const std::string &strConfigDigest,
                                const AiSourceRef &source, std::uint64_t u64EpisodeIndex,
                                std::uint64_t u64StartUs, std::uint64_t u64EndUs,
                                AiTaskKind eKind,
                                const std::vector<std::string> &vModalities) {
    return jsonDigest(Json{{"outbound", true},
                           {"project_id", strProjectId},
                           {"actor_user_id", strActor},
                           {"kind", aiTaskKindCode(eKind)},
                           {"source", sourceJson(source)},
                           {"episode_index", u64EpisodeIndex},
                           {"start_us", u64StartUs},
                           {"end_us", u64EndUs},
                           {"modalities", vModalities},
                           {"config_revision", u64ConfigRevision},
                           {"config_digest", strConfigDigest}});
}

std::string aiTaskIntentFingerprint(
    const std::string &strProjectId, const std::string &strActor,
    const std::string &strTaskId, const std::string &strWindowId, AiTaskKind eKind,
    const AiSourceRef &source, std::uint64_t u64EpisodeIndex, std::uint64_t u64StartUs,
    std::uint64_t u64EndUs, const std::string &strInputDigest,
    std::uint64_t u64ConfigRevision, const std::string &strConfigDigest,
    const std::string &strConsentDigest, const std::vector<std::string> &vModalities) {
    return jsonDigest(Json{{"op", "ai_task_create_v1"},
                           {"project_id", strProjectId},
                           {"actor_user_id", strActor},
                           {"task_id", strTaskId},
                           {"window_id", strWindowId},
                           {"kind", aiTaskKindCode(eKind)},
                           {"source", sourceJson(source)},
                           {"episode_index", u64EpisodeIndex},
                           {"start_us", u64StartUs},
                           {"end_us", u64EndUs},
                           {"input_digest", strInputDigest},
                           {"config_revision", u64ConfigRevision},
                           {"config_digest", strConfigDigest},
                           {"consent_digest", strConsentDigest},
                           {"modalities", vModalities}});
}

Json aiSourceRefJson(const AiSourceRef &source) { return sourceJson(source); }

bool parseAiSourceRefJson(const Json &jsSource, AiSourceRef &source) {
    return parseSource(jsSource, source);
}

Json aiTargetCommandJson(const AiTargetCommand &target) { return targetJson(target); }

bool parseAiTargetCommandJson(const Json &jsTarget, AiTargetCommand &target) {
    return parseTarget(jsTarget, target);
}

std::string aiTaskProjectPrefix(const std::string &strProjectId) {
    return "ai/task/" + encodeSegment(strProjectId) + "/";
}

AiTaskStoreScanPage AiTaskStoreIo::scanPrefixFrom(const std::string &strPrefix,
                                                  const std::string &strAfterKey,
                                                  std::size_t nMaxEntries,
                                                  std::uint64_t u64MaxBytes,
                                                  bool bStrictByteBound) {
    (void)strPrefix;
    (void)strAfterKey;
    (void)nMaxEntries;
    (void)u64MaxBytes;
    (void)bStrictByteBound;
    // 默认 fail-closed：未显式实现扫描的存储缝不得被当成"没有候选"。
    return AiTaskStoreScanPage{};
}

MetaStateAiTaskStoreIo::MetaStateAiTaskStoreIo(MetaState &meta) : m_meta(meta) {}

AiTaskStoreRead MetaStateAiTaskStoreIo::read(const std::string &strKey) {
    AiTaskStoreRead result;
    try {
        const std::optional<std::string> optRaw =
            m_meta.getGeneric(MetaState::cfMeta(), strKey);
        result.m_bOk = true;
        result.m_bFound = optRaw.has_value();
        if (optRaw.has_value()) result.m_strValue = *optRaw;
    } catch (const std::exception &) {
        result = AiTaskStoreRead{};
    }
    return result;
}

bool MetaStateAiTaskStoreIo::writeBatch(
    const std::vector<MetaState::RawWrite> &vWrites) {
    try {
        return m_meta.applyBatch(vWrites);
    } catch (const std::exception &) {
        return false;
    }
}

AiTaskStoreScanPage MetaStateAiTaskStoreIo::scanPrefixFrom(
    const std::string &strPrefix, const std::string &strAfterKey,
    std::size_t nMaxEntries, std::uint64_t u64MaxBytes, bool bStrictByteBound) {
    AiTaskStoreScanPage result;
    try {
        const MetaState::BoundedScanResult page = m_meta.scanPrefixBounded(
            MetaState::cfMeta(), strPrefix, strAfterKey, nMaxEntries, u64MaxBytes,
            /*bStartKeyExclusive=*/true, bStrictByteBound);
        result.m_u64BytesRead = page.m_u64BytesRead;
        result.m_bOversizedFirst = page.m_bOversizedFirst;
        if (!page.m_bOk) {
            // 读取失败或首条超预算都可能不完整：绝不能当成"扫完了"或"没有候选"。
            return result;
        }
        result.m_bOk = true;
        result.m_bTruncated = page.m_bHasMore;
        result.m_vEntries.reserve(page.m_vEntries.size());
        for (const MetaState::RawEntry &entry : page.m_vEntries) {
            result.m_vEntries.push_back(
                AiTaskStoreScanEntry{entry.m_strKey, entry.m_strValue});
        }
    } catch (const std::exception &) {
        result = AiTaskStoreScanPage{};
    }
    return result;
}

/* ------------------------------------------------------------------------- */
/* create                                                                    */
/* ------------------------------------------------------------------------- */

AiTaskCreateResult createAiTask(AiTaskStoreIo &io, const AiTaskCreateCommand &command,
                                const std::vector<MetaState::RawWrite> &vExtraWrites) {
    std::string strMessage;
    if (!validateCreate(command, strMessage)) {
        return createFailure(AiStoreStatus::kInvalidRequest, strMessage);
    }

    const std::string strTaskKey = keyTask(command.m_strProjectId, command.m_strTaskId);
    const AiTaskStoreRead existing = io.read(strTaskKey);
    if (!existing.m_bOk) {
        return createFailure(AiStoreStatus::kStorageFailure, "读取任务失败");
    }

    TaskRecord record;
    record.m_snapshot.m_strProjectId = command.m_strProjectId;
    record.m_snapshot.m_strTaskId = command.m_strTaskId;
    record.m_snapshot.m_strWindowId = command.m_strWindowId;
    record.m_snapshot.m_eKind = command.m_eKind;
    record.m_snapshot.m_eState = AiTaskState::kQueued;
    record.m_snapshot.m_source = command.m_source;
    record.m_snapshot.m_strInputManifestDigest = command.m_strInputManifestDigest;
    record.m_snapshot.m_strPreviewPackageId = command.m_strPreviewPackageId;
    record.m_snapshot.m_u64PreviewVersion = command.m_u64PreviewVersion;
    record.m_snapshot.m_strPreviewManifestDigest = command.m_strPreviewManifestDigest;
    record.m_snapshot.m_strEpisodeId = command.m_strEpisodeId;
    record.m_snapshot.m_u64StartUs = command.m_u64StartUs;
    record.m_snapshot.m_u64EndUs = command.m_u64EndUs;
    record.m_snapshot.m_target = command.m_target;
    record.m_snapshot.m_strModelProfileId = command.m_strModelProfileId;
    record.m_snapshot.m_u64ModelProfileRevision = command.m_u64ModelProfileRevision;
    record.m_snapshot.m_strPromptId = command.m_strPromptId;
    record.m_snapshot.m_u64PromptRevision = command.m_u64PromptRevision;
    record.m_snapshot.m_strServiceConfigDigest = command.m_strServiceConfigDigest;
    record.m_snapshot.m_strRequestParametersDigest = command.m_strRequestParametersDigest;
    record.m_snapshot.m_strConsentDigest = command.m_strConsentDigest;
    record.m_snapshot.m_strQcAnnotationBlobId = command.m_strQcAnnotationBlobId;
    record.m_snapshot.m_strQcAnnotationPath = command.m_strQcAnnotationPath;
    record.m_snapshot.m_strQcAnnotationSha256 = command.m_strQcAnnotationSha256;
    record.m_snapshot.m_vQcSegments = command.m_vQcSegments;
    record.m_snapshot.m_strCreatedBy = command.m_strCreatedBy;
    record.m_snapshot.m_i64CreatedAtMs = command.m_i64CreatedAtMs;
    record.m_snapshot.m_u64Attempt = 0;
    record.m_snapshot.m_u64MaxAttempts = kAiTaskStoreMaxAttempts;
    record.m_snapshot.m_u64CallsUsed = 0;
    record.m_snapshot.m_u64MaxHttpCalls = kAiTaskStoreMaxHttpCalls;
    record.m_snapshot.m_u64Revision = 1;
    record.m_snapshot.m_u64HistorySeq = 0;
    record.m_snapshot.m_i64ExpiresAtMs =
        command.m_i64CreatedAtMs + kAiTaskStoreDefaultExpiresMs;
    record.m_snapshot.m_i64RetainUntilMs = 0;
    record.m_snapshot.m_optFrozenDescriptor = command.m_optFrozenDescriptor;
    if (command.m_optFrozenDescriptor.has_value()) {
        std::string strDescriptorMessage;
        if (!validateAiFrozenDescriptor(*command.m_optFrozenDescriptor,
                                        strDescriptorMessage)) {
            return createFailure(::sp::engine::ai::AiStoreStatus::kInvalidRequest,
                                 strDescriptorMessage);
        }
        const AiFrozenExecutionDescriptor &descriptor = *command.m_optFrozenDescriptor;
        if (descriptor.m_strTaskId != command.m_strTaskId ||
            descriptor.m_strWindowId != command.m_strWindowId ||
            descriptor.m_eKind != command.m_eKind ||
            descriptor.m_strEpisodeId != command.m_strEpisodeId ||
            descriptor.m_u64StartUs != command.m_u64StartUs ||
            descriptor.m_u64EndUs != command.m_u64EndUs ||
            !(descriptor.m_source == command.m_source) ||
            descriptor.m_preview.m_strPackageId != command.m_strPreviewPackageId ||
            descriptor.m_preview.m_u64Version != command.m_u64PreviewVersion ||
            descriptor.m_preview.m_strManifestDigest != command.m_strPreviewManifestDigest ||
            descriptor.m_strInputManifestDigest != command.m_strInputManifestDigest) {
            return createFailure(::sp::engine::ai::AiStoreStatus::kInvalidRequest,
                                 "冻结描述符与任务创建事实不一致");
        }
    }

    if (existing.m_bFound) {
        TaskRecord stored;
        if (!parseTaskRecord(existing.m_strValue, stored)) {
            return createFailure(AiStoreStatus::kConflict, "既有任务记录不合法");
        }
        if (stored.m_snapshot.m_eState == AiTaskState::kExpired) {
            return createFailure(AiStoreStatus::kStateConflict,
                                 "任务已过期，不能由旧创建/回执重建");
        }
        // 重放只比较创建期不可变事实；运行期 revision/attempt 不参与。
        const AiTaskSnapshot &a = stored.m_snapshot;
        const AiTaskSnapshot &b = record.m_snapshot;
        const bool bSame =
            a.m_strProjectId == b.m_strProjectId && a.m_strTaskId == b.m_strTaskId &&
            a.m_strWindowId == b.m_strWindowId && a.m_eKind == b.m_eKind &&
            a.m_source == b.m_source &&
            a.m_strInputManifestDigest == b.m_strInputManifestDigest &&
            a.m_strPreviewPackageId == b.m_strPreviewPackageId &&
            a.m_u64PreviewVersion == b.m_u64PreviewVersion &&
            a.m_strPreviewManifestDigest == b.m_strPreviewManifestDigest &&
            a.m_strEpisodeId == b.m_strEpisodeId && a.m_u64StartUs == b.m_u64StartUs &&
            a.m_u64EndUs == b.m_u64EndUs && a.m_strCreatedBy == b.m_strCreatedBy &&
            a.m_strModelProfileId == b.m_strModelProfileId &&
            a.m_u64ModelProfileRevision == b.m_u64ModelProfileRevision &&
            a.m_strPromptId == b.m_strPromptId &&
            a.m_u64PromptRevision == b.m_u64PromptRevision &&
            a.m_strServiceConfigDigest == b.m_strServiceConfigDigest &&
            a.m_strRequestParametersDigest == b.m_strRequestParametersDigest &&
            a.m_strConsentDigest == b.m_strConsentDigest &&
            a.m_strQcAnnotationBlobId == b.m_strQcAnnotationBlobId &&
            a.m_strQcAnnotationPath == b.m_strQcAnnotationPath &&
            a.m_strQcAnnotationSha256 == b.m_strQcAnnotationSha256 &&
            a.m_vQcSegments == b.m_vQcSegments &&
            a.m_optFrozenDescriptor == b.m_optFrozenDescriptor &&
            targetEquals(a.m_target, b.m_target) && a.m_u64HistorySeq >= 1;
        if (!bSame) {
            return createFailure(AiStoreStatus::kConflict,
                                 "同 task_id 的创建内容不同");
        }
        AiTaskCreateResult replayed;
        replayed.m_eStatus = AiStoreStatus::kReplayed;
        replayed.m_strCode = aiStoreStatusCode(AiStoreStatus::kReplayed);
        replayed.m_strMessage = "replayed";
        replayed.m_strProjectId = command.m_strProjectId;
        replayed.m_strTaskId = command.m_strTaskId;
        replayed.m_strWindowId = command.m_strWindowId;
        replayed.m_u64Revision = a.m_u64Revision;
        return replayed;
    }

    // 任务不存在时，同键窗口或历史必须也不存在；否则是半写/外部损坏。
    const AiTaskStoreRead existingWindow =
        io.read(keyWindow(command.m_strProjectId, command.m_strTaskId,
                          command.m_strWindowId));
    if (!existingWindow.m_bOk) {
        return createFailure(AiStoreStatus::kStorageFailure, "读取窗口失败");
    }
    if (existingWindow.m_bFound) {
        return createFailure(AiStoreStatus::kConflict, "窗口已存在但任务缺失");
    }
    const AiTaskStoreRead tombstone =
        io.read(keyTombstone(command.m_strProjectId, command.m_strTaskId));
    if (!tombstone.m_bOk) {
        return createFailure(AiStoreStatus::kStorageFailure, "读取任务墓碑失败");
    }
    if (tombstone.m_bFound) {
        return createFailure(AiStoreStatus::kStateConflict,
                             "任务已过期，不能由旧回执/重试重建");
    }

    std::vector<PinAddition> vPinAdditions;
    vPinAdditions.push_back(
        PinAddition{command.m_source.m_strPackageId, command.m_source.m_u64Version,
                    AiPinRef{"task", command.m_strTaskId, command.m_strWindowId}});
    vPinAdditions.push_back(
        PinAddition{command.m_strPreviewPackageId, command.m_u64PreviewVersion,
                    AiPinRef{"preview", command.m_strTaskId, command.m_strWindowId}});
    if (command.m_eKind == AiTaskKind::kQcAdvisory) {
        vPinAdditions.push_back(PinAddition{
            command.m_target.m_quality.m_qcRef.m_strPackageId,
            command.m_target.m_quality.m_qcRef.m_u64Version,
            AiPinRef{"qc_target", command.m_strTaskId, command.m_strWindowId}});
    }
    std::vector<MetaState::RawWrite> vPinWrites;
    AiStoreStatus ePinStatus = AiStoreStatus::kStorageFailure;
    std::string strPinMessage;
    if (!preparePinWrites(io, command.m_strProjectId, vPinAdditions, vPinWrites,
                          ePinStatus, strPinMessage)) {
        return createFailure(ePinStatus, strPinMessage);
    }

    AiWindowSnapshot window;
    window.m_strProjectId = command.m_strProjectId;
    window.m_strTaskId = command.m_strTaskId;
    window.m_strWindowId = command.m_strWindowId;
    window.m_strEpisodeId = command.m_strEpisodeId;
    window.m_u64StartUs = command.m_u64StartUs;
    window.m_u64EndUs = command.m_u64EndUs;
    window.m_eState = AiWindowState::kPending;
    window.m_u64Attempt = 0;
    window.m_u64Revision = 1;

    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), strTaskKey,
                                        encodeTask(record)));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(),
        keyWindow(command.m_strProjectId, command.m_strTaskId, command.m_strWindowId),
        encodeWindow(window)));
    vWrites.insert(vWrites.end(), vPinWrites.begin(), vPinWrites.end());
    appendHistory(vWrites, record, kEventCreated, command.m_i64CreatedAtMs,
                  kTaskStateQueued, command.m_strWindowId, std::string(), std::string(),
                  std::string());
    // 历史追加会推进 record.history_seq，但任务键已在上面编码；重建任务值保证同批一致。
    vWrites[0] = MetaState::rawPut(MetaState::cfMeta(), strTaskKey, encodeTask(record));
    vWrites.insert(vWrites.end(), vExtraWrites.begin(), vExtraWrites.end());

    if (!io.writeBatch(vWrites)) {
        return createFailure(AiStoreStatus::kStorageFailure,
                             "创建任务批次未确认落盘");
    }

    AiTaskCreateResult result;
    result.m_eStatus = AiStoreStatus::kApplied;
    result.m_strCode = aiStoreStatusCode(AiStoreStatus::kApplied);
    result.m_strMessage = "created";
    result.m_strProjectId = command.m_strProjectId;
    result.m_strTaskId = command.m_strTaskId;
    result.m_strWindowId = command.m_strWindowId;
    result.m_u64Revision = record.m_snapshot.m_u64Revision;
    return result;
}

/* ------------------------------------------------------------------------- */
/* claim                                                                     */
/* ------------------------------------------------------------------------- */

AiTaskLeaseReadResult checkAiTaskLease(AiTaskStoreIo &io, const std::string &strProjectId,
                                       const std::string &strTaskId,
                                       const std::string &strOwnerUserId,
                                       const std::string &strLeaseDigest,
                                       const std::string &strSessionDigest,
                                       std::int64_t i64NowMs, bool bRequireRunning) {
    AiTaskLeaseReadResult result;
    if (!isBoundedText(strProjectId, 128, false) || !isAiStoreId(strTaskId) ||
        strOwnerUserId.empty() || !isAiStoreDigest(strLeaseDigest)) {
        result.m_eStatus = AiStoreStatus::kInvalidRequest;
        result.m_strCode = aiStoreStatusCode(AiStoreStatus::kInvalidRequest);
        result.m_strMessage = "lease 复核输入非法";
        return result;
    }
    TaskRecord task;
    AiStoreStatus eStatus = AiStoreStatus::kStorageFailure;
    std::string strMessage;
    if (!readTask(io, strProjectId, strTaskId, task, eStatus, strMessage)) {
        result.m_eStatus = eStatus;
        result.m_strCode = aiStoreStatusCode(eStatus);
        result.m_strMessage = strMessage;
        return result;
    }
    if (bRequireRunning && task.m_snapshot.m_eState != AiTaskState::kRunning) {
        result.m_eStatus = AiStoreStatus::kStateConflict;
        result.m_strCode = aiStoreStatusCode(AiStoreStatus::kStateConflict);
        result.m_strMessage = "任务不在运行态";
        return result;
    }
    if (task.m_snapshot.m_strOwnerUserId != strOwnerUserId ||
        task.m_strLeaseDigest != strLeaseDigest) {
        result.m_eStatus = AiStoreStatus::kLeaseConflict;
        result.m_strCode = aiStoreStatusCode(AiStoreStatus::kLeaseConflict);
        result.m_strMessage = "owner 或 lease 不匹配";
        return result;
    }
    if (i64NowMs >= task.m_i64LeaseExpiresMs) {
        result.m_eStatus = AiStoreStatus::kLeaseExpired;
        result.m_strCode = aiStoreStatusCode(AiStoreStatus::kLeaseExpired);
        result.m_strMessage = "lease 已过期";
        return result;
    }
    // 精确会话绑定：从同 attempt 的领取记录读取冻结会话摘要并逐字比较。
    const AiTaskStoreRead attemptRaw = io.read(
        keyAttempt(strProjectId, strTaskId, task.m_snapshot.m_u64Attempt));
    if (!attemptRaw.m_bOk) {
        result.m_eStatus = AiStoreStatus::kStorageFailure;
        result.m_strCode = aiStoreStatusCode(AiStoreStatus::kStorageFailure);
        result.m_strMessage = "attempt 读取失败";
        return result;
    }
    Json jsAttempt;
    std::string strBoundSession;
    if (!attemptRaw.m_bFound ||
        !parseStoredJson(attemptRaw.m_strValue, jsAttempt) ||
        !jsonString(jsAttempt, "session_digest", strBoundSession) ||
        strBoundSession.empty() || strBoundSession != strSessionDigest) {
        result.m_eStatus = AiStoreStatus::kLeaseConflict;
        result.m_strCode = aiStoreStatusCode(AiStoreStatus::kLeaseConflict);
        result.m_strMessage = "领取会话不匹配";
        return result;
    }
    result.m_eStatus = AiStoreStatus::kFound;
    result.m_strCode = aiStoreStatusCode(AiStoreStatus::kFound);
    result.m_task = task.m_snapshot;
    return result;
}

AiTaskClaimResult claimAiTask(AiTaskStoreIo &io, const AiTaskClaimCommand &command) {
    std::string strMessage;
    if (!validateClaim(command, strMessage)) {
        return claimFailure(AiStoreStatus::kInvalidRequest, strMessage);
    }

    TaskRecord task;
    AiStoreStatus eStatus = AiStoreStatus::kStorageFailure;
    if (!readTask(io, command.m_strProjectId, command.m_strTaskId, task, eStatus,
                  strMessage)) {
        return claimFailure(eStatus, strMessage);
    }

    if (task.m_snapshot.m_eState == AiTaskState::kRunning) {
        const bool bReplay =
            command.m_u64ExpectedAttempt <
                std::numeric_limits<std::uint64_t>::max() &&
            command.m_u64ExpectedAttempt + 1 == task.m_snapshot.m_u64Attempt &&
            task.m_snapshot.m_strOwnerUserId == command.m_strOwnerUserId &&
            task.m_strLeaseDigest == command.m_strLeaseDigest &&
            task.m_i64LeaseExpiresMs == command.m_i64LeaseExpiresMs;
        if (!bReplay) {
            return claimFailure(AiStoreStatus::kLeaseConflict,
                                "任务已被领取或 lease 不同");
        }
        AiTaskClaimResult replayed;
        replayed.m_eStatus = AiStoreStatus::kReplayed;
        replayed.m_strCode = aiStoreStatusCode(AiStoreStatus::kReplayed);
        replayed.m_strMessage = "replayed";
        replayed.m_u64Revision = task.m_snapshot.m_u64Revision;
        replayed.m_u64Attempt = task.m_snapshot.m_u64Attempt;
        return replayed;
    }
    if (task.m_snapshot.m_eState != AiTaskState::kQueued) {
        return claimFailure(AiStoreStatus::kStateConflict, "任务不在可领取状态");
    }
    if (command.m_u64ExpectedAttempt != task.m_snapshot.m_u64Attempt) {
        return claimFailure(AiStoreStatus::kLeaseConflict, "领取 attempt 已过期");
    }
    if (task.m_snapshot.m_u64Attempt + 1 > task.m_snapshot.m_u64MaxAttempts) {
        return claimFailure(AiStoreStatus::kStateConflict, "执行尝试已耗尽");
    }

    const std::uint64_t u64NewAttempt = task.m_snapshot.m_u64Attempt + 1;
    task.m_snapshot.m_u64Attempt = u64NewAttempt;
    task.m_snapshot.m_eState = AiTaskState::kRunning;
    task.m_snapshot.m_strOwnerUserId = command.m_strOwnerUserId;
    task.m_strLeaseDigest = command.m_strLeaseDigest;
    task.m_i64LeaseExpiresMs = command.m_i64LeaseExpiresMs;
    task.m_snapshot.m_bHasStartedAt = true;
    task.m_snapshot.m_i64StartedAtMs = command.m_i64NowMs;
    task.m_snapshot.m_u64Revision += 1;

    Json jsAttempt{{"schema", "sp_ai_attempt_v1"},
                   {"project_id", command.m_strProjectId},
                   {"task_id", command.m_strTaskId},
                   {"attempt", u64NewAttempt},
                   {"owner_user_id", command.m_strOwnerUserId},
                   {"lease_digest", command.m_strLeaseDigest},
                   {"lease_expires_ms", command.m_i64LeaseExpiresMs},
                   {"session_digest", command.m_strSessionDigest.empty()
                                          ? Json(nullptr)
                                          : Json(command.m_strSessionDigest)},
                   {"started_at_ms", command.m_i64NowMs}};

    std::vector<MetaState::RawWrite> vWrites;
    appendHistory(vWrites, task, kEventClaimed, command.m_i64NowMs, kTaskStateRunning,
                  std::string(), std::string(), std::string(), std::string());
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), keyAttempt(command.m_strProjectId, command.m_strTaskId,
                                        u64NewAttempt),
        canonicalJson(jsAttempt)));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), keyTask(command.m_strProjectId, command.m_strTaskId),
        encodeTask(task)));

    if (!io.writeBatch(vWrites)) {
        return claimFailure(AiStoreStatus::kStorageFailure, "领取批次未确认落盘");
    }

    AiTaskClaimResult result;
    result.m_eStatus = AiStoreStatus::kApplied;
    result.m_strCode = aiStoreStatusCode(AiStoreStatus::kApplied);
    result.m_strMessage = "claimed";
    result.m_u64Revision = task.m_snapshot.m_u64Revision;
    result.m_u64Attempt = u64NewAttempt;
    return result;
}

/* ------------------------------------------------------------------------- */
/* begin-call                                                                */
/* ------------------------------------------------------------------------- */

AiWindowCallResult beginAiWindowCall(AiTaskStoreIo &io,
                                     const AiWindowCallCommand &command) {
    std::string strMessage;
    if (!validateCall(command, strMessage)) {
        return callFailure(AiStoreStatus::kInvalidRequest, strMessage);
    }

    TaskRecord task;
    AiStoreStatus eStatus = AiStoreStatus::kStorageFailure;
    if (!readTask(io, command.m_strProjectId, command.m_strTaskId, task, eStatus,
                  strMessage)) {
        return callFailure(eStatus, strMessage);
    }
    if (!leaseMatches(task, command.m_strOwnerUserId, command.m_u64Attempt,
                      command.m_strLeaseDigest, command.m_i64NowMs, eStatus,
                      strMessage)) {
        return callFailure(eStatus, strMessage);
    }
    if (task.m_snapshot.m_strWindowId != command.m_strWindowId) {
        return callFailure(AiStoreStatus::kConflict, "window 不属于该任务");
    }

    AiWindowSnapshot window;
    if (!readWindow(io, command.m_strProjectId, command.m_strTaskId,
                    command.m_strWindowId, window, eStatus, strMessage)) {
        return callFailure(eStatus, strMessage);
    }

    const std::string strCallKey =
        keyCall(command.m_strProjectId, command.m_strTaskId, command.m_strCallKey);
    const AiTaskStoreRead existingCall = io.read(strCallKey);
    if (!existingCall.m_bOk) {
        return callFailure(AiStoreStatus::kStorageFailure, "读取 call marker 失败");
    }
    if (existingCall.m_bFound) {
        Json jsCall;
        if (!parseStoredJson(existingCall.m_strValue, jsCall)) {
            return callFailure(AiStoreStatus::kConflict, "既有 call marker 不合法");
        }
        const bool bHasAnchorFields = jsCall.contains("evidence_manifest_digest");
        if (!fieldsOk(jsCall,
                      bHasAnchorFields
                          ? std::vector<std::string>{"schema", "project_id", "task_id",
                                                     "window_id", "attempt", "call_key",
                                                     "request_digest",
                                                     "evidence_manifest_digest",
                                                     "evidence_manifest_json", "call_number",
                                                     "authorized_at_ms"}
                          : std::vector<std::string>{"schema", "project_id", "task_id",
                                                     "window_id", "attempt", "call_key",
                                                     "request_digest", "call_number",
                                                     "authorized_at_ms"},
                      nullptr)) {
            return callFailure(AiStoreStatus::kConflict, "既有 call marker 不合法");
        }
        std::string strSchema;
        std::string strStoredProject;
        std::string strStoredTask;
        std::string strStoredWindow;
        std::string strStoredKey;
        std::string strStoredDigest;
        std::uint64_t u64StoredAttempt = 0;
        std::uint64_t u64StoredNumber = 0;
        std::int64_t i64AuthorizedAt = 0;
        std::optional<std::string> optStoredEvidence;
        std::optional<std::string> optStoredAnchor;
        if (!jsonString(jsCall, "schema", strSchema) ||
            strSchema != kCallSchema ||
            !jsonString(jsCall, "project_id", strStoredProject) ||
            strStoredProject != command.m_strProjectId ||
            !jsonString(jsCall, "task_id", strStoredTask) ||
            strStoredTask != command.m_strTaskId ||
            !jsonString(jsCall, "window_id", strStoredWindow) ||
            strStoredWindow != command.m_strWindowId ||
            !jsonUint64(jsCall, "attempt", u64StoredAttempt) ||
            !jsonString(jsCall, "call_key", strStoredKey) ||
            strStoredKey != command.m_strCallKey ||
            !jsonString(jsCall, "request_digest", strStoredDigest) ||
            !jsonUint64(jsCall, "call_number", u64StoredNumber) ||
            !jsonInt64(jsCall, "authorized_at_ms", i64AuthorizedAt)) {
            return callFailure(AiStoreStatus::kConflict, "call marker 身份不合法");
        }
        if (bHasAnchorFields &&
            (!jsonNullableString(jsCall, "evidence_manifest_digest", optStoredEvidence) ||
             !jsonNullableString(jsCall, "evidence_manifest_json", optStoredAnchor))) {
            return callFailure(AiStoreStatus::kConflict, "call marker 锚字段不合法");
        }
        if (u64StoredAttempt != command.m_u64Attempt ||
            strStoredDigest != command.m_strRequestDigest ||
            optStoredEvidence.value_or(std::string()) !=
                command.m_strEvidenceManifestDigest ||
            optStoredAnchor.value_or(std::string()) != command.m_strEvidenceManifestJson) {
            return callFailure(AiStoreStatus::kConflict,
                               "同 call_key 的 attempt/request/evidence 不同");
        }
        AiWindowCallResult replayed;
        replayed.m_eStatus = AiStoreStatus::kReplayed;
        replayed.m_strCode = aiStoreStatusCode(AiStoreStatus::kReplayed);
        replayed.m_strMessage = "replayed; no second send";
        replayed.m_strCallId = command.m_strCallKey;
        replayed.m_u64CallNumber = u64StoredNumber;
        replayed.m_bAuthorized = false;
        replayed.m_u64Revision = task.m_snapshot.m_u64Revision;
        return replayed;
    }

    if (task.m_snapshot.m_u64CallsUsed >= task.m_snapshot.m_u64MaxHttpCalls) {
        return callFailure(AiStoreStatus::kBudgetExhausted,
                           "模型调用预算已用完，不退款");
    }
    if (window.m_eState != AiWindowState::kPending) {
        return callFailure(AiStoreStatus::kStateConflict,
                           "窗口不在可发起调用的状态");
    }

    const std::uint64_t u64CallNumber = task.m_snapshot.m_u64CallsUsed + 1;
    task.m_snapshot.m_u64CallsUsed = u64CallNumber;
    task.m_snapshot.m_u64Revision += 1;
    window.m_eState = AiWindowState::kRunning;
    window.m_u64Attempt = command.m_u64Attempt;
    window.m_strCallId = command.m_strCallKey;
    window.m_u64Revision += 1;

    Json jsCall{{"schema", kCallSchema},
                {"project_id", command.m_strProjectId},
                {"task_id", command.m_strTaskId},
                {"window_id", command.m_strWindowId},
                {"attempt", command.m_u64Attempt},
                {"call_key", command.m_strCallKey},
                {"request_digest", command.m_strRequestDigest},
                {"evidence_manifest_digest",
                 command.m_strEvidenceManifestDigest.empty()
                     ? Json(nullptr)
                     : Json(command.m_strEvidenceManifestDigest)},
                {"evidence_manifest_json", command.m_strEvidenceManifestJson.empty()
                                    ? Json(nullptr)
                                    : Json(command.m_strEvidenceManifestJson)},
                {"call_number", u64CallNumber},
                {"authorized_at_ms", command.m_i64NowMs}};

    std::vector<MetaState::RawWrite> vWrites;
    appendHistory(vWrites, task, kEventCallAuthorized, command.m_i64NowMs,
                  kWindowStateRunning, command.m_strWindowId, command.m_strCallKey,
                  std::string(), std::string());
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), strCallKey,
                                        canonicalJson(jsCall)));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(),
        keyWindow(command.m_strProjectId, command.m_strTaskId, command.m_strWindowId),
        encodeWindow(window)));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), keyTask(command.m_strProjectId, command.m_strTaskId),
        encodeTask(task)));

    if (!io.writeBatch(vWrites)) {
        return callFailure(AiStoreStatus::kStorageFailure, "call 授权批次未确认落盘");
    }

    AiWindowCallResult result;
    result.m_eStatus = AiStoreStatus::kApplied;
    result.m_strCode = aiStoreStatusCode(AiStoreStatus::kApplied);
    result.m_strMessage = "authorized";
    result.m_strCallId = command.m_strCallKey;
    result.m_u64CallNumber = u64CallNumber;
    result.m_bAuthorized = true;
    result.m_u64Revision = task.m_snapshot.m_u64Revision;
    return result;
}

/* ------------------------------------------------------------------------- */
/* 窗口结果                                                                  */
/* ------------------------------------------------------------------------- */

AiWindowResultResult recordAiWindowResult(AiTaskStoreIo &io,
                                          const AiWindowResultCommand &command) {
    std::string strMessage;
    if (!validateResult(command, strMessage)) {
        return resultFailure(AiStoreStatus::kInvalidRequest, strMessage);
    }

    TaskRecord task;
    AiStoreStatus eStatus = AiStoreStatus::kStorageFailure;
    if (!readTask(io, command.m_strProjectId, command.m_strTaskId, task, eStatus,
                  strMessage)) {
        return resultFailure(eStatus, strMessage);
    }
    if (!leaseMatches(task, command.m_strOwnerUserId, command.m_u64Attempt,
                      command.m_strLeaseDigest, command.m_i64NowMs, eStatus,
                      strMessage)) {
        return resultFailure(eStatus, strMessage);
    }
    if (task.m_snapshot.m_strWindowId != command.m_strWindowId) {
        return resultFailure(AiStoreStatus::kConflict, "window 不属于该任务");
    }

    AiWindowSnapshot window;
    if (!readWindow(io, command.m_strProjectId, command.m_strTaskId,
                    command.m_strWindowId, window, eStatus, strMessage)) {
        return resultFailure(eStatus, strMessage);
    }

    // call marker 必须是本任务/本窗口/本 attempt 的已授权记录。
    const AiTaskStoreRead rawCall =
        io.read(keyCall(command.m_strProjectId, command.m_strTaskId, command.m_strCallKey));
    if (!rawCall.m_bOk) {
        return resultFailure(AiStoreStatus::kStorageFailure, "读取 call marker 失败");
    }
    if (!rawCall.m_bFound) {
        return resultFailure(AiStoreStatus::kStateConflict, "call 未经授权");
    }
    {
        Json jsCall;
        if (!parseStoredJson(rawCall.m_strValue, jsCall)) {
            return resultFailure(AiStoreStatus::kConflict, "call marker 不合法");
        }
        std::string strProject;
        std::string strTask;
        std::string strWindow;
        std::uint64_t u64Attempt = 0;
        if (!jsonString(jsCall, "project_id", strProject) ||
            strProject != command.m_strProjectId ||
            !jsonString(jsCall, "task_id", strTask) || strTask != command.m_strTaskId ||
            !jsonString(jsCall, "window_id", strWindow) ||
            strWindow != command.m_strWindowId ||
            !jsonUint64(jsCall, "attempt", u64Attempt) ||
            u64Attempt != command.m_u64Attempt) {
            return resultFailure(AiStoreStatus::kLeaseConflict,
                                 "call 不属于当前 attempt/window");
        }
    }

    const std::string strResultDigest = resultDigestOf(command);
    const bool bTerminal = window.m_eState == AiWindowState::kSucceeded ||
                           window.m_eState == AiWindowState::kRetryable ||
                           window.m_eState == AiWindowState::kInvalid ||
                           window.m_eState == AiWindowState::kMissing ||
                           window.m_eState == AiWindowState::kConflict ||
                           window.m_eState == AiWindowState::kExpired;
    if (bTerminal) {
        if (window.m_strResultDigest == strResultDigest) {
            AiWindowResultResult replayed;
            replayed.m_eStatus = AiStoreStatus::kReplayed;
            replayed.m_strCode = aiStoreStatusCode(AiStoreStatus::kReplayed);
            replayed.m_strMessage = "replayed window result";
            replayed.m_u64Revision = task.m_snapshot.m_u64Revision;
            replayed.m_eWindowState = window.m_eState;
            replayed.m_optResult = window.m_optResult;
            return replayed;
        }
        return resultFailure(AiStoreStatus::kResultConflict,
                             "同窗口已有不同结果，原结果保留");
    }
    if (window.m_eState != AiWindowState::kRunning) {
        return resultFailure(AiStoreStatus::kStateConflict,
                             "窗口尚未进入运行态");
    }
    if (window.m_strCallId != command.m_strCallKey) {
        return resultFailure(AiStoreStatus::kStateConflict,
                             "结果 call 不是当前窗口的授权调用");
    }

    window.m_u64Attempt = command.m_u64Attempt;
    window.m_strResultDigest = strResultDigest;
    if (command.m_eOutcome == AiWindowOutcome::kSucceeded) {
        window.m_eState = AiWindowState::kSucceeded;
        window.m_optResult = command.m_optResult;
        window.m_strErrorCode.clear();
    } else {
        switch (command.m_eOutcome) {
            case AiWindowOutcome::kRetryable:
                window.m_eState = AiWindowState::kRetryable;
                break;
            case AiWindowOutcome::kInvalid:
                window.m_eState = AiWindowState::kInvalid;
                break;
            case AiWindowOutcome::kMissing:
                window.m_eState = AiWindowState::kMissing;
                break;
            case AiWindowOutcome::kSucceeded:
                break;
        }
        window.m_optResult.reset();
        window.m_strErrorCode = command.m_strErrorCode;
    }
    window.m_u64Revision += 1;
    task.m_snapshot.m_u64Revision += 1;

    std::vector<MetaState::RawWrite> vWrites;
    if (command.m_eOutcome == AiWindowOutcome::kSucceeded) {
        const AiResultRef &ref = *command.m_optResult;
        const AiTaskStoreRead existingPin =
            io.read(keyPin(command.m_strProjectId, ref.m_strPackageId, ref.m_u64Version));
        if (!existingPin.m_bOk) {
            return resultFailure(AiStoreStatus::kStorageFailure, "读取结果 pin 失败");
        }
        AiPinRecord pin;
        pin.m_strProjectId = command.m_strProjectId;
        pin.m_strPackageId = ref.m_strPackageId;
        pin.m_u64Version = ref.m_u64Version;
        if (existingPin.m_bFound) {
            if (!parsePinRecord(existingPin.m_strValue, pin) ||
                pin.m_strProjectId != command.m_strProjectId ||
                pin.m_strPackageId != ref.m_strPackageId ||
                pin.m_u64Version != ref.m_u64Version) {
                return resultFailure(AiStoreStatus::kConflict, "既有结果 pin 不合法");
            }
        }
        AiPinRecord nextPin;
        bool bPinChanged = true;
        if (!addPinRef(pin,
                       AiPinRef{"result", command.m_strTaskId, command.m_strWindowId},
                       nextPin, bPinChanged)) {
            return resultFailure(AiStoreStatus::kCapacityExceeded, "结果 pin 引用数超限");
        }
        if (bPinChanged) {
            vWrites.push_back(MetaState::rawPut(
                MetaState::cfMeta(),
                keyPin(command.m_strProjectId, ref.m_strPackageId, ref.m_u64Version),
                encodePin(nextPin)));
        }
    }

    appendHistory(vWrites, task, kEventWindowRecorded, command.m_i64NowMs,
                  windowStateCode(window.m_eState), command.m_strWindowId,
                  command.m_strCallKey, window.m_strErrorCode, strResultDigest);
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(),
        keyWindow(command.m_strProjectId, command.m_strTaskId, command.m_strWindowId),
        encodeWindow(window)));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), keyTask(command.m_strProjectId, command.m_strTaskId),
        encodeTask(task)));

    if (!io.writeBatch(vWrites)) {
        return resultFailure(AiStoreStatus::kStorageFailure, "窗口结果批次未确认落盘");
    }

    AiWindowResultResult result;
    result.m_eStatus = AiStoreStatus::kApplied;
    result.m_strCode = aiStoreStatusCode(AiStoreStatus::kApplied);
    result.m_strMessage = "recorded";
    result.m_u64Revision = task.m_snapshot.m_u64Revision;
    result.m_eWindowState = window.m_eState;
    result.m_optResult = window.m_optResult;
    return result;
}

/* ------------------------------------------------------------------------- */
/* 成功结果                                                                  */
/* ------------------------------------------------------------------------- */

std::string encodeWindowResultRecord(const AiWindowResultCommand &command,
                                     AiTaskKind eKind, const Json &jsResult,
                                     const Json &jsProjection) {
    Json js{{"schema", kStoredResultSchema},
            {"project_id", command.m_strProjectId},
            {"task_id", command.m_strTaskId},
            {"window_id", command.m_strWindowId},
            {"kind", taskKindCode(eKind)},
            {"attempt", command.m_u64Attempt},
            {"call_id", command.m_strCallKey},
            {"request_digest", command.m_strRequestDigest},
            {"evidence_digest", command.m_strEvidenceManifestDigest},
            {"result_digest", command.m_strResultDigest},
            {"result", jsResult},
            {"projection", jsProjection}};
    return canonicalJson(js);
}

bool parseWindowResultRecord(const std::string &strValue, AiWindowStoredResult &result) {
    Json js;
    if (!parseStoredJson(strValue, js)) return false;
    if (!fieldsOk(js,
                  {"schema", "project_id", "task_id", "window_id", "kind", "attempt",
                   "call_id", "request_digest", "evidence_digest", "result_digest",
                   "result", "projection"},
                  nullptr)) {
        return false;
    }
    std::string strSchema;
    std::string strKind;
    if (!jsonString(js, "schema", strSchema) || strSchema != kStoredResultSchema ||
        !jsonString(js, "project_id", result.m_strProjectId) ||
        !jsonString(js, "task_id", result.m_strTaskId) ||
        !jsonString(js, "window_id", result.m_strWindowId) ||
        !jsonString(js, "kind", strKind) ||
        !jsonUint64(js, "attempt", result.m_u64Attempt) ||
        !jsonString(js, "call_id", result.m_strCallId) ||
        !jsonString(js, "request_digest", result.m_strRequestDigest) ||
        !jsonString(js, "evidence_digest", result.m_strEvidenceDigest) ||
        !jsonString(js, "result_digest", result.m_strResultDigest)) {
        return false;
    }
    AiTaskKind eKind = AiTaskKind::kAnnotationCandidate;
    if (!parseTaskKind(strKind, eKind)) return false;
    (void)eKind;
    const auto iterResult = js.find("result");
    const auto iterProjection = js.find("projection");
    if (iterResult == js.end() || !iterResult->is_object() ||
        iterProjection == js.end() || !iterProjection->is_array() ||
        !isAiStoreDigest(result.m_strResultDigest) ||
        !isAiStoreDigest(result.m_strRequestDigest) ||
        !isAiStoreDigest(result.m_strEvidenceDigest)) {
        return false;
    }
    std::string strDigest;
    try {
        strDigest = jsonDigest(*iterResult);
    } catch (const std::exception &) {
        return false;
    }
    if (strDigest != result.m_strResultDigest) return false;
    result.m_jsResult = *iterResult;
    result.m_jsProjection = *iterProjection;
    return true;
}

AiWindowSuccessResult recordAiWindowSuccessAndFinalize(
    AiTaskStoreIo &io, const AiWindowResultCommand &command) {
    auto fail = [](AiStoreStatus eStatus, const std::string &strMessage) {
        AiWindowSuccessResult result;
        result.m_eStatus = eStatus;
        result.m_strCode = aiStoreStatusCode(eStatus);
        result.m_strMessage = strMessage;
        return result;
    };
    std::string strMessage;
    if (!validateResult(command, strMessage) ||
        command.m_eOutcome != AiWindowOutcome::kSucceeded ||
        command.m_strResultJson.empty()) {
        return fail(AiStoreStatus::kInvalidRequest,
                    strMessage.empty() ? "成功结果必须带内联规范化结果" : strMessage);
    }

    TaskRecord task;
    AiStoreStatus eStatus = AiStoreStatus::kStorageFailure;
    if (!readTask(io, command.m_strProjectId, command.m_strTaskId, task, eStatus,
                  strMessage)) {
        return fail(eStatus, strMessage);
    }
    if (task.m_snapshot.m_strWindowId != command.m_strWindowId) {
        return fail(AiStoreStatus::kConflict, "window 不属于该任务");
    }

    AiWindowSnapshot window;
    if (!readWindow(io, command.m_strProjectId, command.m_strTaskId,
                    command.m_strWindowId, window, eStatus, strMessage)) {
        return fail(eStatus, strMessage);
    }

    const AiTaskStoreRead rawCall =
        io.read(keyCall(command.m_strProjectId, command.m_strTaskId, command.m_strCallKey));
    if (!rawCall.m_bOk) {
        return fail(AiStoreStatus::kStorageFailure, "读取 call marker 失败");
    }
    if (!rawCall.m_bFound) {
        return fail(AiStoreStatus::kStateConflict, "call 未经授权");
    }
    {
        Json jsCall;
        if (!parseStoredJson(rawCall.m_strValue, jsCall)) {
            return fail(AiStoreStatus::kConflict, "call marker 不合法");
        }
        std::string strProject;
        std::string strTask;
        std::string strWindow;
        std::string strRequestDigest;
        std::string strEvidenceDigest;
        std::uint64_t u64Attempt = 0;
        if (!jsonString(jsCall, "project_id", strProject) ||
            strProject != command.m_strProjectId ||
            !jsonString(jsCall, "task_id", strTask) || strTask != command.m_strTaskId ||
            !jsonString(jsCall, "window_id", strWindow) ||
            strWindow != command.m_strWindowId ||
            !jsonUint64(jsCall, "attempt", u64Attempt) ||
            u64Attempt != command.m_u64Attempt ||
            !jsonString(jsCall, "request_digest", strRequestDigest) ||
            !jsonString(jsCall, "evidence_manifest_digest", strEvidenceDigest)) {
            return fail(AiStoreStatus::kLeaseConflict,
                        "call 不属于当前 attempt/window 或缺少证据摘要");
        }
        if (strRequestDigest != command.m_strRequestDigest ||
            strEvidenceDigest != command.m_strEvidenceManifestDigest) {
            return fail(AiStoreStatus::kResultConflict,
                        "结果请求摘要/证据摘要与已授权 call 不一致");
        }
    }

    const std::string strResultKey =
        keyResult(command.m_strProjectId, command.m_strTaskId, command.m_strWindowId);
    const AiTaskStoreRead existingResult = io.read(strResultKey);
    if (!existingResult.m_bOk) {
        return fail(AiStoreStatus::kStorageFailure, "读取既有成功结果失败");
    }
    AiWindowStoredResult storedResult;
    if (existingResult.m_bFound) {
        if (!parseWindowResultRecord(existingResult.m_strValue, storedResult) ||
            storedResult.m_strProjectId != command.m_strProjectId ||
            storedResult.m_strTaskId != command.m_strTaskId ||
            storedResult.m_strWindowId != command.m_strWindowId) {
            return fail(AiStoreStatus::kConflict, "既有成功结果记录不合法");
        }
        if (storedResult.m_strResultDigest != command.m_strResultDigest) {
            return fail(AiStoreStatus::kResultConflict,
                        "同窗口已有不同成功结果，原结果保留");
        }
        {
            Json jsSubmitted;
            if (!parseStoredJson(command.m_strResultJson, jsSubmitted) ||
                jsonDigest(jsSubmitted) != jsonDigest(storedResult.m_jsResult)) {
                return fail(AiStoreStatus::kResultConflict,
                            "同窗口已有不同成功结果，原结果保留");
            }
        }
        if (task.m_snapshot.m_eState == AiTaskState::kSucceeded &&
            window.m_eState == AiWindowState::kSucceeded) {
            AiWindowSuccessResult replayed;
            replayed.m_eStatus = AiStoreStatus::kReplayed;
            replayed.m_strCode = aiStoreStatusCode(AiStoreStatus::kReplayed);
            replayed.m_strMessage = "replayed successful result";
            replayed.m_u64Revision = task.m_snapshot.m_u64Revision;
            replayed.m_eTaskState = task.m_snapshot.m_eState;
            replayed.m_strResultDigest = storedResult.m_strResultDigest;
            return replayed;
        }
        return fail(AiStoreStatus::kStateConflict, "结果已存在但任务/窗口未终结");
    }

    if (!leaseMatches(task, command.m_strOwnerUserId, command.m_u64Attempt,
                      command.m_strLeaseDigest, command.m_i64NowMs, eStatus,
                      strMessage)) {
        return fail(eStatus, strMessage);
    }
    if (task.m_snapshot.m_eState != AiTaskState::kRunning) {
        return fail(AiStoreStatus::kStateConflict, "任务不在运行态");
    }
    if (window.m_eState != AiWindowState::kRunning) {
        return fail(AiStoreStatus::kStateConflict, "窗口尚未进入运行态");
    }
    if (window.m_strCallId != command.m_strCallKey) {
        return fail(AiStoreStatus::kStateConflict,
                    "结果 call 不是当前窗口的授权调用");
    }

    Json jsResult;
    Json jsProjection;
    if (!parseStoredJson(command.m_strResultJson, jsResult) || !jsResult.is_object() ||
        !parseStoredJson(command.m_strProjectionJson, jsProjection) ||
        !jsProjection.is_array()) {
        return fail(AiStoreStatus::kInvalidRequest, "规范化结果/投影不是合法 JSON");
    }
    std::string strDigest;
    try {
        strDigest = jsonDigest(jsResult);
    } catch (const std::exception &) {
        return fail(AiStoreStatus::kInvalidRequest, "规范化结果无法计算摘要");
    }
    if (strDigest != command.m_strResultDigest) {
        return fail(AiStoreStatus::kInvalidRequest, "规范化结果摘要与声明不一致");
    }

    const std::string strRecord =
        encodeWindowResultRecord(command, task.m_snapshot.m_eKind, jsResult, jsProjection);

    window.m_eState = AiWindowState::kSucceeded;
    window.m_u64Attempt = command.m_u64Attempt;
    window.m_strResultDigest = command.m_strResultDigest;
    window.m_optResult.reset();
    window.m_strErrorCode.clear();
    window.m_u64Revision += 1;

    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), strResultKey, strRecord));
    task.m_snapshot.m_u64Revision += 1;
    appendHistory(vWrites, task, kEventWindowRecorded, command.m_i64NowMs,
                  kWindowStateSucceeded, command.m_strWindowId, command.m_strCallKey,
                  std::string(), command.m_strResultDigest);
    task.m_snapshot.m_eState = AiTaskState::kSucceeded;
    task.m_snapshot.m_bHasCompletedAt = true;
    task.m_snapshot.m_i64CompletedAtMs = command.m_i64NowMs;
    task.m_snapshot.m_i64RetainUntilMs =
        command.m_i64NowMs + kAiTaskStoreResultRetainMs;
    task.m_snapshot.m_u64Revision += 1;
    appendHistory(vWrites, task, kEventTaskSucceeded, command.m_i64NowMs,
                  kTaskStateSucceeded, std::string(), std::string(), std::string(),
                  command.m_strResultDigest);
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(),
        keyWindow(command.m_strProjectId, command.m_strTaskId, command.m_strWindowId),
        encodeWindow(window)));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), keyTask(command.m_strProjectId, command.m_strTaskId),
        encodeTask(task)));

    if (!io.writeBatch(vWrites)) {
        return fail(AiStoreStatus::kStorageFailure, "成功结果批次未确认落盘");
    }

    AiWindowSuccessResult result;
    result.m_eStatus = AiStoreStatus::kApplied;
    result.m_strCode = aiStoreStatusCode(AiStoreStatus::kApplied);
    result.m_strMessage = "succeeded";
    result.m_u64Revision = task.m_snapshot.m_u64Revision;
    result.m_eTaskState = AiTaskState::kSucceeded;
    result.m_strResultDigest = command.m_strResultDigest;
    return result;
}

AiWindowResultRead getAiWindowResult(AiTaskStoreIo &io, const std::string &strProjectId,
                                     const std::string &strTaskId,
                                     const std::string &strWindowId) {
    AiWindowResultRead result;
    if (!isBoundedText(strProjectId, 128, false) || !isAiStoreId(strTaskId) ||
        !isAiStoreId(strWindowId)) {
        result.m_strCode = aiStoreStatusCode(AiStoreStatus::kInvalidRequest);
        result.m_strMessage = "project/task/window 形状非法";
        return result;
    }
    const AiTaskStoreRead raw = io.read(keyResult(strProjectId, strTaskId, strWindowId));
    if (!raw.m_bOk) {
        result.m_strCode = aiStoreStatusCode(AiStoreStatus::kStorageFailure);
        result.m_strMessage = "读取成功结果失败";
        return result;
    }
    if (!raw.m_bFound) {
        result.m_bOk = true;
        result.m_strCode = aiStoreStatusCode(AiStoreStatus::kNotFound);
        result.m_strMessage = "成功结果不存在";
        return result;
    }
    AiWindowStoredResult stored;
    if (!parseWindowResultRecord(raw.m_strValue, stored) ||
        stored.m_strProjectId != strProjectId || stored.m_strTaskId != strTaskId ||
        stored.m_strWindowId != strWindowId) {
        result.m_strCode = aiStoreStatusCode(AiStoreStatus::kConflict);
        result.m_strMessage = "成功结果记录不合法";
        return result;
    }
    result.m_bOk = true;
    result.m_bFound = true;
    result.m_strCode = aiStoreStatusCode(AiStoreStatus::kFound);
    result.m_strMessage = "ok";
    result.m_result = std::move(stored);
    return result;
}

AiWindowCallRead getAiWindowCall(AiTaskStoreIo &io, const std::string &strProjectId,
                                 const std::string &strTaskId,
                                 const std::string &strCallKey) {
    AiWindowCallRead result;
    if (!isBoundedText(strProjectId, 128, false) || !isAiStoreId(strTaskId) ||
        !isAiStoreId(strCallKey)) {
        result.m_strCode = aiStoreStatusCode(AiStoreStatus::kInvalidRequest);
        result.m_strMessage = "project/task/call 形状非法";
        return result;
    }
    const AiTaskStoreRead raw = io.read(keyCall(strProjectId, strTaskId, strCallKey));
    if (!raw.m_bOk) {
        result.m_strCode = aiStoreStatusCode(AiStoreStatus::kStorageFailure);
        result.m_strMessage = "读取 call marker 失败";
        return result;
    }
    if (!raw.m_bFound) {
        result.m_bOk = true;
        result.m_strCode = aiStoreStatusCode(AiStoreStatus::kNotFound);
        result.m_strMessage = "call marker 不存在";
        return result;
    }
    Json js;
    std::string strSchema;
    std::string strWindowId;
    std::optional<std::string> optEvidenceJson;
    if (!parseStoredJson(raw.m_strValue, js) || !fieldsOk(
            js,
            {"schema", "project_id", "task_id", "window_id", "attempt", "call_key",
             "request_digest", "evidence_manifest_digest", "evidence_manifest_json",
             "call_number", "authorized_at_ms"},
            nullptr) ||
        !jsonString(js, "schema", strSchema) || strSchema != kCallSchema ||
        !jsonString(js, "project_id", result.m_call.m_strProjectId) ||
        result.m_call.m_strProjectId != strProjectId ||
        !jsonString(js, "task_id", result.m_call.m_strTaskId) ||
        result.m_call.m_strTaskId != strTaskId ||
        !jsonString(js, "window_id", result.m_call.m_strWindowId) ||
        !jsonUint64(js, "attempt", result.m_call.m_u64Attempt) ||
        !jsonString(js, "call_key", result.m_call.m_strCallKey) ||
        result.m_call.m_strCallKey != strCallKey ||
        !jsonString(js, "request_digest", result.m_call.m_strRequestDigest) ||
        !isAiStoreDigest(result.m_call.m_strRequestDigest) ||
        !jsonString(js, "evidence_manifest_digest",
                    result.m_call.m_strEvidenceManifestDigest) ||
        !isAiStoreDigest(result.m_call.m_strEvidenceManifestDigest) ||
        !jsonNullableString(js, "evidence_manifest_json", optEvidenceJson) ||
        !optEvidenceJson.has_value()) {
        result.m_strCode = aiStoreStatusCode(AiStoreStatus::kConflict);
        result.m_strMessage = "call marker 缺少证据锚或字段不合法";
        return result;
    }
    result.m_call.m_strEvidenceManifestJson = *optEvidenceJson;
    result.m_bOk = true;
    result.m_bFound = true;
    result.m_strCode = aiStoreStatusCode(AiStoreStatus::kFound);
    result.m_strMessage = "ok";
    return result;
}

std::string aiWindowResultKey(const std::string &strProjectId,
                              const std::string &strTaskId,
                              const std::string &strWindowId) {
    return keyResult(strProjectId, strTaskId, strWindowId);
}

/* ------------------------------------------------------------------------- */
/* 终态                                                                      */
/* ------------------------------------------------------------------------- */

AiTaskFinalizeResult finalizeAiTask(AiTaskStoreIo &io,
                                    const AiTaskFinalizeCommand &command) {
    std::string strMessage;
    if (!validateFinalize(command, strMessage)) {
        return finalizeFailure(AiStoreStatus::kInvalidRequest, strMessage);
    }

    TaskRecord task;
    AiStoreStatus eStatus = AiStoreStatus::kStorageFailure;
    if (!readTask(io, command.m_strProjectId, command.m_strTaskId, task, eStatus,
                  strMessage)) {
        return finalizeFailure(eStatus, strMessage);
    }

    const AiTaskState eTargetState = command.m_eOutcome == AiTaskOutcome::kSucceeded
                                         ? AiTaskState::kSucceeded
                                         : AiTaskState::kFailed;
    if (task.m_snapshot.m_eState == AiTaskState::kSucceeded ||
        task.m_snapshot.m_eState == AiTaskState::kFailed ||
        task.m_snapshot.m_eState == AiTaskState::kExpired) {
        if (task.m_snapshot.m_eState != eTargetState) {
            return finalizeFailure(AiStoreStatus::kStateConflict,
                                   "任务已处于另一终态");
        }
        AiTaskFinalizeResult replayed;
        replayed.m_eStatus = AiStoreStatus::kReplayed;
        replayed.m_strCode = aiStoreStatusCode(AiStoreStatus::kReplayed);
        replayed.m_strMessage = "replayed terminal state";
        replayed.m_u64Revision = task.m_snapshot.m_u64Revision;
        replayed.m_eTaskState = task.m_snapshot.m_eState;
        return replayed;
    }
    if (!leaseMatches(task, command.m_strOwnerUserId, command.m_u64Attempt,
                      command.m_strLeaseDigest, command.m_i64NowMs, eStatus,
                      strMessage)) {
        return finalizeFailure(eStatus, strMessage);
    }

    AiWindowSnapshot window;
    if (!readWindow(io, command.m_strProjectId, command.m_strTaskId,
                    task.m_snapshot.m_strWindowId, window, eStatus, strMessage)) {
        return finalizeFailure(eStatus, strMessage);
    }
    const bool bWindowTerminal = window.m_eState == AiWindowState::kSucceeded ||
                                 window.m_eState == AiWindowState::kRetryable ||
                                 window.m_eState == AiWindowState::kInvalid ||
                                 window.m_eState == AiWindowState::kMissing ||
                                 window.m_eState == AiWindowState::kConflict ||
                                 window.m_eState == AiWindowState::kExpired;
    if (!bWindowTerminal) {
        return finalizeFailure(AiStoreStatus::kStateConflict,
                               "窗口尚未终态，不能提交任务终态");
    }
    if (command.m_eOutcome == AiTaskOutcome::kSucceeded &&
        window.m_eState != AiWindowState::kSucceeded) {
        return finalizeFailure(AiStoreStatus::kStateConflict,
                               "窗口未成功，不能把任务标为 SUCCEEDED");
    }

    task.m_snapshot.m_eState = eTargetState;
    task.m_snapshot.m_bHasCompletedAt = true;
    task.m_snapshot.m_i64CompletedAtMs = command.m_i64NowMs;
    if (eTargetState == AiTaskState::kSucceeded &&
        task.m_snapshot.m_i64RetainUntilMs == 0) {
        task.m_snapshot.m_i64RetainUntilMs =
            command.m_i64NowMs + kAiTaskStoreResultRetainMs;
    }
    task.m_snapshot.m_u64Revision += 1;

    std::vector<MetaState::RawWrite> vWrites;
    appendHistory(vWrites, task,
                  eTargetState == AiTaskState::kSucceeded ? kEventTaskSucceeded
                                                          : kEventTaskFailed,
                  command.m_i64NowMs, taskStateCode(eTargetState), std::string(),
                  std::string(), std::string(), window.m_strResultDigest);
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), keyTask(command.m_strProjectId, command.m_strTaskId),
        encodeTask(task)));

    if (!io.writeBatch(vWrites)) {
        return finalizeFailure(AiStoreStatus::kStorageFailure, "终态批次未确认落盘");
    }

    AiTaskFinalizeResult result;
    result.m_eStatus = AiStoreStatus::kApplied;
    result.m_strCode = aiStoreStatusCode(AiStoreStatus::kApplied);
    result.m_strMessage = "finalized";
    result.m_u64Revision = task.m_snapshot.m_u64Revision;
    result.m_eTaskState = eTargetState;
    return result;
}

/* ------------------------------------------------------------------------- */
/* 过期释放                                                                  */
/* ------------------------------------------------------------------------- */

struct PinRelease {
    std::string m_strKey;
    AiPinRecord m_pin;
    bool m_bChanged = false;
};

bool queuePinRelease(AiTaskStoreIo &io, const std::string &strProjectId,
                     const std::string &strPackageId, std::uint64_t u64Version,
                     const AiPinRef &ref, std::map<std::string, PinRelease> &mapReleases,
                     AiStoreStatus &eStatus, std::string &strMessage) {
    if (strPackageId.empty() || u64Version == 0) return true;
    const std::string strKey = keyPin(strProjectId, strPackageId, u64Version);
    auto iter = mapReleases.find(strKey);
    if (iter == mapReleases.end()) {
        const AiTaskStoreRead raw = io.read(strKey);
        if (!raw.m_bOk) {
            eStatus = AiStoreStatus::kStorageFailure;
            strMessage = "读取 AI pin 失败";
            return false;
        }
        PinRelease release;
        release.m_strKey = strKey;
        release.m_pin.m_strProjectId = strProjectId;
        release.m_pin.m_strPackageId = strPackageId;
        release.m_pin.m_u64Version = u64Version;
        if (raw.m_bFound) {
            if (!parsePinRecord(raw.m_strValue, release.m_pin) ||
                release.m_pin.m_strProjectId != strProjectId ||
                release.m_pin.m_strPackageId != strPackageId ||
                release.m_pin.m_u64Version != u64Version) {
                eStatus = AiStoreStatus::kConflict;
                strMessage = "AI pin 记录不合法";
                return false;
            }
        }
        iter = mapReleases.emplace(strKey, std::move(release)).first;
    }
    const auto iterRef = std::find(iter->second.m_pin.m_vRefs.begin(),
                                   iter->second.m_pin.m_vRefs.end(), ref);
    if (iterRef != iter->second.m_pin.m_vRefs.end()) {
        iter->second.m_pin.m_vRefs.erase(iterRef);
        iter->second.m_bChanged = true;
    }
    return true;
}

AiTaskExpireResult expireAiTask(AiTaskStoreIo &io, const AiTaskExpireCommand &command) {
    auto fail = [](AiStoreStatus eStatus, const std::string &strMessage) {
        AiTaskExpireResult result;
        result.m_eStatus = eStatus;
        result.m_strCode = aiStoreStatusCode(eStatus);
        result.m_strMessage = strMessage;
        return result;
    };
    if (!isBoundedText(command.m_strProjectId, 128, false) ||
        !isAiStoreId(command.m_strTaskId) || command.m_u64ExpectedRevision == 0 ||
        command.m_i64DeadlineMs <= 0 || command.m_i64NowMs <= 0) {
        return fail(AiStoreStatus::kInvalidRequest, "过期命令身份/时间非法");
    }
    TaskRecord task;
    AiStoreStatus eStatus = AiStoreStatus::kStorageFailure;
    std::string strMessage;
    if (!readTask(io, command.m_strProjectId, command.m_strTaskId, task, eStatus,
                  strMessage)) {
        return fail(eStatus, strMessage);
    }
    AiWindowSnapshot window;
    if (!readWindow(io, command.m_strProjectId, command.m_strTaskId,
                    task.m_snapshot.m_strWindowId, window, eStatus, strMessage)) {
        return fail(eStatus, strMessage);
    }
    const AiTaskStoreRead rawTombstone =
        io.read(keyTombstone(command.m_strProjectId, command.m_strTaskId));
    if (!rawTombstone.m_bOk) {
        return fail(AiStoreStatus::kStorageFailure, "读取任务墓碑失败");
    }
    if (rawTombstone.m_bFound) {
        Json jsTombstone;
        if (!parseStoredJson(rawTombstone.m_strValue, jsTombstone)) {
            return fail(AiStoreStatus::kConflict, "任务墓碑不合法");
        }
        if (jsTombstone.value("deadline_ms", int64_t{0}) == command.m_i64DeadlineMs) {
            AiTaskExpireResult replayed;
            replayed.m_eStatus = AiStoreStatus::kReplayed;
            replayed.m_strCode = aiStoreStatusCode(AiStoreStatus::kReplayed);
            replayed.m_strMessage = "replayed task expiry";
            replayed.m_u64Revision = task.m_snapshot.m_u64Revision;
            replayed.m_eTaskState = AiTaskState::kExpired;
            return replayed;
        }
        return fail(AiStoreStatus::kConflict, "任务已用不同 deadline 过期");
    }
    if (task.m_snapshot.m_eState == AiTaskState::kExpired) {
        return fail(AiStoreStatus::kConflict, "任务已过期但墓碑缺失");
    }
    if (task.m_snapshot.m_u64Revision != command.m_u64ExpectedRevision) {
        return fail(AiStoreStatus::kConflict, "过期命令 revision 已变化");
    }
    if (task.m_snapshot.m_i64ExpiresAtMs != command.m_i64DeadlineMs) {
        return fail(AiStoreStatus::kConflict, "过期 deadline 与冻结期限不一致");
    }
    if (command.m_i64NowMs < command.m_i64DeadlineMs) {
        return fail(AiStoreStatus::kNotExpired, "任务尚未到冻结期限");
    }
    if (task.m_snapshot.m_eState == AiTaskState::kSucceeded) {
        if (task.m_snapshot.m_i64RetainUntilMs == 0 ||
            command.m_i64NowMs < task.m_snapshot.m_i64RetainUntilMs) {
            return fail(AiStoreStatus::kResultRetained,
                        "成功结果仍在短 TTL 保留期内");
        }
    }

    std::map<std::string, PinRelease> mapReleases;
    Json jsReleased = Json::array();
    auto fnRelease = [&](const std::string &strPackageId, std::uint64_t u64Version,
                         const AiPinRef &ref) {
        if (!queuePinRelease(io, command.m_strProjectId, strPackageId, u64Version, ref,
                             mapReleases, eStatus, strMessage)) {
            return false;
        }
        jsReleased.push_back(Json{{"kind", ref.m_strKind},
                                  {"task_id", ref.m_strTaskId},
                                  {"window_id", ref.m_strWindowId.empty()
                                                    ? Json(nullptr)
                                                    : Json(ref.m_strWindowId)},
                                  {"package_id", strPackageId},
                                  {"version", u64Version}});
        return true;
    };
    if (!fnRelease(task.m_snapshot.m_source.m_strPackageId,
                   task.m_snapshot.m_source.m_u64Version,
                   AiPinRef{"task", task.m_snapshot.m_strTaskId,
                            task.m_snapshot.m_strWindowId}) ||
        !fnRelease(task.m_snapshot.m_strPreviewPackageId,
                   task.m_snapshot.m_u64PreviewVersion,
                   AiPinRef{"preview", task.m_snapshot.m_strTaskId,
                            task.m_snapshot.m_strWindowId})) {
        return fail(eStatus, strMessage);
    }
    if (task.m_snapshot.m_eKind == AiTaskKind::kQcAdvisory &&
        !fnRelease(task.m_snapshot.m_target.m_quality.m_qcRef.m_strPackageId,
                   task.m_snapshot.m_target.m_quality.m_qcRef.m_u64Version,
                   AiPinRef{"qc_target", task.m_snapshot.m_strTaskId,
                            task.m_snapshot.m_strWindowId})) {
        return fail(eStatus, strMessage);
    }
    if (window.m_optResult.has_value() &&
        !fnRelease(window.m_optResult->m_strPackageId, window.m_optResult->m_u64Version,
                   AiPinRef{"result", task.m_snapshot.m_strTaskId,
                            task.m_snapshot.m_strWindowId})) {
        return fail(eStatus, strMessage);
    }

    std::vector<MetaState::RawWrite> vWrites;
    std::size_t nReleasedRefs = 0;
    for (const auto &entry : mapReleases) {
        const PinRelease &release = entry.second;
        if (!release.m_bChanged) continue;
        nReleasedRefs += 1;
        if (release.m_pin.m_vRefs.empty()) {
            vWrites.push_back(MetaState::rawDelete(MetaState::cfMeta(), release.m_strKey));
        } else {
            vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), release.m_strKey,
                                                encodePin(release.m_pin)));
        }
    }

    task.m_snapshot.m_eState = AiTaskState::kExpired;
    task.m_snapshot.m_bHasCompletedAt = true;
    task.m_snapshot.m_i64CompletedAtMs = command.m_i64NowMs;
    task.m_snapshot.m_u64Revision += 1;
    window.m_eState = AiWindowState::kExpired;
    window.m_u64Revision += 1;
    window.m_optResult.reset();
    window.m_strResultDigest.clear();
    window.m_strErrorCode = "ai_expired";

    appendHistory(vWrites, task, "task_expired", command.m_i64NowMs,
                  taskStateCode(AiTaskState::kExpired), window.m_strWindowId,
                  std::string(), "ai_expired", std::string());
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(),
        keyWindow(command.m_strProjectId, command.m_strTaskId,
                  task.m_snapshot.m_strWindowId),
        encodeWindow(window)));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), keyTask(command.m_strProjectId, command.m_strTaskId),
        encodeTask(task)));
    vWrites.push_back(MetaState::rawDelete(
        MetaState::cfMeta(),
        keyResult(command.m_strProjectId, command.m_strTaskId,
                  task.m_snapshot.m_strWindowId)));
    Json jsTombstone = {{"schema", "sp_ai_task_tombstone_v1"},
                        {"project_id", command.m_strProjectId},
                        {"task_id", command.m_strTaskId},
                        {"window_id", task.m_snapshot.m_strWindowId},
                        {"deadline_ms", command.m_i64DeadlineMs},
                        {"expired_at_ms", command.m_i64NowMs},
                        {"revision", task.m_snapshot.m_u64Revision},
                        {"released", std::move(jsReleased)}};
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), keyTombstone(command.m_strProjectId, command.m_strTaskId),
        canonicalJson(jsTombstone)));

    if (!io.writeBatch(vWrites)) {
        return fail(AiStoreStatus::kStorageFailure, "过期释放批次未确认落盘");
    }
    AiTaskExpireResult result;
    result.m_eStatus = AiStoreStatus::kApplied;
    result.m_strCode = aiStoreStatusCode(AiStoreStatus::kApplied);
    result.m_strMessage = "expired";
    result.m_u64Revision = task.m_snapshot.m_u64Revision;
    result.m_eTaskState = AiTaskState::kExpired;
    result.m_nReleasedRefs = nReleasedRefs;
    return result;
}

AiTaskExpireScanResult scanAiTaskExpireCandidates(
    AiTaskStoreIo &io, const AiTaskExpireScanRequest &request) {
    auto makeResult = [&request](AiTaskExpireScanStatus eStatus,
                                 const std::string &strMessage) {
        AiTaskExpireScanResult result;
        result.m_eStatus = eStatus;
        result.m_strCode = aiTaskExpireScanStatusCode(eStatus);
        result.m_strMessage = strMessage;
        // 失败/损坏不推进游标：调用方不能在未检查的页上宣称前进。
        result.m_strNextCursor = request.m_strAfterKey;
        return result;
    };
    if (!isBoundedText(request.m_strProjectId, 128, false) ||
        request.m_i64NowMs <= 0 || request.m_nMaxRows == 0 ||
        request.m_nMaxRows > kAiTaskExpireScanMaxRows || request.m_u64MaxBytes == 0 ||
        request.m_u64MaxBytes > kAiTaskExpireScanMaxBytes) {
        return makeResult(AiTaskExpireScanStatus::kInvalidRequest,
                          "到期扫描项目/时间/上限非法");
    }
    const std::string strPrefix = aiTaskProjectPrefix(request.m_strProjectId);
    auto fnDecodeTaskKey = [&](const std::string &strKey, std::string &strTaskId) {
        if (strKey.size() <= strPrefix.size() ||
            strKey.rfind(strPrefix, 0) != 0) {
            return false;
        }
        const std::string strSegment = strKey.substr(strPrefix.size());
        const std::optional<std::string> optTaskId = decodeSegment(strSegment);
        if (!optTaskId.has_value() || !isAiStoreId(*optTaskId)) return false;
        // 键必须与由 (project, task) 重建的规范编码逐字节一致；截断、额外后缀或非规范
        // 长度前缀都视为损坏，不得猜出任务 ID。
        if (keyTask(request.m_strProjectId, *optTaskId) != strKey) return false;
        strTaskId = *optTaskId;
        return true;
    };
    if (!request.m_strAfterKey.empty()) {
        std::string strCursorTaskId;
        if (!fnDecodeTaskKey(request.m_strAfterKey, strCursorTaskId)) {
            return makeResult(AiTaskExpireScanStatus::kInvalidRequest,
                              "到期扫描游标不属于本项目任务键");
        }
    }

    AiTaskStoreScanPage page = io.scanPrefixFrom(
        strPrefix, request.m_strAfterKey, request.m_nMaxRows, request.m_u64MaxBytes,
        /*bStrictByteBound=*/true);
    if (page.m_bOversizedFirst) {
        return makeResult(AiTaskExpireScanStatus::kByteLimitExceeded,
                          "首条任务记录超过本页字节预算，游标未前进");
    }
    if (!page.m_bOk) {
        return makeResult(AiTaskExpireScanStatus::kScanFailure,
                          "读取任务页失败，未产生候选");
    }

    AiTaskExpireScanResult result;
    result.m_strNextCursor = request.m_strAfterKey;
    result.m_bHasMore = page.m_bTruncated;
    result.m_u64BytesRead = page.m_u64BytesRead;
    std::uint64_t u64Bytes = 0;
    std::size_t nInspected = 0;
    for (const AiTaskStoreScanEntry &entry : page.m_vEntries) {
        const std::uint64_t u64EntryBytes = static_cast<std::uint64_t>(
            entry.m_strKey.size() + entry.m_strValue.size());
        if (u64EntryBytes > request.m_u64MaxBytes) {
            if (nInspected == 0) {
                // 首条记录本身超预算：空页、不前进、不把它当成接受或 EOF。即使底层缝
                // 未严格执行严格模式，这里也必须拒绝。
                return makeResult(AiTaskExpireScanStatus::kByteLimitExceeded,
                                  "首条任务记录超过本页字节预算，游标未前进");
            }
            result.m_bHasMore = true;
            break;
        }
        if (nInspected > 0 &&
            (u64Bytes > request.m_u64MaxBytes ||
             u64EntryBytes > request.m_u64MaxBytes - u64Bytes)) {
            result.m_bHasMore = true;
            break;
        }

        std::string strTaskId;
        if (!fnDecodeTaskKey(entry.m_strKey, strTaskId)) {
            return makeResult(AiTaskExpireScanStatus::kCorruptRecord,
                              "任务键不属于本项目或不是规范任务键");
        }
        TaskRecord record;
        if (!parseTaskRecord(entry.m_strValue, record)) {
            return makeResult(AiTaskExpireScanStatus::kCorruptRecord,
                              "任务记录无法严格解码");
        }
        const AiTaskSnapshot &snapshot = record.m_snapshot;
        if (snapshot.m_strProjectId != request.m_strProjectId ||
            snapshot.m_strTaskId != strTaskId) {
            return makeResult(AiTaskExpireScanStatus::kCorruptRecord,
                              "任务记录身份与键不一致");
        }
        if (snapshot.m_eState != AiTaskState::kExpired) {
            if (snapshot.m_u64Revision == 0 || snapshot.m_i64ExpiresAtMs <= 0) {
                return makeResult(AiTaskExpireScanStatus::kCorruptRecord,
                                  "任务记录缺少 revision/冻结期限");
            }
            bool bDue = false;
            switch (snapshot.m_eState) {
                case AiTaskState::kQueued:
                case AiTaskState::kFailed:
                    bDue = request.m_i64NowMs >= snapshot.m_i64ExpiresAtMs;
                    break;
                case AiTaskState::kRunning:
                    // RUNNING 任务在冻结期限之外还必须等租约到期：既有 expire apply 保持
                    // 历史确定性语义（不读时钟、不额外拦租约），候选选择侧必须避免抢占
                    // 仍活跃的 worker。
                    bDue = request.m_i64NowMs >= snapshot.m_i64ExpiresAtMs &&
                           request.m_i64NowMs >= record.m_i64LeaseExpiresMs;
                    break;
                case AiTaskState::kSucceeded:
                    // 成功结果必须同时越过任务期限与结果保留期；任一不满足都不得提前释放。
                    bDue = snapshot.m_i64RetainUntilMs > 0 &&
                           request.m_i64NowMs >= snapshot.m_i64ExpiresAtMs &&
                           request.m_i64NowMs >= snapshot.m_i64RetainUntilMs;
                    break;
                case AiTaskState::kExpired:
                    bDue = false;
                    break;
            }
            if (bDue) {
                AiTaskExpireCommand command;
                command.m_strProjectId = request.m_strProjectId;
                command.m_strTaskId = strTaskId;
                command.m_u64ExpectedRevision = snapshot.m_u64Revision;
                command.m_i64DeadlineMs = snapshot.m_i64ExpiresAtMs;
                command.m_i64NowMs = request.m_i64NowMs;
                result.m_vCandidates.push_back(std::move(command));
            }
        }
        // EXPIRED 记录不解码 deadline/revision，也不作为候选；它已由既有过期路径处理。
        u64Bytes += u64EntryBytes;
        ++nInspected;
        result.m_strNextCursor = entry.m_strKey;
    }
    result.m_u64BytesRead = u64Bytes;
    result.m_eStatus = AiTaskExpireScanStatus::kOk;
    result.m_strCode = aiTaskExpireScanStatusCode(AiTaskExpireScanStatus::kOk);
    result.m_strMessage = "ok";
    return result;
}

AiVersionPinResult checkAiVersionPinned(MetaState &meta, const std::string &strProjectId,
                                        const std::string &strPackageId,
                                        std::uint64_t u64Version) {
    AiVersionPinResult result;
    if (!isBoundedText(strProjectId, 128, false) ||
        !isBoundedText(strPackageId, 128, false) || u64Version == 0) {
        result.m_eStatus = AiVersionPinStatus::kStorageFailure;
        result.m_strCode = "invalid_request";
        result.m_strMessage = "AI pin 检查身份非法";
        return result;
    }
    try {
        MetaStateAiTaskStoreIo io(meta);
        const AiPinReadResult pin = getAiPin(io, strProjectId, strPackageId, u64Version);
        if (!pin.m_bOk) {
            result.m_eStatus = AiVersionPinStatus::kStorageFailure;
            result.m_strCode = pin.m_strCode;
            result.m_strMessage = pin.m_strMessage;
            return result;
        }
        if (!pin.m_bFound || pin.m_pin.m_vRefs.empty()) {
            result.m_eStatus = AiVersionPinStatus::kNotPinned;
            return result;
        }
        result.m_eStatus = AiVersionPinStatus::kPinned;
        result.m_strHolder = pin.m_pin.m_vRefs.front().m_strKind + "/" +
                             pin.m_pin.m_vRefs.front().m_strTaskId;
        return result;
    } catch (const std::exception &) {
        result.m_eStatus = AiVersionPinStatus::kStorageFailure;
        result.m_strCode = "database_unavailable";
        result.m_strMessage = "AI pin 检查读取失败";
        return result;
    }
}

std::string aiTaskTombstoneKey(const std::string &strProjectId,
                               const std::string &strTaskId) {
    return keyTombstone(strProjectId, strTaskId);
}

/* ------------------------------------------------------------------------- */
/* 查询                                                                      */
/* ------------------------------------------------------------------------- */

AiTaskReadResult getAiTask(AiTaskStoreIo &io, const std::string &strProjectId,
                           const std::string &strTaskId) {
    AiTaskReadResult result;
    if (!isBoundedText(strProjectId, 128, false) || !isAiStoreId(strTaskId)) {
        result.m_strCode = aiStoreStatusCode(AiStoreStatus::kInvalidRequest);
        result.m_strMessage = "project/task 形状非法";
        return result;
    }
    const AiTaskStoreRead raw = io.read(keyTask(strProjectId, strTaskId));
    if (!raw.m_bOk) {
        result.m_strCode = aiStoreStatusCode(AiStoreStatus::kStorageFailure);
        result.m_strMessage = "读取任务失败";
        return result;
    }
    if (!raw.m_bFound) {
        result.m_bOk = true;
        result.m_strCode = aiStoreStatusCode(AiStoreStatus::kNotFound);
        result.m_strMessage = "任务不存在";
        return result;
    }
    TaskRecord task;
    if (!parseTaskRecord(raw.m_strValue, task) ||
        task.m_snapshot.m_strProjectId != strProjectId ||
        task.m_snapshot.m_strTaskId != strTaskId) {
        result.m_strCode = aiStoreStatusCode(AiStoreStatus::kConflict);
        result.m_strMessage = "任务记录不合法";
        return result;
    }
    result.m_bOk = true;
    result.m_bFound = true;
    result.m_strCode = aiStoreStatusCode(AiStoreStatus::kFound);
    result.m_task = task.m_snapshot;
    return result;
}

AiWindowReadResult getAiWindow(AiTaskStoreIo &io, const std::string &strProjectId,
                               const std::string &strTaskId,
                               const std::string &strWindowId) {
    AiWindowReadResult result;
    if (!isBoundedText(strProjectId, 128, false) || !isAiStoreId(strTaskId) ||
        !isAiStoreId(strWindowId)) {
        result.m_strCode = aiStoreStatusCode(AiStoreStatus::kInvalidRequest);
        result.m_strMessage = "project/task/window 形状非法";
        return result;
    }
    AiWindowSnapshot window;
    AiStoreStatus eStatus = AiStoreStatus::kStorageFailure;
    std::string strMessage;
    if (!readWindow(io, strProjectId, strTaskId, strWindowId, window, eStatus,
                    strMessage)) {
        if (eStatus == AiStoreStatus::kNotFound) {
            result.m_bOk = true;
            result.m_strCode = aiStoreStatusCode(AiStoreStatus::kNotFound);
            result.m_strMessage = strMessage;
            return result;
        }
        result.m_strCode = aiStoreStatusCode(eStatus);
        result.m_strMessage = strMessage;
        return result;
    }
    result.m_bOk = true;
    result.m_bFound = true;
    result.m_strCode = aiStoreStatusCode(AiStoreStatus::kFound);
    result.m_window = window;
    return result;
}

AiPinReadResult getAiPin(AiTaskStoreIo &io, const std::string &strProjectId,
                         const std::string &strPackageId, std::uint64_t u64Version) {
    AiPinReadResult result;
    if (!isBoundedText(strProjectId, 128, false) ||
        !isBoundedText(strPackageId, 128, false) || u64Version == 0) {
        result.m_strCode = aiStoreStatusCode(AiStoreStatus::kInvalidRequest);
        result.m_strMessage = "pin 身份形状非法";
        return result;
    }
    const AiTaskStoreRead raw =
        io.read(keyPin(strProjectId, strPackageId, u64Version));
    if (!raw.m_bOk) {
        result.m_strCode = aiStoreStatusCode(AiStoreStatus::kStorageFailure);
        result.m_strMessage = "读取 pin 失败";
        return result;
    }
    if (!raw.m_bFound) {
        result.m_bOk = true;
        result.m_strCode = aiStoreStatusCode(AiStoreStatus::kNotFound);
        result.m_strMessage = "pin 不存在";
        return result;
    }
    AiPinRecord pin;
    if (!parsePinRecord(raw.m_strValue, pin) ||
        pin.m_strProjectId != strProjectId || pin.m_strPackageId != strPackageId ||
        pin.m_u64Version != u64Version) {
        result.m_strCode = aiStoreStatusCode(AiStoreStatus::kConflict);
        result.m_strMessage = "pin 记录不合法";
        return result;
    }
    result.m_bOk = true;
    result.m_bFound = true;
    result.m_strCode = aiStoreStatusCode(AiStoreStatus::kFound);
    result.m_pin = pin;
    return result;
}

AiHistoryReadResult listAiTaskHistory(AiTaskStoreIo &io,
                                      const std::string &strProjectId,
                                      const std::string &strTaskId,
                                      std::uint64_t u64AfterSeq, std::size_t nLimit) {
    AiHistoryReadResult result;
    if (!isBoundedText(strProjectId, 128, false) || !isAiStoreId(strTaskId) ||
        nLimit == 0 || nLimit > kAiTaskStoreMaxHistoryPage ||
        u64AfterSeq > std::numeric_limits<std::uint64_t>::max() -
                          static_cast<std::uint64_t>(nLimit) - 1) {
        result.m_strCode = aiStoreStatusCode(AiStoreStatus::kInvalidRequest);
        result.m_strMessage = "history 查询形状非法";
        return result;
    }
    for (std::size_t nIndex = 0; nIndex < nLimit; ++nIndex) {
        const std::uint64_t u64Seq =
            u64AfterSeq + static_cast<std::uint64_t>(nIndex) + 1;
        const AiTaskStoreRead raw =
            io.read(keyHistory(strProjectId, strTaskId, u64Seq));
        if (!raw.m_bOk) {
            result.m_strCode = aiStoreStatusCode(AiStoreStatus::kStorageFailure);
            result.m_strMessage = "读取历史失败";
            return result;
        }
        if (!raw.m_bFound) {
            result.m_bOk = true;
            result.m_strCode = aiStoreStatusCode(AiStoreStatus::kFound);
            result.m_strMessage = "ok";
            return result;
        }
        AiHistoryEntry entry;
        if (!parseHistoryEntry(raw.m_strValue, strProjectId, strTaskId, entry) ||
            entry.m_u64Seq != u64Seq) {
            result.m_strCode = aiStoreStatusCode(AiStoreStatus::kConflict);
            result.m_strMessage = "历史记录不合法";
            return result;
        }
        result.m_vEntries.push_back(std::move(entry));
    }
    // 再读一条判断是否还有更多；命中不加入结果。
    const std::uint64_t u64NextSeq = u64AfterSeq + static_cast<std::uint64_t>(nLimit) + 1;
    const AiTaskStoreRead rawNext =
        io.read(keyHistory(strProjectId, strTaskId, u64NextSeq));
    if (!rawNext.m_bOk) {
        result.m_strCode = aiStoreStatusCode(AiStoreStatus::kStorageFailure);
        result.m_strMessage = "读取历史失败";
        return result;
    }
    result.m_bTruncated = rawNext.m_bFound;
    result.m_bOk = true;
    result.m_strCode = aiStoreStatusCode(AiStoreStatus::kFound);
    result.m_strMessage = "ok";
    return result;
}

}  // namespace sp::engine::ai
