/**
 * @file ai_result_validate.cpp
 * @brief AI 标注 v1 / `QC_SEGMENT_REVIEW` v2 成功结果的纯校验与规范化。
 *
 * 本文件只做内存内确定性判断：不读文件/时钟/环境、不解析 HTTP、不调用模型、不修改
 * 传入结果。错误只返回稳定 code、静态文案与可选 item 下标。
 */

#include "engine/ai_result_validate.h"

#include <cmath>
#include <initializer_list>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "common/crypto.h"
#include "common/jsonutil.h"

namespace sp::engine::ai {
namespace {

constexpr const char *kTaskAnnotation = "ANNOTATION_CANDIDATE";
constexpr const char *kTaskQcReview = "QC_SEGMENT_REVIEW";

constexpr const char *kKindInterval = "interval";
constexpr const char *kKindPoint = "point";
constexpr const char *kArmLeft = "left";
constexpr const char *kArmRight = "right";
constexpr const char *kArmBoth = "both";
constexpr const char *kModalityFrame = "frame";
constexpr const char *kModalitySignal = "signal";

constexpr const char *kStatusSupported = "SUPPORTED";
constexpr const char *kStatusProblem = "PROBLEM";
constexpr const char *kStatusInsufficient = "INSUFFICIENT_EVIDENCE";

bool isLowerHexText(const std::string &strValue) {
    for (const char cChar : strValue) {
        const bool bDigit = cChar >= '0' && cChar <= '9';
        const bool bLower = cChar >= 'a' && cChar <= 'f';
        if (!bDigit && !bLower) return false;
    }
    return true;
}

bool isId32(const std::string &strValue) {
    return strValue.size() == std::size_t{32} && isLowerHexText(strValue);
}

bool isDigest64(const std::string &strValue) {
    return strValue.size() == std::size_t{64} && isLowerHexText(strValue);
}

bool isEpisodeIdText(const std::string &strValue) {
    if (strValue.empty()) return false;
    if (strValue.size() > std::size_t{1} && strValue.front() == '0') return false;
    for (const char cChar : strValue) {
        if (cChar < '0' || cChar > '9') return false;
    }
    return true;
}

bool isKnownKind(const std::string &strValue) {
    return strValue == kKindInterval || strValue == kKindPoint;
}

bool isKnownArm(const std::string &strValue) {
    return strValue == kArmLeft || strValue == kArmRight || strValue == kArmBoth;
}

bool isKnownModality(const std::string &strValue) {
    return strValue == kModalityFrame || strValue == kModalitySignal;
}

bool isKnownLimitation(const std::string &strValue) {
    return strValue == "SPARSE_FRAMES" || strValue == "OCCLUSION" ||
           strValue == "STATE_UNKNOWN" || strValue == "ACTION_UNKNOWN" ||
           strValue == "TIME_UNCERTAIN";
}

bool isKnownQcStatus(const std::string &strValue) {
    return strValue == kStatusSupported || strValue == kStatusProblem ||
           strValue == kStatusInsufficient;
}

// 是否含非空白字符：只按 ASCII 空白裁剪，非 ASCII 内容一律视为有效文本。
bool hasNonBlankText(const std::string &strValue) {
    for (const char cChar : strValue) {
        switch (cChar) {
            case ' ':
            case '\t':
            case '\n':
            case '\r':
            case '\f':
            case '\v':
                continue;
            default:
                return true;
        }
    }
    return false;
}

bool isObjectIdText(const std::string &strValue) {
    if (strValue.empty() || strValue.size() > kAiResultMaxObjectIdChars) return false;
    for (const char cChar : strValue) {
        const bool bAlpha = (cChar >= 'A' && cChar <= 'Z') || (cChar >= 'a' && cChar <= 'z');
        const bool bDigit = cChar >= '0' && cChar <= '9';
        const bool bOther = cChar == '_' || cChar == '.' || cChar == ':' || cChar == '-';
        if (!bAlpha && !bDigit && !bOther) return false;
    }
    return true;
}

/**
 * @brief 严格 UTF-8 码点计数；拒绝过长编码、孤立代理项与越界码点。
 *
 * 与 worker 的 Python `len(str)` 对齐：合法 UTF-8 文本按 Unicode 码点计数，而不是字节。
 */
std::optional<std::size_t> utf8CodePointLength(const std::string &strValue) {
    std::size_t nCount = 0;
    std::size_t nIndex = 0;
    while (nIndex < strValue.size()) {
        const auto u8Lead = static_cast<unsigned char>(strValue[nIndex]);
        std::size_t nWidth = 0;
        if (u8Lead <= 0x7FU) {
            nWidth = 1;
        } else if (u8Lead >= 0xC2U && u8Lead <= 0xDFU) {
            nWidth = 2;
        } else if (u8Lead >= 0xE0U && u8Lead <= 0xEFU) {
            nWidth = 3;
        } else if (u8Lead >= 0xF0U && u8Lead <= 0xF4U) {
            nWidth = 4;
        } else {
            return std::nullopt;
        }
        if (nIndex + nWidth > strValue.size()) return std::nullopt;

        if (nWidth >= 2) {
            const auto u8Second = static_cast<unsigned char>(strValue[nIndex + 1]);
            if ((u8Second & 0xC0U) != 0x80U) return std::nullopt;
            if (nWidth == 3) {
                if (u8Lead == 0xE0U && u8Second < 0xA0U) return std::nullopt;
                if (u8Lead == 0xEDU && u8Second > 0x9FU) return std::nullopt;
            } else if (nWidth == 4) {
                if (u8Lead == 0xF0U && u8Second < 0x90U) return std::nullopt;
                if (u8Lead == 0xF4U && u8Second > 0x8FU) return std::nullopt;
            }
        }
        if (nWidth == 3) {
            const auto u8Third = static_cast<unsigned char>(strValue[nIndex + 2]);
            if ((u8Third & 0xC0U) != 0x80U) return std::nullopt;
        } else if (nWidth == 4) {
            const auto u8Third = static_cast<unsigned char>(strValue[nIndex + 2]);
            const auto u8Fourth = static_cast<unsigned char>(strValue[nIndex + 3]);
            if ((u8Third & 0xC0U) != 0x80U || (u8Fourth & 0xC0U) != 0x80U) {
                return std::nullopt;
            }
        }
        ++nCount;
        nIndex += nWidth;
    }
    return nCount;
}

bool textLengthInRange(const Json &jsValue, std::size_t nMin, std::size_t nMax) {
    if (!jsValue.is_string()) return false;
    const auto &strValue = jsValue.get_ref<const std::string &>();
    const std::optional<std::size_t> optLength = utf8CodePointLength(strValue);
    if (!optLength.has_value()) return false;
    return *optLength >= nMin && *optLength <= nMax;
}

bool safeUnsigned(const Json &jsValue, std::uint64_t &u64Out) {
    if (jsValue.is_number_unsigned()) {
        const std::uint64_t u64Value = jsValue.get<std::uint64_t>();
        if (u64Value > kAiResultMaxSafeInteger) return false;
        u64Out = u64Value;
        return true;
    }
    if (jsValue.is_number_integer()) {
        const std::int64_t i64Value = jsValue.get<std::int64_t>();
        if (i64Value < 0) return false;
        const auto u64Value = static_cast<std::uint64_t>(i64Value);
        if (u64Value > kAiResultMaxSafeInteger) return false;
        u64Out = u64Value;
        return true;
    }
    return false;
}

bool integerEquals(const Json &jsValue, std::int64_t i64Expected) {
    if (jsValue.is_number_unsigned()) {
        return jsValue.get<std::uint64_t>() == static_cast<std::uint64_t>(i64Expected);
    }
    if (jsValue.is_number_integer()) {
        return jsValue.get<std::int64_t>() == i64Expected;
    }
    return false;
}

bool readConfidence(const Json &jsValue, std::optional<double> &optOut) {
    if (jsValue.is_null()) {
        optOut.reset();
        return true;
    }
    if (!jsValue.is_number()) return false;
    double dValue = 0.0;
    if (jsValue.is_number_unsigned()) {
        dValue = static_cast<double>(jsValue.get<std::uint64_t>());
    } else if (jsValue.is_number_integer()) {
        dValue = static_cast<double>(jsValue.get<std::int64_t>());
    } else {
        dValue = jsValue.get<double>();
    }
    if (!std::isfinite(dValue) || dValue < 0.0 || dValue > 1.0) return false;
    optOut = dValue;
    return true;
}

bool hasExactKeys(const Json &jsValue, std::initializer_list<const char *> vKeys) {
    if (!jsValue.is_object() || jsValue.size() != vKeys.size()) return false;
    for (const char *szKey : vKeys) {
        if (!jsValue.contains(szKey)) return false;
    }
    return true;
}

AiResultValidation makeFailure(AiResultStatus eStatus, const char *szMessage,
                               std::size_t nItemIndex = kAiResultNoItem) {
    AiResultValidation result;
    result.m_eStatus = eStatus;
    result.m_strCode = aiResultStatusCode(eStatus);
    result.m_strMessage = szMessage;
    result.m_nItemIndex = nItemIndex;
    return result;
}

struct ContextFailure {
    AiResultStatus m_eStatus = AiResultStatus::kInvalidContext;
    const char *m_szMessage = "invalid frozen context";
};

struct PreparedContext {
    std::set<std::string> m_setIntervalLabels;
    std::set<std::string> m_setPointLabels;
    std::set<std::string> m_setArms;
    std::set<std::string> m_setLimitations;
    std::set<std::string> m_setExpectedEvents;
    std::map<std::string, AiResultEvidenceProjection> m_mapEvidence;
    std::size_t m_nMaxTotalEvidenceRefs = kAiResultMaxTotalEvidenceRefs;
};

std::optional<ContextFailure> prepareContext(const AiResultFrozenContext &context,
                                             PreparedContext &prepared) {
    switch (context.m_eTaskKind) {
        case AiResultTaskKind::kAnnotationV1:
        case AiResultTaskKind::kQcSegmentReviewV2:
            break;
        default:
            return ContextFailure{AiResultStatus::kInvalidContext,
                                  "task kind is invalid"};
    }
    if (!isId32(context.m_strTaskId)) {
        return ContextFailure{AiResultStatus::kInvalidContext, "task id is invalid"};
    }
    if (!isEpisodeIdText(context.m_strEpisodeId)) {
        return ContextFailure{AiResultStatus::kInvalidContext, "episode id is invalid"};
    }
    if (!isId32(context.m_strWindowId)) {
        return ContextFailure{AiResultStatus::kInvalidContext, "window id is invalid"};
    }
    if (context.m_u64WindowStartUs > kAiResultMaxSafeInteger ||
        context.m_u64WindowEndUs > kAiResultMaxSafeInteger ||
        context.m_u64WindowStartUs >= context.m_u64WindowEndUs) {
        return ContextFailure{AiResultStatus::kInvalidContext, "window interval is invalid"};
    }

    if (context.m_vAllowedLimitations.size() > kAiResultMaxLimitations) {
        return ContextFailure{AiResultStatus::kInvalidContext,
                              "too many allowed limitations"};
    }
    for (const std::string &strLimitation : context.m_vAllowedLimitations) {
        if (!isKnownLimitation(strLimitation)) {
            return ContextFailure{AiResultStatus::kInvalidContext,
                                  "allowed limitation is invalid"};
        }
        if (!prepared.m_setLimitations.insert(strLimitation).second) {
            return ContextFailure{AiResultStatus::kInvalidContext,
                                  "allowed limitation is duplicated"};
        }
    }

    if (context.m_vEvidence.empty() ||
        context.m_vEvidence.size() > kAiResultMaxEvidenceManifestItems) {
        return ContextFailure{AiResultStatus::kInvalidContext,
                              "evidence manifest has invalid length"};
    }
    for (const AiResultEvidence &evidence : context.m_vEvidence) {
        if (!isId32(evidence.m_strEvidenceId)) {
            return ContextFailure{AiResultStatus::kInvalidContext,
                                  "evidence id is invalid"};
        }
        if (prepared.m_mapEvidence.contains(evidence.m_strEvidenceId)) {
            return ContextFailure{AiResultStatus::kInvalidContext,
                                  "evidence id is duplicated"};
        }
        if (!isKnownModality(evidence.m_strModality)) {
            return ContextFailure{AiResultStatus::kInvalidContext,
                                  "evidence modality is invalid"};
        }
        if (!isDigest64(evidence.m_strSha256)) {
            return ContextFailure{AiResultStatus::kInvalidContext,
                                  "evidence digest is invalid"};
        }
        if (evidence.m_optTimeUs.has_value()) {
            if (*evidence.m_optTimeUs > kAiResultMaxSafeInteger ||
                *evidence.m_optTimeUs < context.m_u64WindowStartUs ||
                *evidence.m_optTimeUs > context.m_u64WindowEndUs) {
                return ContextFailure{AiResultStatus::kInvalidContext,
                                      "evidence time is outside the window"};
            }
        }
        if (evidence.m_strLocator.has_value()) {
            const std::optional<std::size_t> optLength =
                utf8CodePointLength(*evidence.m_strLocator);
            if (!optLength.has_value() || *optLength == std::size_t{0} ||
                *optLength > std::size_t{256}) {
                return ContextFailure{AiResultStatus::kInvalidContext,
                                      "evidence locator is invalid"};
            }
        }
        if (evidence.m_strModality == kModalityFrame &&
            (!evidence.m_optTimeUs.has_value() || !evidence.m_strLocator.has_value())) {
            return ContextFailure{AiResultStatus::kInvalidContext,
                                  "frame evidence is incomplete"};
        }

        AiResultEvidenceProjection projection;
        projection.m_strEvidenceId = evidence.m_strEvidenceId;
        projection.m_strModality = evidence.m_strModality;
        projection.m_optTimeUs = evidence.m_optTimeUs;
        projection.m_strLocator = evidence.m_strLocator;
        projection.m_strSha256 = evidence.m_strSha256;
        prepared.m_mapEvidence.emplace(evidence.m_strEvidenceId,
                                       std::move(projection));
    }

    if (context.m_eTaskKind == AiResultTaskKind::kAnnotationV1) {
        // 空白名单合法：未提升的 clip 标签以 note 表达，标注项可以不引用项目标签。
        std::set<std::pair<std::string, std::string>> setLabelPairs;
        for (const AiResultLabel &label : context.m_vLabels) {
            if (!isId32(label.m_strLabelId) || !isKnownKind(label.m_strKind)) {
                return ContextFailure{AiResultStatus::kInvalidContext,
                                      "allowed label is invalid"};
            }
            if (!setLabelPairs.emplace(label.m_strKind, label.m_strLabelId).second) {
                return ContextFailure{AiResultStatus::kInvalidContext,
                                      "allowed label is duplicated"};
            }
            if (label.m_strKind == kKindInterval) {
                prepared.m_setIntervalLabels.insert(label.m_strLabelId);
            } else {
                prepared.m_setPointLabels.insert(label.m_strLabelId);
            }
        }
        if (context.m_vAllowedArms.empty()) {
            return ContextFailure{AiResultStatus::kInvalidContext,
                                  "allowed arms are empty"};
        }
        for (const std::string &strArm : context.m_vAllowedArms) {
            if (!isKnownArm(strArm)) {
                return ContextFailure{AiResultStatus::kInvalidContext,
                                      "allowed arm is invalid"};
            }
            if (!prepared.m_setArms.insert(strArm).second) {
                return ContextFailure{AiResultStatus::kInvalidContext,
                                      "allowed arm is duplicated"};
            }
        }
        if (context.m_nMaxTotalEvidenceRefs == std::size_t{0} ||
            context.m_nMaxTotalEvidenceRefs > kAiResultMaxTotalEvidenceRefs) {
            return ContextFailure{AiResultStatus::kInvalidContext,
                                  "max total evidence refs is out of range"};
        }
        prepared.m_nMaxTotalEvidenceRefs = context.m_nMaxTotalEvidenceRefs;
    } else {
        if (context.m_vExpectedEventIds.empty() ||
            context.m_vExpectedEventIds.size() > kAiResultMaxItems) {
            return ContextFailure{AiResultStatus::kInvalidContext,
                                  "expected event ids have invalid length"};
        }
        for (const std::string &strEventId : context.m_vExpectedEventIds) {
            if (!isId32(strEventId)) {
                return ContextFailure{AiResultStatus::kInvalidContext,
                                      "expected event id is invalid"};
            }
            if (!prepared.m_setExpectedEvents.insert(strEventId).second) {
                return ContextFailure{AiResultStatus::kInvalidContext,
                                      "expected event id is duplicated"};
            }
        }
    }
    return std::nullopt;
}

class ResultValidator {
public:
    ResultValidator(const Json &jsResult, const AiResultFrozenContext &context,
                    const PreparedContext &prepared)
        : m_jsResult(jsResult), m_context(context), m_prepared(prepared) {}

    AiResultValidation run();

private:
    bool fail(AiResultStatus eStatus, const char *szMessage,
              std::size_t nItemIndex = kAiResultNoItem);
    bool validateLimitations(const Json &jsLimitations, Json &jsOutLimitations);
    bool collectEvidenceIds(const Json &jsEvidenceIds, std::size_t nItemIndex,
                            const char *szEmptyMessage,
                            std::vector<std::string> &vOutIds);
    bool validateAnnotationItem(const Json &jsItem, std::size_t nItemIndex,
                                Json &jsOutItem, AiResultItemProjection &projection,
                                std::size_t &nTotalEvidenceRefs);
    bool validateQcReviewItem(const Json &jsItem, std::size_t nItemIndex,
                              Json &jsOutItem, AiResultItemProjection &projection,
                              std::set<std::string> &setSeenEvents);
    bool validateEnvelope();

    const Json &m_jsResult;
    const AiResultFrozenContext &m_context;
    const PreparedContext &m_prepared;
    AiResultValidation m_out;
};

bool ResultValidator::fail(AiResultStatus eStatus, const char *szMessage,
                           std::size_t nItemIndex) {
    m_out.m_eStatus = eStatus;
    m_out.m_strCode = aiResultStatusCode(eStatus);
    m_out.m_strMessage = szMessage;
    m_out.m_nItemIndex = nItemIndex;
    m_out.m_nEvidenceRefCount = 0;
    m_out.m_vItems.clear();
    m_out.m_mapReferencedEvidence.clear();
    m_out.m_jsNormalized = Json();
    m_out.m_strCanonicalJson.clear();
    m_out.m_strDigest.clear();
    return false;
}

bool ResultValidator::validateLimitations(const Json &jsLimitations,
                                          Json &jsOutLimitations) {
    if (!jsLimitations.is_array()) {
        return fail(AiResultStatus::kInvalidResult, "limitations is not a list");
    }
    if (jsLimitations.size() > kAiResultMaxLimitations) {
        return fail(AiResultStatus::kLimit, "too many limitations");
    }
    std::set<std::string> setSeen;
    for (const Json &jsValue : jsLimitations) {
        if (!jsValue.is_string()) {
            return fail(AiResultStatus::kInvalidResult, "limitation is not known");
        }
        const std::string &strLimitation = jsValue.get_ref<const std::string &>();
        if (!isKnownLimitation(strLimitation)) {
            return fail(AiResultStatus::kInvalidResult, "limitation is not known");
        }
        if (!setSeen.insert(strLimitation).second) {
            return fail(AiResultStatus::kInvalidResult, "duplicate limitation");
        }
        if (!m_prepared.m_setLimitations.contains(strLimitation)) {
            return fail(AiResultStatus::kLimitations,
                        "limitation is not an actual input gap");
        }
        jsOutLimitations.push_back(strLimitation);
    }
    return true;
}

bool ResultValidator::collectEvidenceIds(const Json &jsEvidenceIds,
                                         std::size_t nItemIndex,
                                         const char *szEmptyMessage,
                                         std::vector<std::string> &vOutIds) {
    if (!jsEvidenceIds.is_array()) {
        return fail(AiResultStatus::kInvalidResult, "evidence_ids is not a list",
                    nItemIndex);
    }
    if (jsEvidenceIds.size() > kAiResultMaxEvidenceIdsPerItem) {
        return fail(AiResultStatus::kLimit, "too many evidence_ids", nItemIndex);
    }
    if (szEmptyMessage != nullptr && jsEvidenceIds.empty()) {
        return fail(AiResultStatus::kEvidence, szEmptyMessage, nItemIndex);
    }
    std::set<std::string> setSeen;
    for (const Json &jsValue : jsEvidenceIds) {
        if (!jsValue.is_string()) {
            return fail(AiResultStatus::kEvidence,
                        "evidence_id is not a 32hex ID", nItemIndex);
        }
        const std::string &strEvidenceId = jsValue.get_ref<const std::string &>();
        if (!isId32(strEvidenceId)) {
            return fail(AiResultStatus::kEvidence,
                        "evidence_id is not a 32hex ID", nItemIndex);
        }
        if (!setSeen.insert(strEvidenceId).second) {
            return fail(AiResultStatus::kEvidence, "duplicate evidence_id",
                        nItemIndex);
        }
        const auto iterEvidence = m_prepared.m_mapEvidence.find(strEvidenceId);
        if (iterEvidence == m_prepared.m_mapEvidence.end()) {
            return fail(AiResultStatus::kEvidence,
                        "evidence_id is not in the materialized allowlist",
                        nItemIndex);
        }
        m_out.m_mapReferencedEvidence.emplace(iterEvidence->first,
                                              iterEvidence->second);
        vOutIds.push_back(strEvidenceId);
    }
    return true;
}

bool ResultValidator::validateAnnotationItem(const Json &jsItem,
                                             std::size_t nItemIndex,
                                             Json &jsOutItem,
                                             AiResultItemProjection &projection,
                                             std::size_t &nTotalEvidenceRefs) {
    // `label_id` 与 `note` 都是标注项的可选键：闭键集合允许 8 键（旧结果/仅一侧）
    // 或 9 键（两者都有）。缺省 `label_id` 表示 clip 标签尚未提升为项目标签，此时必须
    // 由非空 `note` 承载标签文本。QC 走独立分支，两者在那里仍是未知键。
    const bool bHasNote = jsItem.is_object() && jsItem.contains("note");
    const bool bHasLabelId = jsItem.is_object() && jsItem.contains("label_id");
    const std::size_t nExpectedKeys =
        std::size_t{7} + (bHasLabelId ? std::size_t{1} : std::size_t{0}) +
        (bHasNote ? std::size_t{1} : std::size_t{0});
    if (!jsItem.is_object() || jsItem.size() != nExpectedKeys) {
        return fail(AiResultStatus::kInvalidResult,
                    "annotation item has unknown or missing keys", nItemIndex);
    }
    for (const char *szKey : {"kind", "start_us", "end_us", "attrs",
                              "evidence_ids", "rationale", "confidence"}) {
        if (!jsItem.contains(szKey)) {
            return fail(AiResultStatus::kInvalidResult,
                        "annotation item has unknown or missing keys", nItemIndex);
        }
    }
    if (!bHasLabelId && !bHasNote) {
        return fail(AiResultStatus::kLabel,
                    "label_id or non-empty note is required", nItemIndex);
    }

    const Json &jsKind = jsItem.at("kind");
    if (!jsKind.is_string() || !isKnownKind(jsKind.get_ref<const std::string &>())) {
        return fail(AiResultStatus::kInvalidResult, "kind is invalid", nItemIndex);
    }
    const std::string &strKind = jsKind.get_ref<const std::string &>();

    std::string strLabelId;
    if (bHasLabelId) {
        const Json &jsLabelId = jsItem.at("label_id");
        if (!jsLabelId.is_string() ||
            !isId32(jsLabelId.get_ref<const std::string &>())) {
            return fail(AiResultStatus::kLabel, "label_id is not a 32hex ID", nItemIndex);
        }
        strLabelId = jsLabelId.get_ref<const std::string &>();
        const std::set<std::string> &setAllowedLabels =
            strKind == kKindInterval ? m_prepared.m_setIntervalLabels
                                     : m_prepared.m_setPointLabels;
        if (!setAllowedLabels.contains(strLabelId)) {
            return fail(AiResultStatus::kLabel,
                        "label_id is not allowed for this item kind", nItemIndex);
        }
    }

    const Json &jsStartUs = jsItem.at("start_us");
    const Json &jsEndUs = jsItem.at("end_us");
    const bool bStartNull = jsStartUs.is_null();
    const bool bEndNull = jsEndUs.is_null();
    if (bStartNull != bEndNull) {
        return fail(AiResultStatus::kTime,
                    "only one of start_us/end_us is null", nItemIndex);
    }
    std::optional<std::uint64_t> optStartUs;
    std::optional<std::uint64_t> optEndUs;
    if (!bStartNull) {
        std::uint64_t u64StartUs = 0;
        std::uint64_t u64EndUs = 0;
        if (!safeUnsigned(jsStartUs, u64StartUs) ||
            !safeUnsigned(jsEndUs, u64EndUs)) {
            return fail(AiResultStatus::kTime,
                        "time is not a safe integer", nItemIndex);
        }
        if (u64StartUs < m_context.m_u64WindowStartUs ||
            u64EndUs > m_context.m_u64WindowEndUs) {
            return fail(AiResultStatus::kTime, "time is outside the window",
                        nItemIndex);
        }
        if (strKind == kKindPoint) {
            if (u64StartUs != u64EndUs) {
                return fail(AiResultStatus::kTime,
                            "point start_us must equal end_us", nItemIndex);
            }
            if (!(u64StartUs < m_context.m_u64WindowEndUs)) {
                return fail(AiResultStatus::kTime,
                            "point is not before the window end", nItemIndex);
            }
        } else if (!(u64StartUs < u64EndUs)) {
            return fail(AiResultStatus::kTime,
                        "interval start_us must be before end_us", nItemIndex);
        }
        optStartUs = u64StartUs;
        optEndUs = u64EndUs;
    }

    const Json &jsAttrs = jsItem.at("attrs");
    if (!hasExactKeys(jsAttrs, {"arm", "object_id"})) {
        return fail(AiResultStatus::kInvalidResult,
                    "attrs has unknown or missing keys", nItemIndex);
    }
    std::optional<std::string> optArm;
    const Json &jsArm = jsAttrs.at("arm");
    if (!jsArm.is_null()) {
        if (!jsArm.is_string() ||
            !isKnownArm(jsArm.get_ref<const std::string &>())) {
            return fail(AiResultStatus::kInvalidResult, "attrs.arm is invalid",
                        nItemIndex);
        }
        const std::string &strArm = jsArm.get_ref<const std::string &>();
        if (!m_prepared.m_setArms.contains(strArm)) {
            return fail(AiResultStatus::kArm, "arm is not permitted", nItemIndex);
        }
        optArm = strArm;
    }
    std::optional<std::string> optObjectId;
    const Json &jsObjectId = jsAttrs.at("object_id");
    if (!jsObjectId.is_null()) {
        if (!jsObjectId.is_string() ||
            !isObjectIdText(jsObjectId.get_ref<const std::string &>())) {
            return fail(AiResultStatus::kInvalidResult,
                        "attrs.object_id is invalid", nItemIndex);
        }
        optObjectId = jsObjectId.get_ref<const std::string &>();
    }

    std::vector<std::string> vEvidenceIds;
    if (!collectEvidenceIds(jsItem.at("evidence_ids"), nItemIndex,
                            "evidence_ids is empty", vEvidenceIds)) {
        return false;
    }
    nTotalEvidenceRefs += vEvidenceIds.size();
    if (nTotalEvidenceRefs > m_prepared.m_nMaxTotalEvidenceRefs) {
        return fail(AiResultStatus::kLimit,
                    "too many evidence references in the result", nItemIndex);
    }

    const Json &jsRationale = jsItem.at("rationale");
    std::optional<std::string> optRationale;
    if (!jsRationale.is_null()) {
        if (!textLengthInRange(jsRationale, 1, kAiResultMaxTextChars)) {
            return fail(AiResultStatus::kInvalidResult, "rationale is invalid",
                        nItemIndex);
        }
        optRationale = jsRationale.get_ref<const std::string &>();
    }

    std::optional<double> optConfidence;
    if (!readConfidence(jsItem.at("confidence"), optConfidence)) {
        return fail(AiResultStatus::kInvalidResult, "confidence is invalid",
                    nItemIndex);
    }

    std::optional<std::string> optNote;
    if (bHasNote) {
        const Json &jsNote = jsItem.at("note");
        if (!jsNote.is_string()) {
            return fail(AiResultStatus::kInvalidResult, "note is not a string",
                        nItemIndex);
        }
        const std::string &strNote = jsNote.get_ref<const std::string &>();
        if (strNote.size() > m_context.m_nMaxNoteBytes) {
            return fail(AiResultStatus::kInvalidResult,
                        "note exceeds the byte limit", nItemIndex);
        }
        if (!utf8CodePointLength(strNote).has_value()) {
            return fail(AiResultStatus::kInvalidResult,
                        "note is not valid UTF-8", nItemIndex);
        }
        if (!bHasLabelId && !hasNonBlankText(strNote)) {
            return fail(AiResultStatus::kLabel,
                        "label_id or non-empty note is required", nItemIndex);
        }
        optNote = strNote;
    }

    jsOutItem = Json::object();
    jsOutItem["kind"] = strKind;
    // 缺省 label_id 时不写该键，保持“未提升 clip 标签”的事件形状。
    if (bHasLabelId) {
        jsOutItem["label_id"] = strLabelId;
    }
    jsOutItem["start_us"] = optStartUs.has_value() ? Json(*optStartUs) : Json(nullptr);
    jsOutItem["end_us"] = optEndUs.has_value() ? Json(*optEndUs) : Json(nullptr);
    jsOutItem["attrs"] = Json{
        {"arm", optArm.has_value() ? Json(*optArm) : Json(nullptr)},
        {"object_id", optObjectId.has_value() ? Json(*optObjectId) : Json(nullptr)}};
    Json jsEvidenceIds = Json::array();
    for (const std::string &strEvidenceId : vEvidenceIds) {
        jsEvidenceIds.push_back(strEvidenceId);
    }
    jsOutItem["evidence_ids"] = jsEvidenceIds;
    jsOutItem["rationale"] =
        optRationale.has_value() ? Json(*optRationale) : Json(nullptr);
    jsOutItem["confidence"] =
        optConfidence.has_value() ? Json(jsItem.at("confidence")) : Json(nullptr);
    // 缺省不写 note，保证无 note 旧结果的规范化字节与摘要完全不变。
    if (optNote.has_value()) {
        jsOutItem["note"] = *optNote;
    }

    projection.m_nSourceIndex = nItemIndex;
    projection.m_strKind = strKind;
    projection.m_strLabelId = strLabelId;
    projection.m_optStartUs = optStartUs;
    projection.m_optEndUs = optEndUs;
    projection.m_strArm = optArm;
    projection.m_strObjectId = optObjectId;
    projection.m_strRationale = optRationale;
    projection.m_strNote = optNote;
    projection.m_optConfidence = optConfidence;
    projection.m_vEvidenceIds = vEvidenceIds;
    return true;
}

bool ResultValidator::validateQcReviewItem(const Json &jsItem,
                                           std::size_t nItemIndex,
                                           Json &jsOutItem,
                                           AiResultItemProjection &projection,
                                           std::set<std::string> &setSeenEvents) {
    if (!hasExactKeys(jsItem, {"event_id", "status", "conclusion", "evidence_ids",
                               "recommendation", "confidence"})) {
        return fail(AiResultStatus::kInvalidResult,
                    "review item has unknown or missing keys", nItemIndex);
    }

    const Json &jsEventId = jsItem.at("event_id");
    if (!jsEventId.is_string() ||
        !isId32(jsEventId.get_ref<const std::string &>())) {
        return fail(AiResultStatus::kIdentity, "event_id is invalid", nItemIndex);
    }
    const std::string &strEventId = jsEventId.get_ref<const std::string &>();
    if (!m_prepared.m_setExpectedEvents.contains(strEventId)) {
        return fail(AiResultStatus::kIdentity, "event_id is not expected", nItemIndex);
    }
    if (!setSeenEvents.insert(strEventId).second) {
        return fail(AiResultStatus::kCoverage, "event_id is duplicated", nItemIndex);
    }

    const Json &jsStatus = jsItem.at("status");
    if (!jsStatus.is_string() ||
        !isKnownQcStatus(jsStatus.get_ref<const std::string &>())) {
        return fail(AiResultStatus::kStatus, "status is invalid", nItemIndex);
    }
    const std::string &strStatus = jsStatus.get_ref<const std::string &>();

    const Json &jsConclusion = jsItem.at("conclusion");
    if (!textLengthInRange(jsConclusion, 1, kAiResultMaxConclusionChars)) {
        return fail(AiResultStatus::kInvalidResult, "conclusion is invalid",
                    nItemIndex);
    }
    const std::string &strConclusion = jsConclusion.get_ref<const std::string &>();

    std::vector<std::string> vEvidenceIds;
    const char *szEmptyMessage = strStatus == kStatusInsufficient
                                     ? nullptr
                                     : "evidence_ids is empty for this status";
    if (!collectEvidenceIds(jsItem.at("evidence_ids"), nItemIndex, szEmptyMessage,
                            vEvidenceIds)) {
        return false;
    }

    const Json &jsRecommendation = jsItem.at("recommendation");
    std::optional<std::string> optRecommendation;
    if (!jsRecommendation.is_null()) {
        if (!textLengthInRange(jsRecommendation, 1,
                               kAiResultMaxRecommendationChars)) {
            return fail(AiResultStatus::kInvalidResult,
                        "recommendation is invalid", nItemIndex);
        }
        optRecommendation = jsRecommendation.get_ref<const std::string &>();
    }

    std::optional<double> optConfidence;
    if (!readConfidence(jsItem.at("confidence"), optConfidence)) {
        return fail(AiResultStatus::kInvalidResult, "confidence is invalid",
                    nItemIndex);
    }

    jsOutItem = Json::object();
    jsOutItem["event_id"] = strEventId;
    jsOutItem["status"] = strStatus;
    jsOutItem["conclusion"] = strConclusion;
    Json jsEvidenceIds = Json::array();
    for (const std::string &strEvidenceId : vEvidenceIds) {
        jsEvidenceIds.push_back(strEvidenceId);
    }
    jsOutItem["evidence_ids"] = jsEvidenceIds;
    jsOutItem["recommendation"] =
        optRecommendation.has_value() ? Json(*optRecommendation) : Json(nullptr);
    jsOutItem["confidence"] =
        optConfidence.has_value() ? Json(jsItem.at("confidence")) : Json(nullptr);

    projection.m_nSourceIndex = nItemIndex;
    projection.m_strEventId = strEventId;
    projection.m_strStatus = strStatus;
    projection.m_strConclusion = strConclusion;
    projection.m_strRecommendation = optRecommendation;
    projection.m_optConfidence = optConfidence;
    projection.m_vEvidenceIds = vEvidenceIds;
    return true;
}

bool ResultValidator::validateEnvelope() {
    if (!m_jsResult.is_object()) {
        return fail(AiResultStatus::kInvalidResult, "result is not an object");
    }
    if (!hasExactKeys(m_jsResult, {"schema_version", "task_kind", "episode_id",
                                   "window_id", "items", "limitations"})) {
        return fail(AiResultStatus::kInvalidResult,
                    "result has unknown or missing envelope keys");
    }

    const std::int64_t i64SchemaVersion =
        m_context.m_eTaskKind == AiResultTaskKind::kAnnotationV1 ? 1 : 2;
    if (!integerEquals(m_jsResult.at("schema_version"), i64SchemaVersion)) {
        return fail(AiResultStatus::kInvalidResult, "schema_version is invalid");
    }
    const Json &jsTaskKind = m_jsResult.at("task_kind");
    if (!jsTaskKind.is_string()) {
        return fail(AiResultStatus::kInvalidResult, "task_kind is not a string");
    }
    if (jsTaskKind.get_ref<const std::string &>() !=
        aiResultTaskKindCode(m_context.m_eTaskKind)) {
        return fail(AiResultStatus::kIdentity,
                    "task_kind does not match the frozen value");
    }
    const Json &jsEpisodeId = m_jsResult.at("episode_id");
    if (!jsEpisodeId.is_string()) {
        return fail(AiResultStatus::kInvalidResult, "episode_id is not a string");
    }
    if (jsEpisodeId.get_ref<const std::string &>() != m_context.m_strEpisodeId) {
        return fail(AiResultStatus::kIdentity,
                    "episode_id does not match the frozen value");
    }
    const Json &jsWindowId = m_jsResult.at("window_id");
    if (!jsWindowId.is_string()) {
        return fail(AiResultStatus::kInvalidResult, "window_id is not a string");
    }
    if (jsWindowId.get_ref<const std::string &>() != m_context.m_strWindowId) {
        return fail(AiResultStatus::kIdentity,
                    "window_id does not match the frozen value");
    }

    const Json &jsItems = m_jsResult.at("items");
    if (!jsItems.is_array()) {
        return fail(AiResultStatus::kInvalidResult, "items is not a list");
    }
    if (jsItems.size() > kAiResultMaxItems) {
        return fail(AiResultStatus::kLimit, "too many items");
    }

    Json jsNormalizedItems = Json::array();
    if (m_context.m_eTaskKind == AiResultTaskKind::kAnnotationV1) {
        std::size_t nTotalEvidenceRefs = 0;
        for (std::size_t nIndex = 0; nIndex < jsItems.size(); ++nIndex) {
            const Json &jsItem = jsItems.at(nIndex);
            if (!jsItem.is_object()) {
                return fail(AiResultStatus::kInvalidResult,
                            "item is not an object", nIndex);
            }
            Json jsOutItem;
            AiResultItemProjection projection;
            if (!validateAnnotationItem(jsItem, nIndex, jsOutItem, projection,
                                        nTotalEvidenceRefs)) {
                return false;
            }
            jsNormalizedItems.push_back(jsOutItem);
            m_out.m_vItems.push_back(std::move(projection));
        }
        m_out.m_nEvidenceRefCount = nTotalEvidenceRefs;
    } else {
        std::set<std::string> setSeenEvents;
        for (std::size_t nIndex = 0; nIndex < jsItems.size(); ++nIndex) {
            const Json &jsItem = jsItems.at(nIndex);
            if (!jsItem.is_object()) {
                return fail(AiResultStatus::kInvalidResult,
                            "item is not an object", nIndex);
            }
            Json jsOutItem;
            AiResultItemProjection projection;
            if (!validateQcReviewItem(jsItem, nIndex, jsOutItem, projection,
                                      setSeenEvents)) {
                return false;
            }
            jsNormalizedItems.push_back(jsOutItem);
            m_out.m_vItems.push_back(std::move(projection));
        }
        if (setSeenEvents != m_prepared.m_setExpectedEvents) {
            return fail(AiResultStatus::kCoverage,
                        "review items do not cover every expected event");
        }
        m_out.m_nEvidenceRefCount = 0;
        for (const AiResultItemProjection &projection : m_out.m_vItems) {
            m_out.m_nEvidenceRefCount += projection.m_vEvidenceIds.size();
        }
    }

    Json jsNormalizedLimitations = Json::array();
    if (!validateLimitations(m_jsResult.at("limitations"),
                             jsNormalizedLimitations)) {
        return false;
    }

    m_out.m_jsNormalized = Json{
        {"schema_version", i64SchemaVersion},
        {"task_kind", aiResultTaskKindCode(m_context.m_eTaskKind)},
        {"episode_id", m_context.m_strEpisodeId},
        {"window_id", m_context.m_strWindowId},
        {"items", jsNormalizedItems},
        {"limitations", jsNormalizedLimitations}};

    try {
        m_out.m_strCanonicalJson = canonicalJson(m_out.m_jsNormalized);
        m_out.m_strDigest = sha256Hex(m_out.m_strCanonicalJson);
    } catch (...) {
        return fail(AiResultStatus::kInvalidResult,
                    "result cannot be canonicalized");
    }
    m_out.m_eStatus = AiResultStatus::kOk;
    m_out.m_strCode = aiResultStatusCode(AiResultStatus::kOk);
    m_out.m_strMessage = "ok";
    m_out.m_nItemIndex = kAiResultNoItem;
    return true;
}

AiResultValidation ResultValidator::run() {
    m_out.m_eTaskKind = m_context.m_eTaskKind;
    m_out.m_strTaskId = m_context.m_strTaskId;
    m_out.m_strEpisodeId = m_context.m_strEpisodeId;
    m_out.m_strWindowId = m_context.m_strWindowId;
    if (!validateEnvelope()) return m_out;
    return m_out;
}

}  // namespace

const char *aiResultStatusCode(AiResultStatus eStatus) {
    switch (eStatus) {
        case AiResultStatus::kOk:
            return "ok";
        case AiResultStatus::kInvalidContext:
            return "ai_result_invalid_context";
        case AiResultStatus::kInvalidResult:
            return "ai_invalid_result";
        case AiResultStatus::kIdentity:
            return "ai_result_identity";
        case AiResultStatus::kTime:
            return "ai_result_time";
        case AiResultStatus::kLabel:
            return "ai_result_label";
        case AiResultStatus::kArm:
            return "ai_result_arm";
        case AiResultStatus::kEvidence:
            return "ai_result_evidence";
        case AiResultStatus::kLimit:
            return "ai_result_limit";
        case AiResultStatus::kLimitations:
            return "ai_result_limitations";
        case AiResultStatus::kCoverage:
            return "ai_result_coverage";
        case AiResultStatus::kStatus:
            return "ai_result_status";
    }
    return "ai_result_unknown";
}

const char *aiResultTaskKindCode(AiResultTaskKind eKind) {
    switch (eKind) {
        case AiResultTaskKind::kAnnotationV1:
            return kTaskAnnotation;
        case AiResultTaskKind::kQcSegmentReviewV2:
            return kTaskQcReview;
    }
    return "UNKNOWN_TASK_KIND";
}

AiResultValidation validateAiResult(const Json &jsResult,
                                    const AiResultFrozenContext &context) {
    PreparedContext prepared;
    const std::optional<ContextFailure> optFailure = prepareContext(context, prepared);
    if (optFailure.has_value()) {
        return makeFailure(optFailure->m_eStatus, optFailure->m_szMessage);
    }
    ResultValidator validator(jsResult, context, prepared);
    return validator.run();
}

}  // namespace sp::engine::ai
