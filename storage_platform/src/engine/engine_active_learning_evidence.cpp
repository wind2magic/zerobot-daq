/**
 * @file engine_active_learning_evidence.cpp
 * @brief 主动学习固定证据的归一化与确认 CAS 实现。
 *
 * 约束：
 *   - 纯逻辑部分只经 `EvidenceReadSource` 读取固定证据；不写库、不读时钟、不派发。
 *   - 顶层 artifact 读取沿用固定包版本的 PUBLISHED/Manifest/Blob/摘要检查；解析只做
 *     有界 JSON，未知或超限整份拒绝，不截断后声称完整。
 *   - 质量合格/拒绝只来自 `workflow::admission` 与既有流转状态；证据文件自填的
 *     `qualified`/`complete` 不构成结论。
 *   - 原始 HDF5 字节摘要、派生 episode/index 与转换报告逐项核对；源时间取固定
 *     provenance/元数据，绝不使用文件 mtime。
 */

#include "engine/active_learning_evidence.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/crypto.h"
#include "common/error.h"
#include "common/jsonutil.h"
#include "common/pathcheck.h"
#include "common/timeutil.h"
#include "engine/active_learning_feedback.h"
#include "engine/distributed_engine.h"
#include "engine/engine_internal.h"
#include "engine/keycodec.h"
#include "engine/metastate.h"
#include "engine/types.h"
#include "engine/workflow.h"

namespace sp {
namespace engine {
namespace {

using Json = nlohmann::json;

// ---- 基础校验 ----

struct EvidenceError {
    int m_nStatus = 422;
    std::string m_strCode;
    std::string m_strMessage;
};

[[noreturn]] void failEvidence(int nStatus, const std::string &strCode,
                               const std::string &strMessage) {
    throw EvidenceError{nStatus, strCode, strMessage};
}

bool isLowerHex(std::string_view svText, std::size_t nLength) {
    if (svText.size() != nLength) {
        return false;
    }
    return std::all_of(svText.begin(), svText.end(), [](char cChar) {
        return (cChar >= '0' && cChar <= '9') || (cChar >= 'a' && cChar <= 'f');
    });
}

bool isSha256(const std::string &strText) { return isLowerHex(strText, 64); }

bool isPackageId(const std::string &strText) { return isLowerHex(strText, 32); }

bool isUint(const Json &jsValue) {
    return jsValue.is_number_unsigned() ||
           (jsValue.is_number_integer() && jsValue.get<std::int64_t>() >= 0);
}

std::uint64_t asUint(const Json &jsValue) {
    if (jsValue.is_number_unsigned()) {
        return jsValue.get<std::uint64_t>();
    }
    return static_cast<std::uint64_t>(jsValue.get<std::int64_t>());
}

std::string stringOf(const Json &jsObject, const char *szKey) {
    if (!jsObject.is_object()) {
        return {};
    }
    const auto iterField = jsObject.find(szKey);
    if (iterField == jsObject.end() || !iterField->is_string()) {
        return {};
    }
    return iterField->get<std::string>();
}

bool hasBoundedString(const Json &jsObject, const char *szKey) {
    const std::string strValue = stringOf(jsObject, szKey);
    return !strValue.empty() &&
           strValue.size() <= kActiveLearningEvidenceMaxStringBytes;
}

// ---- 有界 JSON 解析 ----

struct ParseLimit final {};

void checkBoundedValue(const Json &jsValue, std::size_t nDepth) {
    if (nDepth > kActiveLearningFeedbackMaxDepth) {
        throw ParseLimit{};
    }
    if (jsValue.is_string()) {
        if (jsValue.get_ref<const std::string &>().size() >
            kActiveLearningEvidenceMaxStringBytes) {
            throw ParseLimit{};
        }
        return;
    }
    if (jsValue.is_array()) {
        for (const Json &jsItem : jsValue) {
            checkBoundedValue(jsItem, nDepth + 1);
        }
        return;
    }
    if (jsValue.is_object()) {
        for (auto iterItem = jsValue.begin(); iterItem != jsValue.end(); ++iterItem) {
            if (iterItem.key().size() > kActiveLearningEvidenceMaxStringBytes) {
                throw ParseLimit{};
            }
            checkBoundedValue(iterItem.value(), nDepth + 1);
        }
    }
}

struct ParseGuard {
    std::vector<std::set<std::string>> m_vecObjectKeys;
    std::size_t m_nNodes = 0;
};

auto makeParseGuard(ParseGuard &guard) {
    return [&guard](int nDepth, Json::parse_event_t eEvent, Json &jsParsed) {
        if (nDepth < 0 || static_cast<std::size_t>(nDepth) > kActiveLearningFeedbackMaxDepth) {
            throw ParseLimit{};
        }
        const auto fnCount = [&guard]() {
            if (++guard.m_nNodes > kActiveLearningFeedbackMaxNodes) {
                throw ParseLimit{};
            }
        };
        switch (eEvent) {
            case Json::parse_event_t::object_start:
                fnCount();
                guard.m_vecObjectKeys.emplace_back();
                break;
            case Json::parse_event_t::object_end:
                if (!guard.m_vecObjectKeys.empty()) {
                    guard.m_vecObjectKeys.pop_back();
                }
                break;
            case Json::parse_event_t::array_start:
                fnCount();
                break;
            case Json::parse_event_t::value:
                fnCount();
                break;
            case Json::parse_event_t::key:
                if (!guard.m_vecObjectKeys.empty()) {
                    const std::string strName = jsParsed.get<std::string>();
                    if (strName.size() > kActiveLearningEvidenceMaxStringBytes ||
                        !guard.m_vecObjectKeys.back().insert(strName).second) {
                        throw ParseLimit{};
                    }
                }
                break;
            default:
                break;
        }
        return true;
    };
}

Json parseBounded(std::string_view svBytes) {
    if (svBytes.size() > kActiveLearningEvidenceMaxArtifactBytes) {
        failEvidence(413, "request_too_large", "证据文件超过读取上限");
    }
    if (svBytes.find('\0') != std::string_view::npos || !sp::isValidUtf8(svBytes)) {
        failEvidence(422, "invalid_evidence_json", "证据文件不是合法 JSON");
    }
    ParseGuard guard;
    try {
        Json jsParsed =
            Json::parse(svBytes.begin(), svBytes.end(), makeParseGuard(guard), false);
        if (jsParsed.is_discarded() || !jsParsed.is_object()) {
            failEvidence(422, "invalid_evidence_json", "证据文件顶层必须是对象");
        }
        checkBoundedValue(jsParsed, 0);
        return jsParsed;
    } catch (const ParseLimit &) {
        failEvidence(413, "request_too_large", "证据文件超过解析上限");
    } catch (const EvidenceError &) {
        throw;
    } catch (const std::exception &) {
        failEvidence(422, "invalid_evidence_json", "证据文件不是合法 JSON");
    }
}

// ---- 固定引用 ----

struct FixedRef {
    std::string m_strPackageId;
    std::uint64_t m_u64Version = 0;
    std::string m_strManifestDigest;
    std::string m_strPath;
    std::string m_strSha256;
};

Json refToJson(const FixedRef &ref) {
    return Json{{"package_id", ref.m_strPackageId},
                {"version", ref.m_u64Version},
                {"manifest_digest", ref.m_strManifestDigest},
                {"path", ref.m_strPath},
                {"sha256", ref.m_strSha256}};
}

bool parseFixedRef(const Json &jsRef, FixedRef &refOut, std::string &strReason) {
    if (!jsRef.is_object()) {
        strReason = "ref_not_object";
        return false;
    }
    const std::string strPackageId = stringOf(jsRef, "package_id");
    const std::string strManifestDigest = stringOf(jsRef, "manifest_digest");
    const std::string strPath = stringOf(jsRef, "path");
    const std::string strSha256 = stringOf(jsRef, "sha256");
    if (!jsRef.contains("version") || !isUint(jsRef["version"]) ||
        asUint(jsRef["version"]) == 0) {
        strReason = "ref_version_missing";
        return false;
    }
    if (!isPackageId(strPackageId)) {
        strReason = "ref_package_id_invalid";
        return false;
    }
    if (!isSha256(strManifestDigest)) {
        strReason = "ref_manifest_digest_invalid";
        return false;
    }
    if (strPath.empty()) {
        strReason = "ref_path_missing";
        return false;
    }
    try {
        sp::validateManifestPath(strPath);
    } catch (const sp::Error &) {
        strReason = "ref_path_invalid";
        return false;
    }
    if (!isSha256(strSha256)) {
        strReason = "ref_sha256_invalid";
        return false;
    }
    refOut.m_strPackageId = strPackageId;
    refOut.m_u64Version = asUint(jsRef["version"]);
    refOut.m_strManifestDigest = strManifestDigest;
    refOut.m_strPath = strPath;
    refOut.m_strSha256 = strSha256;
    return true;
}

// 包 pin 只要求 package_id/version/manifest_digest；原始/派生 episode 的数据路径由
// 转换报告与清单条目另行核对。
bool parsePackagePin(const Json &jsRef, FixedRef &refOut, std::string &strReason) {
    if (!jsRef.is_object()) {
        strReason = "ref_not_object";
        return false;
    }
    const std::string strPackageId = stringOf(jsRef, "package_id");
    const std::string strManifestDigest = stringOf(jsRef, "manifest_digest");
    if (!jsRef.contains("version") || !isUint(jsRef["version"]) ||
        asUint(jsRef["version"]) == 0) {
        strReason = "ref_version_missing";
        return false;
    }
    if (!isPackageId(strPackageId)) {
        strReason = "ref_package_id_invalid";
        return false;
    }
    if (!isSha256(strManifestDigest)) {
        strReason = "ref_manifest_digest_invalid";
        return false;
    }
    refOut.m_strPackageId = strPackageId;
    refOut.m_u64Version = asUint(jsRef["version"]);
    refOut.m_strManifestDigest = strManifestDigest;
    refOut.m_strPath = stringOf(jsRef, "path");
    refOut.m_strSha256 = stringOf(jsRef, "sha256");
    return true;
}

// 嵌套引用可用完整包 pin，也可只给 path/sha256（沿用顶层 artifact 的固定包版本）。
bool parseNestedRef(const Json &jsRef, const FixedRef &refBase, FixedRef &refOut,
                    std::string &strReason) {
    if (!jsRef.is_object()) {
        strReason = "ref_not_object";
        return false;
    }
    const bool bHasPackage = jsRef.contains("package_id");
    const bool bHasVersion = jsRef.contains("version");
    const bool bHasManifest = jsRef.contains("manifest_digest");
    if (bHasPackage || bHasVersion || bHasManifest) {
        if (!(bHasPackage && bHasVersion && bHasManifest)) {
            strReason = "ref_package_pin_incomplete";
            return false;
        }
        return parseFixedRef(jsRef, refOut, strReason);
    }
    const std::string strPath = stringOf(jsRef, "path");
    const std::string strSha256 = stringOf(jsRef, "sha256");
    if (strPath.empty()) {
        strReason = "ref_path_missing";
        return false;
    }
    try {
        sp::validateManifestPath(strPath);
    } catch (const sp::Error &) {
        strReason = "ref_path_invalid";
        return false;
    }
    if (!isSha256(strSha256)) {
        strReason = "ref_sha256_invalid";
        return false;
    }
    refOut = refBase;
    refOut.m_strPath = strPath;
    refOut.m_strSha256 = strSha256;
    return true;
}

Json normalizedRef(const FixedRef &ref, const Json &jsArtifact) {
    Json jsRef = refToJson(ref);
    jsRef["byte_validation"] = "passed";
    jsRef["current_readable"] = true;
    if (jsArtifact.is_object()) {
        jsRef["role"] = jsArtifact.value("role", "");
    }
    return jsRef;
}

// 类型化结果保留实际观测到的 blob 身份与字节大小；来源是 readArtifact 的 artifact，
// 不采用调用方输入里的自填值。旧 cv14 归一化仍使用 normalizedRef。
Json typedObservedRef(const FixedRef &ref, const Json &jsArtifact) {
    Json jsRef = normalizedRef(ref, jsArtifact);
    if (!jsArtifact.is_object()) {
        return jsRef;
    }
    const std::string strBlobId = stringOf(jsArtifact, "blob_id");
    if (!strBlobId.empty()) {
        jsRef["blob_id"] = strBlobId;
    }
    const auto iterSize = jsArtifact.find("size_bytes");
    if (iterSize != jsArtifact.end() && isUint(*iterSize)) {
        jsRef["size_bytes"] = asUint(*iterSize);
    }
    return jsRef;
}

// ---- 模型身份 ----

struct ModelIdentity {
    bool m_bValid = false;
    Json m_jsNormalized = nullptr;
    std::string m_strComparisonDigest;
    std::string m_strReason;
};

ModelIdentity normalizeModelRef(const Json &jsModelRef) {
    ModelIdentity identity;
    if (!jsModelRef.is_object()) {
        identity.m_strReason = "model_ref_not_object";
        return identity;
    }
    const std::string strKind = stringOf(jsModelRef, "kind");
    Json jsCore = Json::object();
    if (strKind == "native_checkpoint") {
        const std::string strRunId = stringOf(jsModelRef, "run_id");
        const std::string strAttemptId = stringOf(jsModelRef, "attempt_id");
        const std::string strInventory = stringOf(jsModelRef, "checkpoint_inventory_sha256");
        if (strRunId.empty() || strAttemptId.empty() || !jsModelRef.contains("step") ||
            !isUint(jsModelRef["step"]) || asUint(jsModelRef["step"]) == 0 ||
            !isSha256(strInventory)) {
            identity.m_strReason = "model_ref_native_incomplete";
            return identity;
        }
        jsCore = {{"kind", strKind},
                  {"run_id", strRunId},
                  {"attempt_id", strAttemptId},
                  {"step", asUint(jsModelRef["step"])},
                  {"checkpoint_inventory_sha256", strInventory}};
    } else if (strKind == "release") {
        const std::string strReleaseId = stringOf(jsModelRef, "release_id");
        const std::string strReleaseSha = stringOf(jsModelRef, "release_sha256");
        const std::string strInventory = stringOf(jsModelRef, "model_inventory_sha256");
        if (strReleaseId.empty() || !isSha256(strReleaseSha) || !isSha256(strInventory)) {
            identity.m_strReason = "model_ref_release_incomplete";
            return identity;
        }
        jsCore = {{"kind", strKind},
                  {"release_id", strReleaseId},
                  {"release_sha256", strReleaseSha},
                  {"model_inventory_sha256", strInventory}};
    } else {
        identity.m_strReason = "model_ref_kind_unknown";
        return identity;
    }
    identity.m_bValid = true;
    identity.m_strComparisonDigest = sha256Hex(canonicalJson(jsCore));
    jsCore["resolution"] = "not_checked";
    jsCore["comparison_digest"] = identity.m_strComparisonDigest;
    identity.m_jsNormalized = std::move(jsCore);
    return identity;
}

// ---- 包版本/清单 ----

bool isPublishedVersion(const Json &jsVersion, const std::string &strPackageId,
                        std::uint64_t u64Version, const std::string &strManifestDigest) {
    if (!jsVersion.is_object()) {
        return false;
    }
    return stringOf(jsVersion, "package_id") == strPackageId &&
           jsVersion.value("version", std::uint64_t{0}) == u64Version &&
           stringOf(jsVersion, "state") == "PUBLISHED" &&
           stringOf(jsVersion, "manifest_digest") == strManifestDigest;
}

const Json *manifestEntries(const Json &jsVersion) {
    if (!jsVersion.is_object()) {
        return nullptr;
    }
    const auto iterManifest = jsVersion.find("manifest");
    if (iterManifest == jsVersion.end() || !iterManifest->is_object()) {
        return nullptr;
    }
    const auto iterEntries = iterManifest->find("entries");
    if (iterEntries == iterManifest->end() || !iterEntries->is_array()) {
        return nullptr;
    }
    return &(*iterEntries);
}

bool findUniqueManifestEntry(const Json &jsVersion, const std::string &strPath,
                             Json &jsEntryOut) {
    const Json *pEntries = manifestEntries(jsVersion);
    if (pEntries == nullptr) {
        return false;
    }
    int nMatches = 0;
    for (const Json &jsEntry : *pEntries) {
        if (!jsEntry.is_object()) {
            continue;
        }
        if (stringOf(jsEntry, "path") == strPath) {
            ++nMatches;
            jsEntryOut = jsEntry;
        }
    }
    return nMatches == 1;
}

bool isCommittedEntry(const Json &jsEntry, std::string &strShaOut) {
    if (!jsEntry.is_object() || !jsEntry.value("committed", false)) {
        return false;
    }
    const std::string strSha = stringOf(jsEntry, "sha256");
    if (!isSha256(strSha)) {
        return false;
    }
    strShaOut = strSha;
    return true;
}

// ---- 访问器读取辅助 ----

bool readVersionOrGap(EvidenceReadSource &source, const FixedRef &ref, Json &jsVersion,
                      std::vector<std::string> &vecGaps) {
    std::string strError;
    if (!source.readVersion(ref.m_strPackageId, ref.m_u64Version, jsVersion, strError)) {
        vecGaps.push_back("version_unavailable");
        return false;
    }
    if (!isPublishedVersion(jsVersion, ref.m_strPackageId, ref.m_u64Version,
                            ref.m_strManifestDigest)) {
        vecGaps.push_back("version_not_published_or_digest_mismatch");
        return false;
    }
    return true;
}

// 派生版本 source 的固定链接。manifest_digest 是可选的声明值：声明了就与父版本实际
// 摘要核对，未声明时回退到 readVersion 返回的实际摘要（仍要求父版本 PUBLISHED）。
struct DerivedSourceLink {
    std::string m_strPackageId;
    std::uint64_t m_u64Version = 0;
    std::string m_strManifestDigest;
};

bool parseDerivedSourceLink(const Json &jsSource, DerivedSourceLink &linkOut,
                            std::string &strReason) {
    if (!jsSource.is_object()) {
        strReason = "not_object";
        return false;
    }
    linkOut.m_strPackageId = stringOf(jsSource, "package_id");
    if (!isPackageId(linkOut.m_strPackageId)) {
        strReason = "package_id_invalid";
        return false;
    }
    if (!jsSource.contains("version") || !isUint(jsSource["version"]) ||
        asUint(jsSource["version"]) == 0) {
        strReason = "version_missing";
        return false;
    }
    linkOut.m_u64Version = asUint(jsSource["version"]);
    const auto iterDigest = jsSource.find("manifest_digest");
    if (iterDigest != jsSource.end() && !iterDigest->is_null()) {
        if (!iterDigest->is_string()) {
            strReason = "manifest_digest_invalid";
            return false;
        }
        linkOut.m_strManifestDigest = iterDigest->get<std::string>();
        if (!linkOut.m_strManifestDigest.empty() &&
            !isSha256(linkOut.m_strManifestDigest)) {
            strReason = "manifest_digest_invalid";
            return false;
        }
    }
    return true;
}

bool readPublishedParentVersion(EvidenceReadSource &source, const DerivedSourceLink &link,
                                const std::string &strGapPrefix, Json &jsVersion,
                                std::vector<std::string> &vecGaps) {
    std::string strError;
    if (!source.readVersion(link.m_strPackageId, link.m_u64Version, jsVersion, strError)) {
        vecGaps.push_back(strGapPrefix + "_unavailable");
        return false;
    }
    if (!jsVersion.is_object() ||
        stringOf(jsVersion, "package_id") != link.m_strPackageId ||
        jsVersion.value("version", std::uint64_t{0}) != link.m_u64Version ||
        stringOf(jsVersion, "state") != "PUBLISHED") {
        vecGaps.push_back(strGapPrefix + "_not_published");
        return false;
    }
    const std::string strActualDigest = stringOf(jsVersion, "manifest_digest");
    if (!isSha256(strActualDigest)) {
        vecGaps.push_back(strGapPrefix + "_manifest_missing");
        return false;
    }
    if (!link.m_strManifestDigest.empty() &&
        link.m_strManifestDigest != strActualDigest) {
        vecGaps.push_back(strGapPrefix + "_digest_mismatch");
        return false;
    }
    return true;
}

// ---- 通用 JSON 小工具 ----

const Json *findObjectField(const Json &jsObject, const char *szKey) {
    if (!jsObject.is_object()) {
        return nullptr;
    }
    const auto iterField = jsObject.find(szKey);
    if (iterField == jsObject.end() || !iterField->is_object()) {
        return nullptr;
    }
    return &(*iterField);
}

const Json *findArrayField(const Json &jsObject, const char *szKey) {
    if (!jsObject.is_object()) {
        return nullptr;
    }
    const auto iterField = jsObject.find(szKey);
    if (iterField == jsObject.end() || !iterField->is_array()) {
        return nullptr;
    }
    return &(*iterField);
}

// ---- guard 记录 ----

struct GuardObject {
    std::string m_strPath;
    std::string m_strSha256;
    std::uint64_t m_u64Size = 0;
};

struct GuardQualitySnapshot {
    bool m_bReadable = true;
    bool m_bPresent = false;
    Json m_jsFlow = Json::object();
};

struct GuardPackageExpectation {
    std::string m_strManifestDigest;
};

struct GuardRefs {
    std::set<std::pair<std::string, std::uint64_t>> m_setPackages;
    std::set<std::pair<std::string, std::uint64_t>> m_setQuality;
    std::set<std::pair<std::string, std::string>> m_setSplits;
    std::map<std::string, GuardObject> m_mapObjects;
    // 固定引用读取成功时把当时的包清单摘要/对象 SHA+大小钉在 guard 里；构建 guard 时
    // 必须看到同一 PUBLISHED/COMMITTED 投影，否则 complete=false，不能把读取后发生的
    // 删除/替换当成新的合法快照。
    std::map<std::pair<std::string, std::uint64_t>, GuardPackageExpectation>
        m_mapPackageExpectations;
    // guard 绑定的质检快照必须就是资格判定实际使用的那一次读取；后续同键读取若不同
    // 则 conflict，guards.complete=false，不能把新读到的吊销状态冒充旧快照。
    std::map<std::pair<std::string, std::uint64_t>, GuardQualitySnapshot>
        m_mapQualitySnapshots;
    bool m_bQualitySnapshotConflict = false;
    bool m_bExpectationConflict = false;
    // CV15 类型化结果才启用严格固定 pin；旧 cv14 准备保持原 guard 语义。
    bool m_bStrictFixedPins = false;
};

// 记录一次质检读取并返回是否与既有快照一致。首次读取决定资格与 guard 快照。
bool recordQualitySnapshot(GuardRefs &refs, const std::string &strPackageId,
                           std::uint64_t u64EpisodeIndex, bool bReadable, bool bPresent,
                           const Json &jsFlow) {
    const auto key = std::make_pair(strPackageId, u64EpisodeIndex);
    const auto iterExisting = refs.m_mapQualitySnapshots.find(key);
    if (iterExisting != refs.m_mapQualitySnapshots.end()) {
        const GuardQualitySnapshot &snapshot = iterExisting->second;
        if (snapshot.m_bReadable != bReadable || snapshot.m_bPresent != bPresent ||
            (bReadable && bPresent &&
             canonicalJson(snapshot.m_jsFlow) != canonicalJson(jsFlow))) {
            refs.m_bQualitySnapshotConflict = true;
            return false;
        }
        return true;
    }
    GuardQualitySnapshot snapshot;
    snapshot.m_bReadable = bReadable;
    snapshot.m_bPresent = bPresent;
    snapshot.m_jsFlow = jsFlow;
    refs.m_mapQualitySnapshots.emplace(key, std::move(snapshot));
    refs.m_setQuality.insert(key);
    return true;
}

void addGuardPackage(GuardRefs &refs, const FixedRef &ref) {
    const auto key = std::make_pair(ref.m_strPackageId, ref.m_u64Version);
    refs.m_setPackages.insert(key);
    if (!refs.m_bStrictFixedPins || !isSha256(ref.m_strManifestDigest)) {
        return;
    }
    GuardPackageExpectation expectation;
    expectation.m_strManifestDigest = ref.m_strManifestDigest;
    const auto [iterExisting, bInserted] =
        refs.m_mapPackageExpectations.emplace(key, std::move(expectation));
    if (!bInserted &&
        iterExisting->second.m_strManifestDigest != ref.m_strManifestDigest) {
        refs.m_bExpectationConflict = true;
    }
}

void addGuardObject(GuardRefs &refs, const std::string &strBlobId, GuardObject object) {
    if (strBlobId.empty() || !isSha256(object.m_strSha256)) {
        return;
    }
    if (!refs.m_bStrictFixedPins) {
        // 旧 cv14 语义：同 blob_id 后写覆盖，不把别名路径或期望变化升级为冲突。
        refs.m_mapObjects[strBlobId] = std::move(object);
        return;
    }
    const std::string strSha256 = object.m_strSha256;
    const std::uint64_t u64Size = object.m_u64Size;
    const auto [iterExisting, bInserted] =
        refs.m_mapObjects.emplace(strBlobId, std::move(object));
    if (!bInserted && (iterExisting->second.m_strSha256 != strSha256 ||
                       iterExisting->second.m_u64Size != u64Size)) {
        refs.m_bExpectationConflict = true;
    }
}

// 证据 artifact 读取成功后，把 blob 身份加入 object guard；CAS 时只比对元数据。
void addGuardObjectFromArtifact(GuardRefs &refs, const Json &jsArtifact) {
    if (!jsArtifact.is_object()) {
        return;
    }
    const std::string strBlobId = stringOf(jsArtifact, "blob_id");
    const std::string strSha256 = stringOf(jsArtifact, "sha256");
    if (strBlobId.empty() || !isSha256(strSha256)) {
        return;
    }
    GuardObject object;
    object.m_strPath = stringOf(jsArtifact, "path");
    object.m_strSha256 = strSha256;
    object.m_u64Size = jsArtifact.value("size_bytes", std::uint64_t{0});
    addGuardObject(refs, strBlobId, std::move(object));
}

void addGuardObjectFromEntry(GuardRefs &refs, const Json &jsEntry, const std::string &strPath) {
    const std::string strBlobId = stringOf(jsEntry, "blob_id");
    const std::string strSha256 = stringOf(jsEntry, "sha256");
    if (strBlobId.empty() || !isSha256(strSha256)) {
        return;
    }
    GuardObject object;
    object.m_strPath = strPath;
    object.m_strSha256 = strSha256;
    object.m_u64Size = jsEntry.value("size_bytes", std::uint64_t{0});
    addGuardObject(refs, strBlobId, std::move(object));
}

Json buildGuards(const std::string &strProject, const GuardRefs &refs,
                 EvidenceReadSource &source) {
    bool bComplete = true;
    Json jsPackages = Json::array();
    for (const auto &[strPackageId, u64Version] : refs.m_setPackages) {
        const auto key = std::make_pair(strPackageId, u64Version);
        const auto iterExpectation = refs.m_mapPackageExpectations.find(key);
        Json jsVersion;
        std::string strError;
        const bool bRead = source.readVersion(strPackageId, u64Version, jsVersion, strError);
        Json jsEntry = {{"package_id", strPackageId}, {"version", u64Version}};
        if (!bRead || !jsVersion.is_object()) {
            bComplete = false;
            jsEntry["present"] = false;
            jsEntry["state"] = nullptr;
            jsEntry["manifest_digest"] = nullptr;
            jsEntry["digest"] = "unreadable";
            if (refs.m_bStrictFixedPins) {
                jsEntry["expected_state"] = "PUBLISHED";
                if (iterExpectation != refs.m_mapPackageExpectations.end()) {
                    jsEntry["expected_manifest_digest"] =
                        iterExpectation->second.m_strManifestDigest;
                }
                jsEntry["matches_expected"] = false;
            }
        } else {
            const std::string strState = stringOf(jsVersion, "state");
            const std::string strManifest = stringOf(jsVersion, "manifest_digest");
            if (refs.m_bStrictFixedPins) {
                const bool bHasExpectation =
                    iterExpectation != refs.m_mapPackageExpectations.end();
                const bool bMatchesExpected =
                    bHasExpectation && strState == "PUBLISHED" &&
                    strManifest == iterExpectation->second.m_strManifestDigest;
                if (!bMatchesExpected) {
                    bComplete = false;
                }
                jsEntry["expected_state"] = "PUBLISHED";
                if (bHasExpectation) {
                    jsEntry["expected_manifest_digest"] =
                        iterExpectation->second.m_strManifestDigest;
                }
                jsEntry["matches_expected"] = bMatchesExpected;
            }
            const Json jsCore = {{"present", true},
                                 {"state", strState},
                                 {"manifest_digest", strManifest}};
            jsEntry["present"] = true;
            jsEntry["state"] = strState;
            jsEntry["manifest_digest"] = strManifest;
            jsEntry["digest"] = sha256Hex(canonicalJson(jsCore));
        }
        jsPackages.push_back(std::move(jsEntry));
    }

    Json jsQuality = Json::array();
    for (const auto &[strPackageId, u64EpisodeIndex] : refs.m_setQuality) {
        const auto iterSnapshot = refs.m_mapQualitySnapshots.find(
            std::make_pair(strPackageId, u64EpisodeIndex));
        Json jsFlow;
        bool bPresent = false;
        bool bRead = false;
        if (iterSnapshot != refs.m_mapQualitySnapshots.end()) {
            bRead = iterSnapshot->second.m_bReadable;
            bPresent = iterSnapshot->second.m_bPresent;
            jsFlow = iterSnapshot->second.m_jsFlow;
        } else {
            std::string strError;
            bRead = source.readQualityFlow(strPackageId, u64EpisodeIndex, jsFlow, bPresent,
                                           strError);
        }
        Json jsEntry = {{"package_id", strPackageId}, {"episode_index", u64EpisodeIndex}};
        if (!bRead) {
            bComplete = false;
            jsEntry["present"] = false;
            jsEntry["state"] = nullptr;
            jsEntry["revision"] = nullptr;
            jsEntry["digest"] = "unreadable";
        } else if (!bPresent) {
            jsEntry["present"] = false;
            jsEntry["state"] = nullptr;
            jsEntry["revision"] = nullptr;
            jsEntry["digest"] = "absent";
        } else {
            jsEntry["present"] = true;
            jsEntry["state"] = stringOf(jsFlow, "state");
            jsEntry["revision"] = jsFlow.value("revision", std::uint64_t{0});
            jsEntry["digest"] = sha256Hex(canonicalJson(jsFlow));
        }
        jsQuality.push_back(std::move(jsEntry));
    }

    Json jsSplits = Json::array();
    for (const auto &[strKind, strKey] : refs.m_setSplits) {
        Json jsSplit;
        bool bPresent = false;
        std::string strError;
        const bool bRead = source.readSplit(strKind, strKey, jsSplit, bPresent, strError);
        Json jsEntry = {{"kind", strKind}, {"key", strKey}};
        if (!bRead) {
            bComplete = false;
            jsEntry["present"] = false;
            jsEntry["split"] = nullptr;
            jsEntry["digest"] = "unreadable";
        } else if (!bPresent) {
            jsEntry["present"] = false;
            jsEntry["split"] = nullptr;
            jsEntry["digest"] = "absent";
        } else {
            const std::string strSplit = stringOf(jsSplit, "split");
            jsEntry["present"] = true;
            jsEntry["split"] = strSplit;
            jsEntry["digest"] =
                sha256Hex(canonicalJson(Json{{"present", true}, {"split", strSplit}}));
        }
        jsSplits.push_back(std::move(jsEntry));
    }

    Json jsObjects = Json::array();
    for (const auto &[strBlobId, object] : refs.m_mapObjects) {
        Json jsObject;
        bool bPresent = false;
        std::string strError;
        const bool bRead = source.readObject(strBlobId, jsObject, bPresent, strError);
        Json jsEntry = {{"blob_id", strBlobId},
                        {"path", object.m_strPath},
                        {"expected_sha256", object.m_strSha256},
                        {"expected_size_bytes", object.m_u64Size}};
        if (!bRead) {
            bComplete = false;
            jsEntry["present"] = false;
            jsEntry["state"] = nullptr;
            if (refs.m_bStrictFixedPins) {
                jsEntry["matches_expected"] = false;
            }
            jsEntry["digest"] = "unreadable";
        } else if (!bPresent) {
            if (refs.m_bStrictFixedPins) {
                // 严格固定 pin：读取后对象被删除/不可见，不能仍 complete。
                bComplete = false;
                jsEntry["matches_expected"] = false;
            }
            jsEntry["present"] = false;
            jsEntry["state"] = nullptr;
            jsEntry["digest"] = "absent";
        } else {
            const std::string strState = stringOf(jsObject, "state");
            const std::string strSha = stringOf(jsObject, "sha256");
            const std::uint64_t u64Size = jsObject.value("size_bytes", std::uint64_t{0});
            if (refs.m_bStrictFixedPins) {
                const bool bMatchesExpected = strState == "COMMITTED" &&
                                              strSha == object.m_strSha256 &&
                                              u64Size == object.m_u64Size;
                if (!bMatchesExpected) {
                    bComplete = false;
                }
                jsEntry["matches_expected"] = bMatchesExpected;
            }
            jsEntry["present"] = true;
            jsEntry["state"] = strState;
            jsEntry["sha256"] = strSha;
            jsEntry["size_bytes"] = u64Size;
            jsEntry["digest"] =
                sha256Hex(canonicalJson(Json{{"present", true},
                                             {"state", strState},
                                             {"sha256", strSha},
                                             {"size_bytes", u64Size}}));
        }
        jsObjects.push_back(std::move(jsEntry));
    }

    if (refs.m_bQualitySnapshotConflict ||
        (refs.m_bStrictFixedPins && refs.m_bExpectationConflict)) {
        bComplete = false;
    }

    Json jsGuards = {{"schema_version", 1},
                     {"project_id", strProject},
                     {"complete", bComplete},
                     {"packages", std::move(jsPackages)},
                     {"objects", std::move(jsObjects)},
                     {"quality", std::move(jsQuality)},
                     {"splits", std::move(jsSplits)}};
    if (refs.m_bStrictFixedPins) {
        jsGuards["strict_fixed_pins"] = true;
    }
    return jsGuards;
}

bool guardsEntryDigestMatches(const std::string &strExpected, const Json &jsCore) {
    return strExpected == sha256Hex(canonicalJson(jsCore));
}

// ---- feedback ----

struct RequiredRefScan {
    bool m_bComplete = true;
    Json m_jsRefs = Json::array();
    std::vector<std::string> m_vecReasons;
};

bool scanRefArray(const Json &jsArray, const FixedRef &refBase, const std::string &strField,
                  bool bAllowEmpty, bool bRequiresGapReason, const std::string &strGapReason,
                  RequiredRefScan &scan, EvidenceReadSource &source, GuardRefs &guardRefs) {
    if (!jsArray.is_array()) {
        scan.m_bComplete = false;
        scan.m_vecReasons.push_back(strField + "_missing");
        return false;
    }
    if (jsArray.size() > kActiveLearningEvidenceMaxRefsPerField) {
        failEvidence(422, "evidence_too_large", strField + " 超过引用上限");
    }
    if (jsArray.empty()) {
        if (bAllowEmpty && (!bRequiresGapReason || !strGapReason.empty())) {
            return true;
        }
        scan.m_bComplete = false;
        scan.m_vecReasons.push_back(strField + "_empty");
        return false;
    }
    bool bAllOk = true;
    for (const Json &jsRef : jsArray) {
        FixedRef ref;
        std::string strReason;
        if (!parseNestedRef(jsRef, refBase, ref, strReason)) {
            bAllOk = false;
            scan.m_vecReasons.push_back(strField + "_" + strReason);
            continue;
        }
        if (jsRef.is_object() && jsRef.contains("locator")) {
            const Json &jsLocator = jsRef["locator"];
            if (!jsLocator.is_object() || !hasBoundedString(jsLocator, "kind") ||
                !hasBoundedString(jsLocator, "value")) {
                bAllOk = false;
                scan.m_vecReasons.push_back(strField + "_locator_invalid");
                continue;
            }
        }
        // 计划级反馈必须实际读取每个固定引用；只钉路径/摘要不足以支持 plannable。
        std::string strBytes;
        Json jsArtifact;
        std::string strCode;
        std::string strMessage;
        EvidenceReadStatus eStatus = EvidenceReadStatus::kOk;
        if (!source.readArtifact(refToJson(ref), strBytes, jsArtifact, strCode, strMessage,
                                 eStatus)) {
            bAllOk = false;
            scan.m_vecReasons.push_back(strField + "_read_failed");
            continue;
        }
        addGuardPackage(guardRefs, ref);
        addGuardObjectFromArtifact(guardRefs, jsArtifact);
        Json jsScannedRef = {{"field", strField},
                             {"path", ref.m_strPath},
                             {"sha256", ref.m_strSha256},
                             {"package_id", ref.m_strPackageId},
                             {"version", ref.m_u64Version},
                             {"manifest_digest", ref.m_strManifestDigest},
                             {"file_size_bytes", strBytes.size()},
                             {"resolution", "bytes_verified"}};
        if (guardRefs.m_bStrictFixedPins) {
            const std::string strBlobId = stringOf(jsArtifact, "blob_id");
            if (!strBlobId.empty()) {
                jsScannedRef["blob_id"] = strBlobId;
            }
            const auto iterSize = jsArtifact.find("size_bytes");
            if (iterSize != jsArtifact.end() && isUint(*iterSize)) {
                jsScannedRef["size_bytes"] = asUint(*iterSize);
            }
        }
        scan.m_jsRefs.push_back(std::move(jsScannedRef));
    }
    if (!bAllOk) {
        scan.m_bComplete = false;
    }
    return bAllOk;
}

// ---- inventory ----

struct EpisodeResolution {
    Json m_jsRecord = Json::object();
    Json m_jsSelection = Json::object();
    bool m_bSelectionReady = false;
    bool m_bIdentityResolved = false;
    bool m_bProvenanceComplete = false;
    bool m_bProvenanceConflict = false;
    std::string m_strReviewEligibility = "pending_evidence";
    Json m_jsReviewBasis = Json::object();
    std::vector<std::string> m_vecGaps;
    // 服务端质检流转与派生身份；仅供记录严格资格复核复用，不来自调用方声明。
    std::string m_strDerivedPackageId;
    std::uint64_t m_u64DerivedVersion = 0;
    std::uint64_t m_u64DerivedEpisodeIndex = 0;
    Json m_jsQualityFlow = Json::object();
    bool m_bQualityFlowPresent = false;
};

struct ProtectedTriple {
    std::string m_strEpisodeId;
    std::string m_strCollectionBatchId;
    std::string m_strSourceGroupId;

    bool operator==(const ProtectedTriple &) const = default;

    bool operator<(const ProtectedTriple &other) const {
        return std::tie(m_strEpisodeId, m_strCollectionBatchId, m_strSourceGroupId) <
               std::tie(other.m_strEpisodeId, other.m_strCollectionBatchId,
                        other.m_strSourceGroupId);
    }
};

struct UsageResolution {
    bool m_bComplete = false;
    std::string m_strStatus = "missing";
    std::set<std::string> m_setConsumedEpisodeIds;
    std::set<std::string> m_setConsumedSourceGroupIds;
    std::set<std::string> m_setSnapshotContainsEpisodeIds;
    Json m_jsNormalized = Json::object();
    std::vector<std::string> m_vecGaps;
};

struct IsolationResolution {
    bool m_bComplete = false;
    std::string m_strStatus = "missing";
    std::set<ProtectedTriple> m_setProtected;
    Json m_jsNormalized = Json::object();
    std::vector<std::string> m_vecGaps;
};

// 规范 source 时间：只接受非空字符串；缺失就是缺失，不回退 mtime。
std::optional<std::string> sourceTimeOf(const Json &jsObject) {
    const std::string strValue = stringOf(jsObject, "started_at");
    if (strValue.empty() || strValue.size() > kActiveLearningEvidenceMaxStringBytes) {
        return std::nullopt;
    }
    return strValue;
}

bool resolveConversion(EvidenceReadSource &source,
                       const Json &jsEpisode, FixedRef &refOriginalOut,
                       FixedRef &refDerivedOut, Json &jsDerivedExtra,
                       std::vector<std::string> &vecGaps, GuardRefs &guardRefs) {
    const Json *pOriginal = findObjectField(jsEpisode, "original");
    const Json *pDerived = findObjectField(jsEpisode, "derived");
    if (pOriginal == nullptr || pDerived == nullptr) {
        vecGaps.push_back("episode_identity_refs_missing");
        return false;
    }
    FixedRef refOriginalDeclared;
    FixedRef refDerivedDeclared;
    std::string strReason;
    // 原始/派生必须是完整固定 package/version/manifest_digest 引用；不从顶层包猜测。
    if (!parsePackagePin(*pOriginal, refOriginalDeclared, strReason)) {
        vecGaps.push_back("original_ref_" + strReason);
        return false;
    }
    if (!parsePackagePin(*pDerived, refDerivedDeclared, strReason)) {
        vecGaps.push_back("derived_ref_" + strReason);
        return false;
    }
    if (!pDerived->contains("episode_index") || !isUint((*pDerived)["episode_index"])) {
        vecGaps.push_back("derived_episode_index_missing");
        return false;
    }
    const std::uint64_t u64EpisodeIndex = asUint((*pDerived)["episode_index"]);

    Json jsOriginalVersion;
    Json jsDerivedVersion;
    if (!readVersionOrGap(source, refOriginalDeclared, jsOriginalVersion, vecGaps) ||
        !readVersionOrGap(source, refDerivedDeclared, jsDerivedVersion, vecGaps)) {
        return false;
    }

    // 派生包的固定 source 必须回到声明的原始包/版本；标注叠加产生的同包中间版本
    // 在报告/数据条目核对后沿 source 链回溯验证（见下方）。

    // 派生版本内的转换报告是固定证据：唯一路径、已提交、摘要匹配。
    Json jsReportEntry;
    if (!findUniqueManifestEntry(jsDerivedVersion, "conversion/report.json", jsReportEntry)) {
        vecGaps.push_back("conversion_report_missing");
        return false;
    }
    std::string strReportSha;
    if (!isCommittedEntry(jsReportEntry, strReportSha)) {
        vecGaps.push_back("conversion_report_uncommitted");
        return false;
    }
    const std::string strReportBlobId = stringOf(jsReportEntry, "blob_id");
    FixedRef refReport = refDerivedDeclared;
    refReport.m_strPath = "conversion/report.json";
    refReport.m_strSha256 = strReportSha;
    std::string strReportBytes;
    Json jsReportArtifact;
    std::string strCode;
    std::string strMessage;
    EvidenceReadStatus eStatus = EvidenceReadStatus::kOk;
    if (!source.readArtifact(refToJson(refReport), strReportBytes, jsReportArtifact, strCode,
                             strMessage, eStatus)) {
        vecGaps.push_back("conversion_report_unavailable");
        return false;
    }
    addGuardPackage(guardRefs, refReport);
    addGuardObjectFromArtifact(guardRefs, jsReportArtifact);
    Json jsReport;
    try {
        jsReport = parseBounded(strReportBytes);
    } catch (const EvidenceError &) {
        vecGaps.push_back("conversion_report_invalid");
        return false;
    }
    const Json *pProvenance = findObjectField(jsReport, "provenance");
    const Json &jsProvenance = pProvenance != nullptr ? *pProvenance : jsReport;
    const std::string strHdf5Digest = stringOf(jsProvenance, "hdf5_digest");
    const std::string strLerobotDigest = stringOf(jsProvenance, "lerobot_digest");
    if (!isSha256(strHdf5Digest) || !isSha256(strLerobotDigest)) {
        vecGaps.push_back("conversion_digests_missing");
        return false;
    }

    const Json *pMap = findArrayField(jsProvenance, "episode_map");
    if (pMap == nullptr) {
        pMap = findArrayField(jsReport, "episode_map");
    }
    if (pMap == nullptr) {
        vecGaps.push_back("conversion_episode_map_missing");
        return false;
    }
    if (pMap->size() > kActiveLearningEvidenceMaxEpisodes) {
        vecGaps.push_back("conversion_episode_map_too_large");
        return false;
    }
    std::string strMappedPath;
    int nMapMatches = 0;
    for (const Json &jsMap : *pMap) {
        if (!jsMap.is_object() || !jsMap.contains("episode_index") ||
            !isUint(jsMap["episode_index"])) {
            continue;
        }
        if (asUint(jsMap["episode_index"]) != u64EpisodeIndex) {
            continue;
        }
        ++nMapMatches;
        std::string strPath = stringOf(jsMap, "path");
        if (strPath.empty()) {
            strPath = stringOf(jsMap, "file");
        }
        if (strPath.empty()) {
            strPath = stringOf(jsMap, "hdf5_path");
        }
        strMappedPath = strPath;
    }
    if (nMapMatches != 1 || strMappedPath.empty()) {
        vecGaps.push_back("conversion_episode_map_ambiguous");
        return false;
    }
    const std::string strDeclaredOriginalPath = stringOf(*pOriginal, "path");
    if (!strDeclaredOriginalPath.empty() && strDeclaredOriginalPath != strMappedPath) {
        vecGaps.push_back("original_path_conflicts_with_conversion");
        return false;
    }

    Json jsRawEntry;
    if (!findUniqueManifestEntry(jsOriginalVersion, strMappedPath, jsRawEntry)) {
        vecGaps.push_back("original_hdf5_missing");
        return false;
    }
    std::string strRawSha;
    if (!isCommittedEntry(jsRawEntry, strRawSha)) {
        vecGaps.push_back("original_hdf5_uncommitted");
        return false;
    }
    // 转换报告声明的 HDF5 摘要必须等于原始包 Manifest 的实际摘要；这是 canonical source。
    if (strRawSha != strHdf5Digest) {
        vecGaps.push_back("original_hdf5_digest_mismatch");
        return false;
    }
    addGuardObjectFromEntry(guardRefs, jsRawEntry, strMappedPath);
    const std::string strDeclaredOriginalSha = stringOf(*pOriginal, "sha256");
    if (!strDeclaredOriginalSha.empty() && strDeclaredOriginalSha != strRawSha) {
        vecGaps.push_back("original_sha256_conflict");
        return false;
    }

    // 声明的派生数据条目必须是派生版本 Manifest 中真实、已提交且摘要一致的文件。
    const Json *pDataEntryRef = findObjectField(*pDerived, "data_entry_ref");
    FixedRef refDataEntry;
    std::string strDataEntryReason;
    if (pDataEntryRef == nullptr ||
        !parseNestedRef(*pDataEntryRef, refDerivedDeclared, refDataEntry, strDataEntryReason)) {
        vecGaps.push_back("derived_data_entry_ref_missing");
        return false;
    }
    // 数据条目只能来自声明的派生包/版本本身；指向其他版本会绕过本次固定证据。
    if (refDataEntry.m_strPackageId != refDerivedDeclared.m_strPackageId ||
        refDataEntry.m_u64Version != refDerivedDeclared.m_u64Version) {
        vecGaps.push_back("derived_data_entry_ref_not_declared_version");
        return false;
    }
    if (refDataEntry.m_strManifestDigest != refDerivedDeclared.m_strManifestDigest) {
        vecGaps.push_back("derived_data_entry_ref_manifest_mismatch");
        return false;
    }
    Json jsDataEntry;
    if (!findUniqueManifestEntry(jsDerivedVersion, refDataEntry.m_strPath, jsDataEntry)) {
        vecGaps.push_back("derived_data_entry_missing");
        return false;
    }
    std::string strDataEntrySha;
    if (!isCommittedEntry(jsDataEntry, strDataEntrySha) ||
        strDataEntrySha != refDataEntry.m_strSha256) {
        vecGaps.push_back("derived_data_entry_digest_mismatch");
        return false;
    }
    const std::string strDataEntryBlobId = stringOf(jsDataEntry, "blob_id");
    addGuardObjectFromEntry(guardRefs, jsDataEntry, refDataEntry.m_strPath);

    // 标注/质检叠加会在同包内追加 PUBLISHED 版本，source 指向上一个同包版本。
    // 只沿严格递减的同包固定版本有界回溯，终点必须是声明的原始包/版本；中间跨包、
    // 版本重复/不降、摘要声明不符，或转换报告/派生数据条目被替换都整份拒绝。
    std::set<std::pair<std::string, std::uint64_t>> setVisited;
    setVisited.emplace(refDerivedDeclared.m_strPackageId, refDerivedDeclared.m_u64Version);
    std::string strCurrentPackage = refDerivedDeclared.m_strPackageId;
    std::uint64_t u64CurrentVersion = refDerivedDeclared.m_u64Version;
    Json jsCurrentSource = Json(nullptr);
    const Json *pInitialSource = findObjectField(jsDerivedVersion, "source");
    if (pInitialSource != nullptr) {
        jsCurrentSource = *pInitialSource;
    }
    for (std::size_t nDepth = 0;; ++nDepth) {
        if (nDepth >= kActiveLearningEvidenceMaxParentChain) {
            vecGaps.push_back("derived_source_chain_too_deep");
            return false;
        }
        if (!jsCurrentSource.is_object()) {
            vecGaps.push_back("derived_source_missing");
            return false;
        }
        DerivedSourceLink link;
        std::string strSourceReason;
        if (!parseDerivedSourceLink(jsCurrentSource, link, strSourceReason)) {
            vecGaps.push_back("derived_source_" + strSourceReason);
            return false;
        }
        if (link.m_strPackageId == refOriginalDeclared.m_strPackageId &&
            link.m_u64Version == refOriginalDeclared.m_u64Version) {
            // 终点：source 精确指向声明的原始包/版本；声明的摘要若有则必须一致。
            if (link.m_strPackageId == strCurrentPackage &&
                link.m_u64Version >= u64CurrentVersion) {
                vecGaps.push_back("derived_source_not_decreasing");
                return false;
            }
            if (!link.m_strManifestDigest.empty() &&
                link.m_strManifestDigest != stringOf(jsOriginalVersion, "manifest_digest")) {
                vecGaps.push_back("derived_source_manifest_mismatch");
                return false;
            }
            break;
        }
        if (link.m_strPackageId != strCurrentPackage) {
            // 交叉包只能作为终点；直接派生路径沿用原错误码，中间跳包单独记录。
            vecGaps.push_back(nDepth == 0 ? "derived_source_mismatch"
                                          : "derived_source_cross_package");
            return false;
        }
        if (!setVisited.emplace(link.m_strPackageId, link.m_u64Version).second) {
            vecGaps.push_back("derived_source_loop");
            return false;
        }
        if (link.m_u64Version >= u64CurrentVersion) {
            vecGaps.push_back("derived_source_not_decreasing");
            return false;
        }
        Json jsParentVersion;
        if (!readPublishedParentVersion(source, link, "derived_parent", jsParentVersion,
                                        vecGaps)) {
            return false;
        }
        FixedRef refParent;
        refParent.m_strPackageId = link.m_strPackageId;
        refParent.m_u64Version = link.m_u64Version;
        refParent.m_strManifestDigest = stringOf(jsParentVersion, "manifest_digest");
        addGuardPackage(guardRefs, refParent);

        Json jsParentReport;
        std::string strParentReportSha;
        if (!findUniqueManifestEntry(jsParentVersion, "conversion/report.json",
                                     jsParentReport) ||
            !isCommittedEntry(jsParentReport, strParentReportSha) ||
            strParentReportSha != strReportSha ||
            stringOf(jsParentReport, "blob_id") != strReportBlobId) {
            vecGaps.push_back("derived_conversion_report_changed");
            return false;
        }
        addGuardObjectFromEntry(guardRefs, jsParentReport, "conversion/report.json");

        Json jsParentData;
        std::string strParentDataSha;
        if (!findUniqueManifestEntry(jsParentVersion, refDataEntry.m_strPath,
                                     jsParentData) ||
            !isCommittedEntry(jsParentData, strParentDataSha) ||
            strParentDataSha != strDataEntrySha ||
            stringOf(jsParentData, "blob_id") != strDataEntryBlobId) {
            vecGaps.push_back("derived_data_entry_changed");
            return false;
        }
        addGuardObjectFromEntry(guardRefs, jsParentData, refDataEntry.m_strPath);

        strCurrentPackage = link.m_strPackageId;
        u64CurrentVersion = link.m_u64Version;
        const Json *pParentSource = findObjectField(jsParentVersion, "source");
        jsCurrentSource = pParentSource != nullptr ? *pParentSource : Json(nullptr);
    }

    refOriginalOut = refOriginalDeclared;
    refOriginalOut.m_strManifestDigest = stringOf(jsOriginalVersion, "manifest_digest");
    refOriginalOut.m_strPath = strMappedPath;
    refOriginalOut.m_strSha256 = strRawSha;

    refDerivedOut = refDerivedDeclared;
    refDerivedOut.m_strManifestDigest = stringOf(jsDerivedVersion, "manifest_digest");
    jsDerivedExtra = {{"package_id", refDerivedOut.m_strPackageId},
                      {"version", refDerivedOut.m_u64Version},
                      {"manifest_digest", refDerivedOut.m_strManifestDigest},
                      {"episode_index", u64EpisodeIndex},
                      {"conversion_ref", {{"path", "conversion/report.json"},
                                          {"sha256", strReportSha}}},
                      {"data_entry_ref", {{"path", refDataEntry.m_strPath},
                                          {"sha256", strDataEntrySha}}},
                      {"hdf5_digest", strHdf5Digest},
                      {"lerobot_digest", strLerobotDigest}};
    (void)jsReportArtifact;
    return true;
}

bool resolveProvenance(EvidenceReadSource &source, const FixedRef &refTop,
                       const Json &jsEpisode, const std::string &strExpectedEpisodeId,
                       const std::string &strExpectedTaskId,
                       const std::string &strExpectedSceneId,
                       const std::string &strExpectedBatchId,
                       const std::string &strExpectedSourceGroupId, FixedRef &refOut,
                       std::optional<std::string> &optStartedAt,
                       std::vector<std::string> &vecGaps, GuardRefs &guardRefs) {
    const Json *pProvenanceRef = findObjectField(jsEpisode, "provenance_ref");
    if (pProvenanceRef == nullptr) {
        vecGaps.push_back("provenance_ref_missing");
        return false;
    }
    std::string strReason;
    if (!parseNestedRef(*pProvenanceRef, refTop, refOut, strReason)) {
        vecGaps.push_back("provenance_ref_" + strReason);
        return false;
    }
    std::string strBytes;
    Json jsArtifact;
    std::string strCode;
    std::string strMessage;
    EvidenceReadStatus eStatus = EvidenceReadStatus::kOk;
    if (!source.readArtifact(refToJson(refOut), strBytes, jsArtifact, strCode, strMessage,
                             eStatus)) {
        vecGaps.push_back("provenance_unavailable");
        return false;
    }
    addGuardPackage(guardRefs, refOut);
    addGuardObjectFromArtifact(guardRefs, jsArtifact);
    Json jsProv;
    try {
        jsProv = parseBounded(strBytes);
    } catch (const EvidenceError &) {
        vecGaps.push_back("provenance_invalid_json");
        return false;
    }
    const std::string strEpisodeId = stringOf(jsProv, "episode_id");
    const std::string strTaskId = stringOf(jsProv, "task_id");
    const std::string strSceneId = stringOf(jsProv, "scene_id");
    if (strEpisodeId != strExpectedEpisodeId) {
        vecGaps.push_back("provenance_episode_mismatch");
        return false;
    }
    if (!strExpectedTaskId.empty() && strTaskId != strExpectedTaskId) {
        vecGaps.push_back("provenance_task_mismatch");
        return false;
    }
    if (!strExpectedSceneId.empty() && strSceneId != strExpectedSceneId) {
        vecGaps.push_back("provenance_scene_mismatch");
        return false;
    }
    if (!strExpectedBatchId.empty() &&
        stringOf(jsProv, "collection_batch_id") != strExpectedBatchId) {
        vecGaps.push_back("provenance_batch_mismatch");
        return false;
    }
    // source_group_id 是规范 raw HDF5 内容身份；声明必须是已核验的 raw sha，别名先解析。
    const std::string strProvenanceSource = stringOf(jsProv, "source_group_id");
    if (!isSha256(strProvenanceSource)) {
        vecGaps.push_back("provenance_source_group_not_canonical");
        return false;
    }
    if (!strExpectedSourceGroupId.empty() && strProvenanceSource != strExpectedSourceGroupId) {
        vecGaps.push_back("provenance_source_group_mismatch");
        return false;
    }
    if (stringOf(jsProv, "recording_status") != "saved") {
        vecGaps.push_back("provenance_not_saved");
        return false;
    }
    if (stringOf(jsProv, "outcome") != "success" ||
        stringOf(jsProv, "outcome_source") != "operator" ||
        !hasBoundedString(jsProv, "marked_by") || !hasBoundedString(jsProv, "marked_at")) {
        vecGaps.push_back("provenance_outcome_untrusted");
        return false;
    }
    const Json *pControl = findObjectField(jsProv, "control");
    if (pControl == nullptr || stringOf(*pControl, "mode") != "teleop_only" ||
        stringOf(*pControl, "coverage") != "complete" ||
        pControl->value("autonomous_intervals", std::int64_t{-1}) != 0 ||
        pControl->value("takeover_count", std::int64_t{-1}) != 0) {
        vecGaps.push_back("provenance_teleop_incomplete");
        return false;
    }
    FixedRef refControl;
    if (!parseNestedRef(pControl->value("evidence_ref", Json::object()), refOut, refControl,
                        strReason)) {
        vecGaps.push_back("provenance_control_evidence_missing");
        return false;
    }
    // 控制证据必须实际可读且摘要匹配；只钉路径不能证明全程纯遥操作。
    std::string strControlBytes;
    Json jsControlArtifact;
    std::string strControlCode;
    std::string strControlMessage;
    EvidenceReadStatus eControlStatus = EvidenceReadStatus::kOk;
    if (!source.readArtifact(refToJson(refControl), strControlBytes, jsControlArtifact,
                             strControlCode, strControlMessage, eControlStatus)) {
        vecGaps.push_back("provenance_control_evidence_unreadable");
        return false;
    }
    addGuardPackage(guardRefs, refControl);
    addGuardObjectFromArtifact(guardRefs, jsControlArtifact);
    optStartedAt = sourceTimeOf(jsProv);
    if (!optStartedAt.has_value()) {
        vecGaps.push_back("provenance_source_time_missing");
        return false;
    }
    return true;
}

std::string evaluateReviewEligibility(const Json &jsFlow, bool bPresent, bool bProvenanceOk,
                                      bool bConflict, Json &jsBasis,
                                      std::vector<std::string> &vecGaps) {
    jsBasis = Json{{"quality_flow_present", bPresent}};
    if (bConflict) {
        return "invalid";
    }
    if (!bProvenanceOk) {
        return "pending_evidence";
    }
    if (!bPresent) {
        jsBasis["quality_state"] = nullptr;
        return "awaiting_annotation";
    }
    const std::string strState = stringOf(jsFlow, "state");
    const Json *pReview = findObjectField(jsFlow, "review");
    const std::string strReviewDecision =
        pReview != nullptr ? stringOf(*pReview, "decision") : std::string();
    jsBasis["quality_state"] = strState;
    jsBasis["machine_decision"] = stringOf(jsFlow, "machine_decision");
    jsBasis["review_decision"] = strReviewDecision;
    if (strState == "QUARANTINED" || strReviewDecision == "REJECT_DATA") {
        return "rejected";
    }
    if (strState == "APPROVED") {
        const Json jsAdmission = workflow::admission(jsFlow);
        const bool bEligible = jsAdmission.value("eligible", false);
        jsBasis["admission_eligible"] = bEligible;
        jsBasis["admission_reasons"] = jsAdmission.value("reasons", Json::array());
        if (bEligible) {
            return "approved";
        }
        vecGaps.push_back("admission_reasons_present");
        return "pending_evidence";
    }
    if (strState == "RETURNED" || strState == "NEEDS_CONFIRMATION" ||
        strState == "QC_FAILED") {
        vecGaps.push_back("quality_state_" + strState);
        return "pending_evidence";
    }
    return "awaiting_annotation";
}

EpisodeResolution resolveInventoryEpisode(EvidenceReadSource &source, const FixedRef &refTop,
                                          const Json &jsEpisode, GuardRefs &guardRefs) {
    EpisodeResolution resolved;
    const std::string strEpisodeId = stringOf(jsEpisode, "episode_id");
    const std::string strTaskId = stringOf(jsEpisode, "task_id");
    const std::string strSceneId = stringOf(jsEpisode, "scene_id");
    const std::string strBatchId = stringOf(jsEpisode, "collection_batch_id");
    const std::string strSourceGroupId = stringOf(jsEpisode, "source_group_id");
    if (strEpisodeId.empty() || strTaskId.empty() || strSceneId.empty() ||
        strBatchId.empty() || strSourceGroupId.empty()) {
        resolved.m_vecGaps.push_back("episode_identity_incomplete");
        resolved.m_jsRecord = {{"episode_id", strEpisodeId},
                               {"task_id", strTaskId},
                               {"scene_id", strSceneId},
                               {"collection_batch_id", strBatchId},
                               {"source_group_id", strSourceGroupId},
                               {"review_eligibility", "pending_evidence"},
                               {"gaps", resolved.m_vecGaps}};
        return resolved;
    }

    FixedRef refOriginal;
    FixedRef refDerived;
    Json jsDerivedExtra = Json::object();
    const bool bConversion =
        resolveConversion(source, jsEpisode, refOriginal, refDerived, jsDerivedExtra,
                          resolved.m_vecGaps, guardRefs);

    FixedRef refProvenance;
    std::optional<std::string> optStartedAt;
    const bool bProvenance = resolveProvenance(
        source, refTop, jsEpisode, strEpisodeId, strTaskId, strSceneId, strBatchId,
        bConversion ? refOriginal.m_strSha256 : std::string(), refProvenance, optStartedAt,
        resolved.m_vecGaps, guardRefs);

    // 声明的源时间必须与固定 provenance 一致；缺失时源时间是未知，不取 mtime。
    const std::optional<std::string> optDeclaredStartedAt = sourceTimeOf(jsEpisode);
    if (optDeclaredStartedAt.has_value() && optStartedAt.has_value() &&
        *optDeclaredStartedAt != *optStartedAt) {
        resolved.m_vecGaps.push_back("started_at_conflicts_with_provenance");
        resolved.m_bProvenanceConflict = true;
    }
    if (optStartedAt.has_value()) {
        resolved.m_bProvenanceComplete = bProvenance;
    }

    // source_group_id 必须等于已核验 raw HDF5 摘要；任意别名/自填组只按待核对处理。
    std::string strCanonicalSourceGroupId = strSourceGroupId;
    bool bSourceGroupConflict = false;
    if (bConversion) {
        strCanonicalSourceGroupId = refOriginal.m_strSha256;
        if (strSourceGroupId != strCanonicalSourceGroupId) {
            resolved.m_vecGaps.push_back("source_group_id_not_canonical_raw_sha");
            bSourceGroupConflict = true;
            resolved.m_bProvenanceConflict = true;
        }
    }
    resolved.m_bIdentityResolved = bConversion && !bSourceGroupConflict;
    resolved.m_bProvenanceComplete =
        bProvenance && !resolved.m_bProvenanceConflict;
    if (bConversion) {
        addGuardPackage(guardRefs, refOriginal);
        addGuardPackage(guardRefs, refDerived);

        resolved.m_strDerivedPackageId = refDerived.m_strPackageId;
        resolved.m_u64DerivedVersion = refDerived.m_u64Version;
        resolved.m_u64DerivedEpisodeIndex =
            jsDerivedExtra.value("episode_index", std::uint64_t{0});
        Json jsFlow;
        bool bFlowPresent = false;
        std::string strFlowError;
        const bool bFlowRead =
            source.readQualityFlow(refDerived.m_strPackageId,
                                   resolved.m_u64DerivedEpisodeIndex, jsFlow, bFlowPresent,
                                   strFlowError);
        // 资格判定用的这次读取必须与 guard 快照一致；同键后续读取不同即冲突。
        const bool bSnapshotAgree =
            recordQualitySnapshot(guardRefs, refDerived.m_strPackageId,
                                  resolved.m_u64DerivedEpisodeIndex, bFlowRead, bFlowPresent,
                                  jsFlow);
        resolved.m_bQualityFlowPresent =
            bFlowRead && bFlowPresent && bSnapshotAgree;
        if (resolved.m_bQualityFlowPresent) {
            resolved.m_jsQualityFlow = jsFlow;
        }
        if (!bFlowRead) {
            resolved.m_vecGaps.push_back("quality_flow_unreadable");
        }
        if (!bSnapshotAgree) {
            resolved.m_vecGaps.push_back("quality_flow_read_conflict");
        }
        resolved.m_strReviewEligibility =
            evaluateReviewEligibility(jsFlow, bFlowRead && bFlowPresent,
                                      resolved.m_bProvenanceComplete,
                                      resolved.m_bProvenanceConflict, resolved.m_jsReviewBasis,
                                      resolved.m_vecGaps);
        if (!bFlowRead || !bSnapshotAgree) {
            resolved.m_strReviewEligibility = "invalid";
        }
    } else {
        resolved.m_strReviewEligibility = "pending_evidence";
    }

    resolved.m_bSelectionReady = bConversion && !bSourceGroupConflict;
    resolved.m_jsRecord = {
        {"episode_id", strEpisodeId},
        {"task_id", strTaskId},
        {"scene_id", strSceneId},
        {"collection_batch_id", strBatchId},
        {"source_group_id", strCanonicalSourceGroupId},
        {"declared_source_group_id", strSourceGroupId},
        {"started_at", optStartedAt.has_value() ? Json(*optStartedAt) : Json(nullptr)},
        {"original", bConversion ? Json{{"package_id", refOriginal.m_strPackageId},
                                        {"version", refOriginal.m_u64Version},
                                        {"manifest_digest", refOriginal.m_strManifestDigest},
                                        {"path", refOriginal.m_strPath},
                                        {"sha256", refOriginal.m_strSha256}}
                                  : Json(nullptr)},
        {"derived", bConversion ? jsDerivedExtra : Json(nullptr)},
        {"provenance_ref", bProvenance ? normalizedRef(refProvenance, Json::object())
                                        : Json(nullptr)},
        {"review_eligibility", resolved.m_strReviewEligibility},
        {"review_basis", resolved.m_jsReviewBasis},
        {"gaps", resolved.m_vecGaps}};
    if (resolved.m_bSelectionReady) {
        resolved.m_jsSelection = {
            {"episode_id", strEpisodeId},
            {"task_id", strTaskId},
            {"scene_id", strSceneId},
            {"collection_batch_id", strBatchId},
            {"source_group_id", strCanonicalSourceGroupId},
            {"started_at", optStartedAt.has_value() ? Json(*optStartedAt) : Json(nullptr)},
            {"original", {{"package_id", refOriginal.m_strPackageId},
                          {"version", refOriginal.m_u64Version},
                          {"manifest_digest", refOriginal.m_strManifestDigest}}},
            {"derived", {{"package_id", refDerived.m_strPackageId},
                         {"version", refDerived.m_u64Version},
                         {"manifest_digest", refDerived.m_strManifestDigest},
                         {"episode_index",
                          jsDerivedExtra.value("episode_index", std::uint64_t{0})}}},
            {"source_evidence", {{"path", refProvenance.m_strPath},
                                 {"sha256", refProvenance.m_strSha256}}},
            {"review_eligibility", resolved.m_strReviewEligibility}};
        guardRefs.m_setSplits.emplace("batch", strBatchId);
        guardRefs.m_setSplits.emplace("source", strCanonicalSourceGroupId);
    }
    return resolved;
}

UsageResolution resolveUsage(EvidenceReadSource &source, const FixedRef &refTop,
                              const ModelIdentity &referenceModel, const Json &jsInventory,
                              GuardRefs &guardRefs) {
    UsageResolution usage;
    const Json *pUseRef = findObjectField(jsInventory, "actual_use_ref");
    if (pUseRef == nullptr) {
        usage.m_vecGaps.push_back("actual_use_ref_missing");
        usage.m_jsNormalized = {{"status", "missing"}, {"gaps", usage.m_vecGaps}};
        return usage;
    }
    FixedRef refUse;
    std::string strReason;
    if (!parseNestedRef(*pUseRef, refTop, refUse, strReason)) {
        usage.m_vecGaps.push_back("actual_use_ref_" + strReason);
        usage.m_jsNormalized = {{"status", "invalid"}, {"gaps", usage.m_vecGaps}};
        return usage;
    }
    std::string strBytes;
    Json jsArtifact;
    std::string strCode;
    std::string strMessage;
    EvidenceReadStatus eStatus = EvidenceReadStatus::kOk;
    if (!source.readArtifact(refToJson(refUse), strBytes, jsArtifact, strCode, strMessage,
                             eStatus)) {
        usage.m_vecGaps.push_back("actual_use_unavailable");
        usage.m_jsNormalized = {{"status", "unavailable"}, {"gaps", usage.m_vecGaps}};
        return usage;
    }
    addGuardPackage(guardRefs, refUse);
    addGuardObjectFromArtifact(guardRefs, jsArtifact);
    Json jsUsage;
    try {
        jsUsage = parseBounded(strBytes);
    } catch (const EvidenceError &) {
        usage.m_vecGaps.push_back("actual_use_invalid_json");
        usage.m_jsNormalized = {{"status", "invalid"}, {"gaps", usage.m_vecGaps}};
        return usage;
    }
    if (jsUsage.value("schema_version", 0) != 1) {
        usage.m_vecGaps.push_back("actual_use_schema_unsupported");
        usage.m_jsNormalized = {{"status", "invalid"}, {"gaps", usage.m_vecGaps}};
        return usage;
    }
    const Json *pCheckpoint = findObjectField(jsUsage, "reference_checkpoint_ref");
    const ModelIdentity checkpoint =
        pCheckpoint != nullptr ? normalizeModelRef(*pCheckpoint) : ModelIdentity{};
    if (!checkpoint.m_bValid) {
        usage.m_vecGaps.push_back("actual_use_checkpoint_invalid");
    } else if (!referenceModel.m_bValid ||
               checkpoint.m_strComparisonDigest != referenceModel.m_strComparisonDigest) {
        usage.m_vecGaps.push_back("actual_use_checkpoint_mismatch");
    }

    // 父链必须显式且连通：按 oldest→newest 排列，每项 parent 指向上一项摘要，参考检查点
    // 的 parent 指向链尾；空链时参考检查点不得声明 parent。
    const Json *pChain = findArrayField(jsUsage, "parent_chain");
    std::vector<std::string> vecChainDigests;
    std::vector<Json> vecChainRefs;
    bool bChainValid = pChain != nullptr &&
                       pChain->size() <= kActiveLearningEvidenceMaxParentChain;
    std::string strExpectedParent;
    bool bHasExpectedParent = false;
    if (pChain != nullptr) {
        std::set<std::string> setChainSeen;
        for (const Json &jsParent : *pChain) {
            const ModelIdentity parent = normalizeModelRef(jsParent);
            if (!parent.m_bValid || parent.m_strComparisonDigest ==
                                        checkpoint.m_strComparisonDigest) {
                bChainValid = false;
                usage.m_vecGaps.push_back("actual_use_parent_chain_incomplete");
                continue;
            }
            if (!setChainSeen.insert(parent.m_strComparisonDigest).second) {
                bChainValid = false;
                usage.m_vecGaps.push_back("actual_use_parent_chain_duplicate");
                continue;
            }
            if (!jsParent.contains("parent_comparison_digest")) {
                bChainValid = false;
                usage.m_vecGaps.push_back(
                    "actual_use_parent_chain_parent_digest_missing");
            } else {
                const Json &jsParentField = jsParent["parent_comparison_digest"];
                if (bHasExpectedParent) {
                    if (!jsParentField.is_string() ||
                        !isSha256(jsParentField.get<std::string>()) ||
                        jsParentField.get<std::string>() != strExpectedParent) {
                        bChainValid = false;
                        usage.m_vecGaps.push_back("actual_use_parent_chain_disconnected");
                    }
                } else if (!jsParentField.is_null()) {
                    bChainValid = false;
                    usage.m_vecGaps.push_back("actual_use_parent_chain_root_has_parent");
                }
            }
            strExpectedParent = parent.m_strComparisonDigest;
            bHasExpectedParent = true;
            vecChainDigests.push_back(parent.m_strComparisonDigest);
            vecChainRefs.push_back(parent.m_jsNormalized);
        }
    } else {
        usage.m_vecGaps.push_back("actual_use_parent_chain_missing");
    }
    if (checkpoint.m_bValid) {
        if (pCheckpoint == nullptr ||
            !pCheckpoint->contains("parent_comparison_digest")) {
            bChainValid = false;
            usage.m_vecGaps.push_back("actual_use_reference_parent_digest_missing");
        } else {
            const Json &jsReferenceParent = (*pCheckpoint)["parent_comparison_digest"];
            if (bHasExpectedParent) {
                if (!jsReferenceParent.is_string() ||
                    !isSha256(jsReferenceParent.get<std::string>()) ||
                    jsReferenceParent.get<std::string>() != strExpectedParent) {
                    bChainValid = false;
                    usage.m_vecGaps.push_back("actual_use_reference_parent_disconnected");
                }
            } else if (!jsReferenceParent.is_null()) {
                bChainValid = false;
                usage.m_vecGaps.push_back("actual_use_reference_parent_without_chain");
            }
        }
    }

    std::set<std::string> setExpectedCheckpoints;
    if (checkpoint.m_bValid) {
        setExpectedCheckpoints.insert(checkpoint.m_strComparisonDigest);
    }
    for (const std::string &strDigest : vecChainDigests) {
        setExpectedCheckpoints.insert(strDigest);
    }
    const Json *pLists = findArrayField(jsUsage, "runtime_lists");
    if (pLists == nullptr || pLists->empty() ||
        pLists->size() > kActiveLearningEvidenceMaxRuntimeLists) {
        usage.m_vecGaps.push_back("actual_use_runtime_lists_missing");
    }
    bool bListsValid = pLists != nullptr && !pLists->empty();
    std::set<std::string> setCoveredCheckpoints;
    Json jsLists = Json::array();
    if (pLists != nullptr) {
        for (const Json &jsList : *pLists) {
            if (!jsList.is_object()) {
                bListsValid = false;
                continue;
            }
            const std::string strRuntimeId = stringOf(jsList, "runtime_id");
            const Json *pListCheckpoint = findObjectField(jsList, "checkpoint_ref");
            const ModelIdentity listCheckpoint =
                pListCheckpoint != nullptr ? normalizeModelRef(*pListCheckpoint)
                                           : ModelIdentity{};
            const std::string strListDigest = listCheckpoint.m_strComparisonDigest;
            const bool bExpected = listCheckpoint.m_bValid &&
                                   setExpectedCheckpoints.contains(strListDigest);
            if (strRuntimeId.empty() || !bExpected) {
                bListsValid = false;
                usage.m_vecGaps.push_back("actual_use_runtime_list_checkpoint_unexpected");
                continue;
            }
            if (!setCoveredCheckpoints.insert(strListDigest).second) {
                bListsValid = false;
                usage.m_vecGaps.push_back("actual_use_runtime_list_duplicate");
                continue;
            }
            const Json *pRecordsRef = findObjectField(jsList, "records_ref");
            FixedRef refRecords;
            std::string strRecordsReason;
            if (pRecordsRef == nullptr ||
                !parseNestedRef(*pRecordsRef, refUse, refRecords, strRecordsReason)) {
                bListsValid = false;
                usage.m_vecGaps.push_back("actual_use_runtime_records_ref_missing");
                continue;
            }
            std::string strRecordsBytes;
            Json jsRecordsArtifact;
            std::string strRecordsCode;
            std::string strRecordsMessage;
            EvidenceReadStatus eRecordsStatus = EvidenceReadStatus::kOk;
            if (!source.readArtifact(refToJson(refRecords), strRecordsBytes, jsRecordsArtifact,
                                     strRecordsCode, strRecordsMessage, eRecordsStatus)) {
                bListsValid = false;
                usage.m_vecGaps.push_back("actual_use_runtime_records_unreadable");
                continue;
            }
            addGuardPackage(guardRefs, refRecords);
            addGuardObjectFromArtifact(guardRefs, jsRecordsArtifact);
            Json jsRecords;
            try {
                jsRecords = parseBounded(strRecordsBytes);
            } catch (const EvidenceError &) {
                bListsValid = false;
                usage.m_vecGaps.push_back("actual_use_runtime_records_invalid");
                continue;
            }
            const Json *pRecordsCheckpoint = findObjectField(jsRecords, "checkpoint_ref");
            const ModelIdentity recordsCheckpoint =
                pRecordsCheckpoint != nullptr ? normalizeModelRef(*pRecordsCheckpoint)
                                              : ModelIdentity{};
            if (!recordsCheckpoint.m_bValid ||
                recordsCheckpoint.m_strComparisonDigest != strListDigest) {
                bListsValid = false;
                usage.m_vecGaps.push_back("actual_use_runtime_records_identity_mismatch");
                continue;
            }
            const Json *pConsumedEpisodes =
                findArrayField(jsRecords, "consumed_episode_ids");
            const Json *pConsumedSources =
                findArrayField(jsRecords, "consumed_source_group_ids");
            if (pConsumedEpisodes == nullptr || pConsumedSources == nullptr) {
                bListsValid = false;
                usage.m_vecGaps.push_back("actual_use_runtime_records_arrays_missing");
                continue;
            }
            Json jsListOut = {{"runtime_id", strRuntimeId},
                              {"checkpoint_ref", listCheckpoint.m_jsNormalized},
                              {"records_ref", {{"path", refRecords.m_strPath},
                                               {"sha256", refRecords.m_strSha256}}},
                              {"consumed_episode_ids", Json::array()},
                              {"consumed_source_group_ids", Json::array()}};
            for (const Json &jsId : *pConsumedEpisodes) {
                if (!jsId.is_string() || jsId.get<std::string>().empty()) {
                    bListsValid = false;
                    continue;
                }
                usage.m_setConsumedEpisodeIds.insert(jsId.get<std::string>());
                jsListOut["consumed_episode_ids"].push_back(jsId);
            }
            for (const Json &jsId : *pConsumedSources) {
                if (!jsId.is_string() || !isSha256(jsId.get<std::string>())) {
                    bListsValid = false;
                    usage.m_vecGaps.push_back(
                        "actual_use_consumed_source_group_not_canonical");
                    continue;
                }
                usage.m_setConsumedSourceGroupIds.insert(jsId.get<std::string>());
                jsListOut["consumed_source_group_ids"].push_back(jsId);
            }
            const Json *pSnapshotContains =
                findArrayField(jsRecords, "snapshot_contains_episode_ids");
            if (pSnapshotContains != nullptr) {
                for (const Json &jsId : *pSnapshotContains) {
                    if (jsId.is_string() && !jsId.get<std::string>().empty()) {
                        usage.m_setSnapshotContainsEpisodeIds.insert(jsId.get<std::string>());
                    }
                }
            }
            jsLists.push_back(std::move(jsListOut));
        }
    }
    // 每个参考/父检查点都必须有且仅有一条独立固定的运行时消费记录。
    if (setCoveredCheckpoints != setExpectedCheckpoints) {
        bListsValid = false;
        usage.m_vecGaps.push_back("actual_use_checkpoint_coverage_incomplete");
    }
    usage.m_bComplete = checkpoint.m_bValid && referenceModel.m_bValid &&
                        checkpoint.m_strComparisonDigest == referenceModel.m_strComparisonDigest &&
                        bChainValid && bListsValid;
    usage.m_strStatus = usage.m_bComplete ? "complete" : "incomplete";
    Json jsCheckpoints = Json::array();
    if (checkpoint.m_bValid) {
        jsCheckpoints.push_back(
            {{"checkpoint_ref", checkpoint.m_jsNormalized},
             {"role", "reference"},
             {"parent_comparison_digest",
              pCheckpoint != nullptr
                  ? pCheckpoint->value("parent_comparison_digest", Json(nullptr))
                  : Json(nullptr)}});
    }
    for (std::size_t nIndex = 0; nIndex < vecChainRefs.size(); ++nIndex) {
        jsCheckpoints.push_back({{"checkpoint_ref", vecChainRefs[nIndex]},
                                 {"role", "parent"},
                                 {"position", nIndex}});
    }
    usage.m_jsNormalized = {
        {"status", usage.m_strStatus},
        {"reference_checkpoint_ref",
         checkpoint.m_bValid ? checkpoint.m_jsNormalized : Json(nullptr)},
        {"parent_chain", vecChainRefs},
        {"checkpoints", std::move(jsCheckpoints)},
        {"runtime_lists", std::move(jsLists)},
        {"consumed_episode_ids", Json::array()},
        {"consumed_source_group_ids", Json::array()},
        {"snapshot_contains_episode_ids", Json::array()},
        {"snapshot_only_not_used", true},
        {"gaps", usage.m_vecGaps}};
    for (const std::string &strId : usage.m_setConsumedEpisodeIds) {
        usage.m_jsNormalized["consumed_episode_ids"].push_back(strId);
    }
    for (const std::string &strId : usage.m_setConsumedSourceGroupIds) {
        usage.m_jsNormalized["consumed_source_group_ids"].push_back(strId);
    }
    for (const std::string &strId : usage.m_setSnapshotContainsEpisodeIds) {
        usage.m_jsNormalized["snapshot_contains_episode_ids"].push_back(strId);
    }
    return usage;
}

// 保护三元组必须完整、规范且不重复；重复/缺失/非法都 fail closed。
bool collectCanonicalTuples(const Json &jsArray, const std::string &strContext,
                            std::set<ProtectedTriple> &setOut,
                            std::vector<std::string> &vecGaps) {
    if (!jsArray.is_array() || jsArray.empty() ||
        jsArray.size() > kActiveLearningEvidenceMaxProtectedMembers) {
        vecGaps.push_back(strContext + "_missing");
        return false;
    }
    bool bOk = true;
    for (const Json &jsMember : jsArray) {
        if (!jsMember.is_object()) {
            vecGaps.push_back(strContext + "_invalid");
            bOk = false;
            continue;
        }
        ProtectedTriple triple{stringOf(jsMember, "episode_id"),
                               stringOf(jsMember, "collection_batch_id"),
                               stringOf(jsMember, "source_group_id")};
        if (triple.m_strEpisodeId.empty() || triple.m_strCollectionBatchId.empty() ||
            !isSha256(triple.m_strSourceGroupId)) {
            vecGaps.push_back(strContext + "_not_canonical");
            bOk = false;
            continue;
        }
        if (!setOut.insert(triple).second) {
            vecGaps.push_back(strContext + "_duplicate");
            bOk = false;
        }
    }
    return bOk;
}

IsolationResolution resolveIsolation(EvidenceReadSource &source, const FixedRef &refTop,
                                      const Json &jsInventory,
                                      const std::vector<Json> &vecSelectionEpisodes,
                                      GuardRefs &guardRefs) {
    IsolationResolution isolation;
    const Json *pIsolationRef = findObjectField(jsInventory, "isolation_ref");
    if (pIsolationRef == nullptr) {
        isolation.m_vecGaps.push_back("isolation_ref_missing");
        isolation.m_jsNormalized = {{"status", "missing"}, {"gaps", isolation.m_vecGaps}};
        return isolation;
    }
    FixedRef refIsolation;
    std::string strReason;
    if (!parseNestedRef(*pIsolationRef, refTop, refIsolation, strReason)) {
        isolation.m_vecGaps.push_back("isolation_ref_" + strReason);
        isolation.m_jsNormalized = {{"status", "invalid"}, {"gaps", isolation.m_vecGaps}};
        return isolation;
    }
    std::string strBytes;
    Json jsArtifact;
    std::string strCode;
    std::string strMessage;
    EvidenceReadStatus eStatus = EvidenceReadStatus::kOk;
    if (!source.readArtifact(refToJson(refIsolation), strBytes, jsArtifact, strCode,
                             strMessage, eStatus)) {
        isolation.m_vecGaps.push_back("isolation_unavailable");
        isolation.m_jsNormalized = {{"status", "unavailable"}, {"gaps", isolation.m_vecGaps}};
        return isolation;
    }
    addGuardPackage(guardRefs, refIsolation);
    addGuardObjectFromArtifact(guardRefs, jsArtifact);
    Json jsIsolation;
    try {
        jsIsolation = parseBounded(strBytes);
    } catch (const EvidenceError &) {
        isolation.m_vecGaps.push_back("isolation_invalid_json");
        isolation.m_jsNormalized = {{"status", "invalid"}, {"gaps", isolation.m_vecGaps}};
        return isolation;
    }
    if (jsIsolation.value("schema_version", 0) != 1) {
        isolation.m_vecGaps.push_back("isolation_schema_unsupported");
        isolation.m_jsNormalized = {{"status", "invalid"}, {"gaps", isolation.m_vecGaps}};
        return isolation;
    }
    bool bComplete = true;
    const Json *pScope = findObjectField(jsIsolation, "scope");
    if (pScope == nullptr || stringOf(*pScope, "kind") != "external_evaluation_scope_v1") {
        bComplete = false;
        isolation.m_vecGaps.push_back("isolation_scope_not_external_signed_off");
    }
    const Json *pTopAliases = findArrayField(jsIsolation, "unresolved_source_aliases");
    if (pTopAliases != nullptr && !pTopAliases->empty()) {
        bComplete = false;
        isolation.m_vecGaps.push_back("isolation_unresolved_source_aliases");
    }
    const Json *pDatasets = pScope != nullptr ? findArrayField(*pScope, "datasets") : nullptr;
    if (pDatasets == nullptr || pDatasets->empty() ||
        pDatasets->size() > kActiveLearningEvidenceMaxProtectedMembers) {
        bComplete = false;
        isolation.m_vecGaps.push_back("isolation_datasets_missing");
    }
    Json jsDatasets = Json::array();
    std::map<std::string, ProtectedTriple> mapProtectedByEpisode;
    if (pDatasets != nullptr) {
        for (const Json &jsDataset : *pDatasets) {
            if (!jsDataset.is_object() || !hasBoundedString(jsDataset, "dataset_id") ||
                !hasBoundedString(jsDataset, "signed_off_by") ||
                !hasBoundedString(jsDataset, "signed_off_at")) {
                bComplete = false;
                isolation.m_vecGaps.push_back("isolation_dataset_not_signed_off");
                continue;
            }
            const Json *pDatasetRef = findObjectField(jsDataset, "dataset_ref");
            FixedRef refDataset;
            std::string strDatasetReason;
            if (pDatasetRef == nullptr ||
                !parseNestedRef(*pDatasetRef, refTop, refDataset, strDatasetReason)) {
                bComplete = false;
                isolation.m_vecGaps.push_back("isolation_dataset_ref_missing");
                continue;
            }
            std::string strDatasetBytes;
            Json jsDatasetArtifact;
            std::string strDatasetCode;
            std::string strDatasetMessage;
            EvidenceReadStatus eDatasetStatus = EvidenceReadStatus::kOk;
            if (!source.readArtifact(refToJson(refDataset), strDatasetBytes, jsDatasetArtifact,
                                     strDatasetCode, strDatasetMessage, eDatasetStatus) ||
                strDatasetBytes.empty()) {
                bComplete = false;
                isolation.m_vecGaps.push_back("isolation_dataset_unreadable");
                continue;
            }
            addGuardPackage(guardRefs, refDataset);
            addGuardObjectFromArtifact(guardRefs, jsDatasetArtifact);
            const Json *pDatasetAliases =
                findArrayField(jsDataset, "unresolved_source_aliases");
            if (pDatasetAliases != nullptr && !pDatasetAliases->empty()) {
                bComplete = false;
                isolation.m_vecGaps.push_back("isolation_dataset_unresolved_aliases");
            }
            // 固定 dataset_ref 的正文是权威成员表；签核摘要只能是同一集合，不能是子集。
            Json jsDatasetDoc;
            try {
                jsDatasetDoc = parseBounded(strDatasetBytes);
            } catch (const EvidenceError &) {
                bComplete = false;
                isolation.m_vecGaps.push_back("isolation_dataset_doc_invalid");
                continue;
            }
            if (jsDatasetDoc.value("schema_version", 0) != 1) {
                bComplete = false;
                isolation.m_vecGaps.push_back("isolation_dataset_doc_schema_unsupported");
                continue;
            }
            const Json *pDocMembers = findArrayField(jsDatasetDoc, "protected_episodes");
            std::set<ProtectedTriple> setDocTuples;
            if (pDocMembers == nullptr ||
                !collectCanonicalTuples(*pDocMembers, "isolation_dataset_doc_members",
                                        setDocTuples, isolation.m_vecGaps)) {
                bComplete = false;
                continue;
            }
            const Json *pSummaryMembers = findArrayField(jsDataset, "protected_episodes");
            const bool bHasSummary = pSummaryMembers != nullptr;
            std::set<ProtectedTriple> setSummaryTuples;
            if (bHasSummary) {
                if (!collectCanonicalTuples(*pSummaryMembers,
                                            "isolation_membership_summary",
                                            setSummaryTuples, isolation.m_vecGaps)) {
                    bComplete = false;
                    continue;
                }
                if (setSummaryTuples != setDocTuples) {
                    bComplete = false;
                    isolation.m_vecGaps.push_back("isolation_membership_summary_mismatch");
                    continue;
                }
            }
            bool bMembersComplete = true;
            for (const ProtectedTriple &triple : setDocTuples) {
                const auto [iterExisting, bInserted] =
                    mapProtectedByEpisode.emplace(triple.m_strEpisodeId, triple);
                if (!bInserted) {
                    if (!(iterExisting->second.m_strCollectionBatchId ==
                              triple.m_strCollectionBatchId &&
                          iterExisting->second.m_strSourceGroupId ==
                              triple.m_strSourceGroupId)) {
                        isolation.m_vecGaps.push_back(
                            "isolation_protected_identity_conflict");
                    } else {
                        isolation.m_vecGaps.push_back(
                            "isolation_protected_member_duplicate");
                    }
                    bMembersComplete = false;
                    continue;
                }
                if (!isolation.m_setProtected.insert(triple).second) {
                    isolation.m_vecGaps.push_back("isolation_protected_member_duplicate");
                    bMembersComplete = false;
                }
            }
            if (!bMembersComplete) {
                bComplete = false;
            }
            jsDatasets.push_back(
                {{"dataset_id", stringOf(jsDataset, "dataset_id")},
                 {"signed_off_by", stringOf(jsDataset, "signed_off_by")},
                 {"signed_off_at", stringOf(jsDataset, "signed_off_at")},
                 {"dataset_ref",
                  {{"package_id", refDataset.m_strPackageId},
                   {"version", refDataset.m_u64Version},
                   {"manifest_digest", refDataset.m_strManifestDigest},
                   {"path", refDataset.m_strPath},
                   {"sha256", refDataset.m_strSha256}}},
                 {"protected_count", setDocTuples.size()},
                 {"membership_source", bHasSummary ? "signed_off_summary_exact"
                                                   : "pinned_dataset_doc"}});
        }
    }

    Json jsPlatform = Json::array();
    for (const Json &jsEpisode : vecSelectionEpisodes) {
        const std::string strEpisodeId = stringOf(jsEpisode, "episode_id");
        const std::string strBatchId = stringOf(jsEpisode, "collection_batch_id");
        const std::string strSourceId = stringOf(jsEpisode, "source_group_id");
        const auto iterProtected = mapProtectedByEpisode.find(strEpisodeId);
        if (iterProtected != mapProtectedByEpisode.end() &&
            (iterProtected->second.m_strCollectionBatchId != strBatchId ||
             iterProtected->second.m_strSourceGroupId != strSourceId)) {
            bComplete = false;
            isolation.m_vecGaps.push_back("isolation_protected_identity_conflict");
        }
        for (const auto &pairSplit :
             {std::pair<std::string, std::string>{"batch", strBatchId},
              std::pair<std::string, std::string>{"source", strSourceId}}) {
            Json jsSplit;
            bool bPresent = false;
            std::string strSplitError;
            const bool bRead = source.readSplit(pairSplit.first, pairSplit.second, jsSplit,
                                                bPresent, strSplitError);
            if (!bRead) {
                bComplete = false;
                isolation.m_vecGaps.push_back("split_unreadable");
                continue;
            }
            if (!bPresent) {
                continue;
            }
            const std::string strSplit = stringOf(jsSplit, "split");
            if (strSplit == "val" || strSplit == "test") {
                const ProtectedTriple triple{strEpisodeId, strBatchId, strSourceId};
                isolation.m_setProtected.insert(triple);
                mapProtectedByEpisode.emplace(strEpisodeId, triple);
                jsPlatform.push_back({{"kind", pairSplit.first},
                                      {"key", pairSplit.second},
                                      {"split", strSplit},
                                      {"protected_episode_id", strEpisodeId}});
            } else if (strSplit != "train") {
                bComplete = false;
                isolation.m_vecGaps.push_back("split_value_unknown");
            }
        }
    }

    isolation.m_bComplete = bComplete;
    isolation.m_strStatus = bComplete ? "complete" : "incomplete";
    Json jsProtected = Json::array();
    for (const ProtectedTriple &triple : isolation.m_setProtected) {
        jsProtected.push_back({{"episode_id", triple.m_strEpisodeId},
                               {"collection_batch_id", triple.m_strCollectionBatchId},
                               {"source_group_id", triple.m_strSourceGroupId}});
    }
    isolation.m_jsNormalized = {{"status", isolation.m_strStatus},
                                {"datasets", std::move(jsDatasets)},
                                {"protected_episodes", std::move(jsProtected)},
                                {"platform_split_protections", std::move(jsPlatform)},
                                {"gaps", isolation.m_vecGaps}};
    return isolation;
}

// 库存 scope 必须显式枚举，且 episode_count 与实际条数一致；不采信裸完整布尔。
bool validateInventoryScope(const Json &jsScope, const Json &jsEpisodes,
                            std::vector<std::string> &vecGaps,
                            std::set<std::string> &setBatches,
                            std::set<std::string> &setSources, bool &bAliasesResolved) {
    if (!jsScope.is_object() || stringOf(jsScope, "kind") != "explicit_episode_scope_v1") {
        vecGaps.push_back("inventory_scope_kind_invalid");
        return false;
    }
    const Json *pBatches = findArrayField(jsScope, "collection_batches");
    const Json *pSources = findArrayField(jsScope, "source_groups");
    if (pBatches == nullptr || pSources == nullptr || pBatches->empty() || pSources->empty()) {
        vecGaps.push_back("inventory_scope_not_explicit");
        return false;
    }
    bool bOk = true;
    for (const Json &jsBatch : *pBatches) {
        if (!jsBatch.is_string() || jsBatch.get<std::string>().empty() ||
            jsBatch.get<std::string>().size() > kActiveLearningEvidenceMaxStringBytes) {
            bOk = false;
            continue;
        }
        setBatches.insert(jsBatch.get<std::string>());
    }
    for (const Json &jsSource : *pSources) {
        if (!jsSource.is_string() || jsSource.get<std::string>().empty() ||
            jsSource.get<std::string>().size() > kActiveLearningEvidenceMaxStringBytes) {
            bOk = false;
            continue;
        }
        setSources.insert(jsSource.get<std::string>());
    }
    const Json *pAliases = findArrayField(jsScope, "unresolved_source_aliases");
    bAliasesResolved = pAliases == nullptr || pAliases->empty();
    if (!bAliasesResolved) {
        vecGaps.push_back("inventory_scope_unresolved_aliases");
    }
    if (!jsScope.contains("episode_count") || !isUint(jsScope["episode_count"]) ||
        asUint(jsScope["episode_count"]) != static_cast<std::uint64_t>(jsEpisodes.size())) {
        bOk = false;
        vecGaps.push_back("inventory_scope_episode_count_mismatch");
    }
    return bOk && bAliasesResolved;
}

PreparedEvidence prepareInventory(const std::string &strProject, const FixedRef &refTop,
                                  const Json &jsInventory, const Json &jsTopArtifact,
                                  EvidenceReadSource &source) {
    if (jsInventory.value("schema_version", 0) != 1) {
        failEvidence(422, "inventory_schema_unsupported", "库存文件必须是 schema_version=1");
    }
    if (!hasBoundedString(jsInventory, "inventory_id") ||
        !hasBoundedString(jsInventory, "observed_at")) {
        failEvidence(422, "inventory_identity_missing", "库存缺少 inventory_id/observed_at");
    }
    const Json *pScope = findObjectField(jsInventory, "scope");
    const Json *pEpisodes = findArrayField(jsInventory, "episodes");
    if (pScope == nullptr || pEpisodes == nullptr || pEpisodes->empty() ||
        pEpisodes->size() > kActiveLearningEvidenceMaxEpisodes) {
        failEvidence(422, "inventory_episodes_invalid", "库存 episode 列表缺失或超过上限");
    }

    const Json *pModelRef = findObjectField(jsInventory, "reference_model_ref");
    const ModelIdentity referenceModel =
        pModelRef != nullptr ? normalizeModelRef(*pModelRef) : ModelIdentity{};
    if (!referenceModel.m_bValid) {
        failEvidence(422, "reference_model_invalid", "库存参考模型身份不完整");
    }
    const Json *pContextRef = findObjectField(jsInventory, "context_mapping_ref");
    FixedRef refContext;
    std::string strRefReason;
    if (pContextRef == nullptr || !parseNestedRef(*pContextRef, refTop, refContext, strRefReason)) {
        failEvidence(422, "context_mapping_ref_invalid", "库存缺少固定任务/场景映射引用");
    }
    // 映射引用必须是可读的固定字节，不能只写路径。
    std::string strContextBytes;
    Json jsContextArtifact;
    std::string strContextCode;
    std::string strContextMessage;
    EvidenceReadStatus eContextStatus = EvidenceReadStatus::kOk;
    if (!source.readArtifact(refToJson(refContext), strContextBytes, jsContextArtifact,
                             strContextCode, strContextMessage, eContextStatus)) {
        failEvidence(static_cast<int>(eContextStatus) == 200
                         ? 422
                         : static_cast<int>(eContextStatus),
                     strContextCode.empty() ? "context_mapping_unavailable" : strContextCode,
                     strContextMessage.empty() ? "任务/场景映射引用不可读" : strContextMessage);
    }

    std::vector<std::string> vecGaps;
    std::set<std::string> setScopeBatches;
    std::set<std::string> setScopeSources;
    bool bAliasesResolved = false;
    const bool bScopeOk = validateInventoryScope(*pScope, *pEpisodes, vecGaps, setScopeBatches,
                                                 setScopeSources, bAliasesResolved);

    GuardRefs guardRefs;
    addGuardPackage(guardRefs, refTop);
    addGuardObjectFromArtifact(guardRefs, jsTopArtifact);
    addGuardPackage(guardRefs, refContext);
    addGuardObjectFromArtifact(guardRefs, jsContextArtifact);

    Json jsRecords = Json::array();
    Json jsSelectionEpisodes = Json::array();
    bool bAllIdentitiesResolved = true;
    bool bAllInScope = true;
    for (const Json &jsEpisode : *pEpisodes) {
        if (!jsEpisode.is_object()) {
            bAllIdentitiesResolved = false;
            vecGaps.push_back("inventory_episode_not_object");
            continue;
        }
        EpisodeResolution resolved =
            resolveInventoryEpisode(source, refTop, jsEpisode, guardRefs);
        if (!resolved.m_bIdentityResolved) {
            bAllIdentitiesResolved = false;
        }
        const std::string strBatch = stringOf(jsEpisode, "collection_batch_id");
        const std::string strSource = stringOf(jsEpisode, "source_group_id");
        if (!setScopeBatches.contains(strBatch) || !setScopeSources.contains(strSource)) {
            bAllInScope = false;
            resolved.m_vecGaps.push_back("episode_outside_declared_scope");
            resolved.m_jsRecord["gaps"] = resolved.m_vecGaps;
        }
        if (resolved.m_bSelectionReady) {
            jsSelectionEpisodes.push_back(resolved.m_jsSelection);
        }
        jsRecords.push_back(std::move(resolved.m_jsRecord));
    }

    UsageResolution usage = resolveUsage(source, refTop, referenceModel, jsInventory, guardRefs);
    std::vector<Json> vecSelectionEpisodes;
    vecSelectionEpisodes.reserve(jsSelectionEpisodes.size());
    for (const Json &jsEpisode : jsSelectionEpisodes) {
        vecSelectionEpisodes.push_back(jsEpisode);
    }
    IsolationResolution isolation =
        resolveIsolation(source, refTop, jsInventory, vecSelectionEpisodes, guardRefs);

    const bool bInventoryComplete =
        bScopeOk && bAllIdentitiesResolved && bAllInScope && bAliasesResolved;
    std::vector<std::string> vecInventoryGaps = vecGaps;
    vecInventoryGaps.insert(vecInventoryGaps.end(), usage.m_vecGaps.begin(),
                            usage.m_vecGaps.end());
    vecInventoryGaps.insert(vecInventoryGaps.end(), isolation.m_vecGaps.begin(),
                            isolation.m_vecGaps.end());

    Json jsSelection = {
        {"episodes", std::move(jsSelectionEpisodes)},
        {"protected_episodes", isolation.m_jsNormalized.value("protected_episodes", Json::array())},
        {"consumed_episode_ids", usage.m_jsNormalized.value("consumed_episode_ids", Json::array())},
        {"consumed_source_group_ids",
         usage.m_jsNormalized.value("consumed_source_group_ids", Json::array())},
        {"inventory_complete", bInventoryComplete},
        {"isolation_complete", isolation.m_bComplete},
        {"usage_complete", usage.m_bComplete},
        {"inventory_gaps", vecGaps},
        {"usage_gaps", usage.m_vecGaps},
        {"isolation_gaps", isolation.m_vecGaps}};

    const std::string strSelectionDigest = sha256Hex(canonicalJson(jsSelection));
    Json jsWatermark = {
        {"inventory_id", stringOf(jsInventory, "inventory_id")},
        {"observed_at", stringOf(jsInventory, "observed_at")},
        {"artifact_sha256", refTop.m_strSha256},
        {"selection_input_sha256", strSelectionDigest},
        {"usage_ref_sha256", usage.m_jsNormalized.value("status", std::string()) == "missing"
                                 ? std::string()
                                 : stringOf(jsInventory.value("actual_use_ref", Json::object()),
                                            "sha256")},
        {"isolation_ref_sha256",
         isolation.m_jsNormalized.value("status", std::string()) == "missing"
             ? std::string()
             : stringOf(jsInventory.value("isolation_ref", Json::object()), "sha256")}};

    Json jsRecord = {
        {"schema_version", 1},
        {"kind", "inventory"},
        {"artifact", normalizedRef(refTop, Json::object())},
        {"inventory_id", stringOf(jsInventory, "inventory_id")},
        {"observed_at", stringOf(jsInventory, "observed_at")},
        {"scope", *pScope},
        {"reference_model_ref", referenceModel.m_jsNormalized},
        // Compare the immutable identity, not read-result annotations such as role/readability.
        {"context_mapping_ref", refToJson(refContext)},
        {"selection_input", std::move(jsSelection)},
        {"watermark", std::move(jsWatermark)},
        {"episodes", std::move(jsRecords)},
        {"usage", usage.m_jsNormalized},
        {"isolation", isolation.m_jsNormalized},
        {"gaps", vecInventoryGaps},
        {"plannable", bInventoryComplete && isolation.m_bComplete},
        {"plannable_reasons",
         bInventoryComplete && isolation.m_bComplete ? Json::array()
                                                     : Json{{"inventory_or_isolation_incomplete"}}},
        {"verification", {{"status", "unverified"},
                          {"byte_validation", "passed"},
                          {"inventory_scan_complete", bInventoryComplete}}}};

    PreparedEvidence prepared;
    prepared.m_bOk = true;
    prepared.m_nStatus = 200;
    prepared.m_jsRecord = std::move(jsRecord);
    prepared.m_jsGuards = buildGuards(strProject, guardRefs, source);
    return prepared;
}

// ---- record ----

// 结果 episode 证据只有在声明完整库存单 episode 形状时才进入严格复核；否则保持未核验。
bool looksLikeInventoryEpisode(const Json &jsEpisode) {
    if (!jsEpisode.is_object()) {
        return false;
    }
    for (const char *szField : {"episode_id", "task_id", "scene_id", "collection_batch_id",
                                "source_group_id"}) {
        if (!hasBoundedString(jsEpisode, szField)) {
            return false;
        }
    }
    return findObjectField(jsEpisode, "original") != nullptr &&
           findObjectField(jsEpisode, "derived") != nullptr &&
           findObjectField(jsEpisode, "provenance_ref") != nullptr;
}

// 严格复核模式：读取并钉住实际 PUBLISHED 版本摘要；声明的 manifest_digest 若存在
// 必须与记录一致，未声明时采用实际摘要。失败只登记 gap，由调用方按 unknown 处理。
bool pinObservedPublishedVersion(EvidenceReadSource &source, FixedRef &ref,
                                 GuardRefs &guardRefs,
                                 std::vector<std::string> &vecGaps,
                                 const std::string &strGapPrefix) {
    Json jsVersion;
    std::string strError;
    if (!source.readVersion(ref.m_strPackageId, ref.m_u64Version, jsVersion, strError)) {
        vecGaps.push_back(strGapPrefix + "_unavailable");
        return false;
    }
    if (!jsVersion.is_object() ||
        stringOf(jsVersion, "package_id") != ref.m_strPackageId ||
        jsVersion.value("version", std::uint64_t{0}) != ref.m_u64Version ||
        stringOf(jsVersion, "state") != "PUBLISHED") {
        vecGaps.push_back(strGapPrefix + "_not_published");
        return false;
    }
    const std::string strActualDigest = stringOf(jsVersion, "manifest_digest");
    if (!isSha256(strActualDigest)) {
        vecGaps.push_back(strGapPrefix + "_manifest_missing");
        return false;
    }
    if (!ref.m_strManifestDigest.empty() &&
        ref.m_strManifestDigest != strActualDigest) {
        vecGaps.push_back(strGapPrefix + "_digest_mismatch");
        return false;
    }
    ref.m_strManifestDigest = strActualDigest;
    addGuardPackage(guardRefs, ref);
    return true;
}

bool qualityStateIsKnown(const std::string &strState) {
    static const std::set<std::string> s_setStates = {
        "QC_QUEUED", "QC_RUNNING", "QC_FAILED", "AWAITING_REVIEW",
        "NEEDS_CONFIRMATION", "APPROVED", "RETURNED", "QUARANTINED"};
    return s_setStates.contains(strState);
}

// 只有服务端权威终止状态才产生 definite invalid；排队/运行/待审核/返工等中间态保持
// unknown。外部正文里的撤销声明不参与该判定。
bool qualityStateExplicitlyDisqualifies(const std::string &strState) {
    // `NEEDS_CONFIRMATION`, `RETURNED` and `QC_FAILED` can be retried/reworked; they show
    // pending eligibility rather than an authoritative invalidation. `QUARANTINED` is the
    // terminal server adjudication (e.g. REJECT_DATA) used for the definitive invalid verdict.
    return strState == "QUARANTINED";
}

PreparedEvidence prepareRecord(const std::string &strProject, const FixedRef &refTop,
                               const Json &jsRecordIn, const Json &jsTopArtifact,
                               EvidenceReadSource &source, bool bRecollectionRecheck = false) {
    if (jsRecordIn.value("schema_version", 0) != 1) {
        failEvidence(422, "record_schema_unsupported", "记录文件必须是 schema_version=1");
    }
    if (!hasBoundedString(jsRecordIn, "result_id") ||
        !hasBoundedString(jsRecordIn, "plan_id") ||
        !hasBoundedString(jsRecordIn, "produced_by") ||
        !hasBoundedString(jsRecordIn, "producer_version") ||
        !hasBoundedString(jsRecordIn, "produced_at")) {
        failEvidence(422, "record_identity_missing", "记录缺少稳定身份或生产信息");
    }
    if (!jsRecordIn.contains("revision") || !isUint(jsRecordIn["revision"]) ||
        asUint(jsRecordIn["revision"]) == 0 || !jsRecordIn.contains("plan_revision") ||
        !isUint(jsRecordIn["plan_revision"]) || asUint(jsRecordIn["plan_revision"]) == 0) {
        failEvidence(422, "record_revision_invalid", "记录 revision/plan_revision 必须是正整数");
    }
    const Json *pEpisodes = findArrayField(jsRecordIn, "episodes");
    if (pEpisodes == nullptr || pEpisodes->empty() ||
        pEpisodes->size() > kActiveLearningEvidenceMaxEpisodes) {
        failEvidence(422, "record_episodes_invalid", "记录 episode 列表缺失或超过上限");
    }
    const Json *pTaskRef = findObjectField(jsRecordIn, "collection_task_ref");
    if (pTaskRef == nullptr || !hasBoundedString(*pTaskRef, "collection_task_id") ||
        !pTaskRef->contains("revision") || !isUint((*pTaskRef)["revision"]) ||
        asUint((*pTaskRef)["revision"]) == 0 ||
        !isSha256(stringOf(*pTaskRef, "sha256"))) {
        failEvidence(422, "record_collection_task_ref_invalid",
                     "记录缺少固定采集任务引用");
    }
    for (const char *szArrayField : {"execution_order_refs", "subsequent_feedback_refs"}) {
        const Json *pArray = findArrayField(jsRecordIn, szArrayField);
        if (pArray == nullptr || pArray->size() > kActiveLearningEvidenceMaxRefsPerField) {
            failEvidence(422, "record_refs_invalid", "记录固定引用数组缺失或超过上限");
        }
        for (const Json &jsRef : *pArray) {
            if (!jsRef.is_object() || !isSha256(stringOf(jsRef, "sha256"))) {
                failEvidence(422, "record_refs_invalid", "记录固定引用缺少摘要");
            }
        }
    }
    GuardRefs guardRefs;
    guardRefs.m_bStrictFixedPins = bRecollectionRecheck;
    addGuardPackage(guardRefs, refTop);
    addGuardObjectFromArtifact(guardRefs, jsTopArtifact);
    std::string strRefReason;
    std::uint64_t u64RecheckValid = 0;
    std::uint64_t u64RecheckInvalid = 0;
    std::uint64_t u64RecheckUnknown = 0;

    Json jsEpisodes = Json::array();
    Json jsQualifiedEvidence = nullptr;
    Json jsCounts = Json::object();
    std::uint64_t u64Attempts = 0;
    std::uint64_t u64Saved = 0;
    std::uint64_t u64Success = 0;
    std::uint64_t u64Failure = 0;
    std::uint64_t u64Ambiguous = 0;
    std::uint64_t u64DeclaredQualified = 0;
    for (const Json &jsEpisode : *pEpisodes) {
        if (!jsEpisode.is_object() || !hasBoundedString(jsEpisode, "episode_id")) {
            failEvidence(422, "record_episode_invalid", "记录 episode 缺少稳定 ID");
        }
        const std::string strDeclaredEvidenceStatus =
            stringOf(jsEpisode, "current_evidence_status");
        const Json *pEvidenceRef = findObjectField(jsEpisode, "episode_evidence_ref");
        FixedRef refEvidence;
        if (pEvidenceRef == nullptr ||
            !parseNestedRef(*pEvidenceRef, refTop, refEvidence, strRefReason)) {
            failEvidence(422, "record_episode_evidence_invalid",
                         "记录 episode 缺少固定证据引用");
        }
        const std::string strRecording = stringOf(jsEpisode, "recording_status");
        const std::string strOutcome = stringOf(jsEpisode, "operator_outcome");
        const std::string strQualification = stringOf(jsEpisode, "qualification");
        ++u64Attempts;
        if (strRecording == "saved") {
            ++u64Saved;
        }
        if (strOutcome == "success") {
            ++u64Success;
        } else if (strOutcome == "failure") {
            ++u64Failure;
        } else if (strOutcome == "ambiguous") {
            ++u64Ambiguous;
        }
        if (strQualification == "qualified") {
            ++u64DeclaredQualified;
        }
        Json jsAdmission = {{"eligible", false},
                            {"reasons", Json::array({"derived_ref_missing"})}};
        bool bRecheckReportedDerivedResolved = true;
        if (const Json *pDerivedRef = findObjectField(jsEpisode, "derived_ref");
            pDerivedRef != nullptr) {
            FixedRef refDerived;
            if (parseNestedRef(*pDerivedRef, refTop, refDerived, strRefReason)) {
                bool bDerivedPinned = true;
                if (bRecollectionRecheck) {
                    std::vector<std::string> vecDerivedPinGaps;
                    bDerivedPinned = pinObservedPublishedVersion(
                        source, refDerived, guardRefs, vecDerivedPinGaps,
                        "record_recheck_derived");
                    bRecheckReportedDerivedResolved = bDerivedPinned;
                } else {
                    addGuardPackage(guardRefs, refDerived);
                }
                if (bDerivedPinned && pDerivedRef->contains("episode_index") &&
                    isUint((*pDerivedRef)["episode_index"])) {
                    const std::uint64_t u64EpisodeIndex = asUint((*pDerivedRef)["episode_index"]);
                    Json jsFlow;
                    bool bPresent = false;
                    std::string strFlowError;
                    const bool bFlowRead =
                        source.readQualityFlow(refDerived.m_strPackageId, u64EpisodeIndex,
                                               jsFlow, bPresent, strFlowError);
                    const bool bSnapshotAgree = recordQualitySnapshot(
                        guardRefs, refDerived.m_strPackageId, u64EpisodeIndex, bFlowRead,
                        bPresent, jsFlow);
                    if (bFlowRead && bPresent && bSnapshotAgree) {
                        jsAdmission = workflow::admission(jsFlow);
                    } else {
                        Json jsReasons = Json::array();
                        if (!bSnapshotAgree) {
                            jsReasons.push_back("quality_flow_read_conflict");
                        } else if (!bFlowRead) {
                            jsReasons.push_back("quality_flow_unreadable");
                        } else {
                            jsReasons.push_back("quality_flow_absent");
                        }
                        jsAdmission = {{"eligible", false}, {"reasons", jsReasons}};
                    }
                }
            } else if (bRecollectionRecheck) {
                bRecheckReportedDerivedResolved = false;
            }
        }
        // 固定 episode 证据必须实际读取并核对租户/摘要；读取失败保持 pending/unavailable，
        // 不得输出 passed 或 current_readable=true。
        Json jsEvidenceRef;
        std::string strEvidenceBytes;
        Json jsEvidenceArtifact;
        std::string strEvidenceCode;
        std::string strEvidenceMessage;
        EvidenceReadStatus eEvidenceStatus = EvidenceReadStatus::kOk;
        if (source.readArtifact(refToJson(refEvidence), strEvidenceBytes, jsEvidenceArtifact,
                                strEvidenceCode, strEvidenceMessage, eEvidenceStatus)) {
            addGuardPackage(guardRefs, refEvidence);
            addGuardObjectFromArtifact(guardRefs, jsEvidenceArtifact);
            jsEvidenceRef = normalizedRef(refEvidence, jsEvidenceArtifact);
            jsEvidenceRef["resolution"] = "bytes_verified";
        } else {
            jsEvidenceRef = refToJson(refEvidence);
            jsEvidenceRef["resolution"] = "pending_or_unavailable";
            jsEvidenceRef["byte_validation"] = "not_performed";
            jsEvidenceRef["current_readable"] = false;
            if (!strEvidenceCode.empty()) {
                jsEvidenceRef["read_error"] = strEvidenceCode;
            }
        }
        Json jsVerifiedQualified = nullptr;
        Json jsVerifyReasons = Json::array();
        bool bRecheckAncestryVerified = false;
        bool bRecheckFlowPresent = false;
        bool bRecheckFlowConflict = false;
        bool bRecheckFlowUnreadable = false;
        bool bRecheckFlowAnnotationMatches = false;
        Json jsRecheckFlow = Json::object();
        Json jsVerifiedRevocationIdentity = nullptr;
        if (strRecording != "saved" || strOutcome != "success") {
            jsVerifyReasons.push_back("record_not_saved_success");
        }
        const bool bEvidenceReadable =
            jsEvidenceRef.value("resolution", std::string()) == "bytes_verified";
        if (bEvidenceReadable) {
            Json jsEvidenceDoc;
            bool bEvidenceParsed = false;
            try {
                jsEvidenceDoc = parseBounded(strEvidenceBytes);
                bEvidenceParsed = true;
            } catch (const EvidenceError &) {
                bEvidenceParsed = false;
            }
            if (!bEvidenceParsed) {
                jsVerifyReasons.push_back("evidence_json_invalid");
            } else if (!looksLikeInventoryEpisode(jsEvidenceDoc)) {
                jsVerifyReasons.push_back("evidence_not_normalized_inventory_episode");
            } else {
                try {
                    EpisodeResolution verified = resolveInventoryEpisode(
                        source, refEvidence, jsEvidenceDoc, guardRefs);
                    // 只使用已核验归一化身份，不采信记录正文或证据自填字段。
                    const std::string strVerifiedEpisode =
                        stringOf(verified.m_jsSelection, "episode_id");
                    const std::string strVerifiedTask =
                        stringOf(verified.m_jsSelection, "task_id");
                    const std::string strVerifiedScene =
                        stringOf(verified.m_jsSelection, "scene_id");
                    const std::string strVerifiedBatch =
                        stringOf(verified.m_jsSelection, "collection_batch_id");
                    const std::string strVerifiedSource =
                        stringOf(verified.m_jsSelection, "source_group_id");
                    bRecheckFlowPresent = verified.m_bQualityFlowPresent;
                    if (bRecheckFlowPresent) {
                        jsRecheckFlow = verified.m_jsQualityFlow;
                    }
                    bRecheckFlowConflict =
                        std::find(verified.m_vecGaps.begin(), verified.m_vecGaps.end(),
                                  "quality_flow_read_conflict") != verified.m_vecGaps.end();
                    bRecheckFlowUnreadable =
                        std::find(verified.m_vecGaps.begin(), verified.m_vecGaps.end(),
                                  "quality_flow_unreadable") != verified.m_vecGaps.end();
                    bRecheckFlowAnnotationMatches =
                        bRecheckFlowPresent &&
                        verified.m_jsQualityFlow.value("annotation_version",
                                                       std::uint64_t{0}) ==
                            verified.m_u64DerivedVersion;
                    if (!verified.m_bSelectionReady) {
                        jsVerifyReasons.push_back("evidence_selection_not_ready");
                    }
                    if (strVerifiedEpisode.empty() || strVerifiedTask.empty() ||
                        strVerifiedScene.empty() || strVerifiedBatch.empty() ||
                        !isSha256(strVerifiedSource)) {
                        jsVerifyReasons.push_back("evidence_identity_incomplete");
                    }
                    if (verified.m_strReviewEligibility != "approved") {
                        jsVerifyReasons.push_back("server_quality_not_approved");
                    }
                    if (!verified.m_bQualityFlowPresent) {
                        jsVerifyReasons.push_back("server_quality_flow_missing");
                    } else {
                        const Json jsServerAdmission =
                            workflow::admission(verified.m_jsQualityFlow);
                        if (!jsServerAdmission.value("eligible", false)) {
                            jsVerifyReasons.push_back("server_admission_not_eligible");
                        }
                        if (stringOf(verified.m_jsQualityFlow, "state") != "APPROVED") {
                            jsVerifyReasons.push_back("server_quality_not_approved");
                        }
                        if (verified.m_jsQualityFlow.value("annotation_version",
                                                           std::uint64_t{0}) !=
                            verified.m_u64DerivedVersion) {
                            jsVerifyReasons.push_back("annotation_version_mismatch");
                        }
                        const Json jsTraining = verified.m_jsQualityFlow.value(
                            "training_evidence", Json::object());
                        if (!jsTraining.is_object() ||
                            stringOf(jsTraining, "task_id") != strVerifiedTask ||
                            stringOf(jsTraining, "scene_id") != strVerifiedScene ||
                            stringOf(jsTraining, "collection_batch_id") != strVerifiedBatch) {
                            jsVerifyReasons.push_back(
                                "training_evidence_task_scene_batch_mismatch");
                        }
                        jsAdmission = jsServerAdmission;
                    }
                    if (std::find(verified.m_vecGaps.begin(), verified.m_vecGaps.end(),
                                  "quality_flow_read_conflict") !=
                        verified.m_vecGaps.end()) {
                        jsAdmission = {{"eligible", false},
                                       {"reasons",
                                        Json::array({"quality_flow_read_conflict"})}};
                    }
                    const std::string strRecordTask = stringOf(jsRecordIn, "task_id");
                    const std::string strRecordScene = stringOf(jsRecordIn, "scene_id");
                    const std::string strRecordBatch =
                        stringOf(jsRecordIn, "collection_batch_id");
                    if (strRecordTask.empty() || strRecordTask != strVerifiedTask ||
                        strRecordScene.empty() || strRecordScene != strVerifiedScene ||
                        strRecordBatch.empty() || strRecordBatch != strVerifiedBatch) {
                        jsVerifyReasons.push_back("record_task_scene_batch_mismatch");
                    }
                    if (stringOf(jsEpisode, "episode_id") != strVerifiedEpisode) {
                        jsVerifyReasons.push_back("record_episode_identity_mismatch");
                    }
                    const std::string strStartedAt =
                        stringOf(verified.m_jsSelection, "started_at");
                    const auto optStarted = parseRfc3339(strStartedAt);
                    if (!optStarted.has_value()) {
                        jsVerifyReasons.push_back("source_time_not_rfc3339");
                    }
                    const bool bRecheckGroupMatches =
                        !strRecordTask.empty() && strRecordTask == strVerifiedTask &&
                        !strRecordScene.empty() && strRecordScene == strVerifiedScene &&
                        !strRecordBatch.empty() && strRecordBatch == strVerifiedBatch;
                    bRecheckAncestryVerified =
                        verified.m_bIdentityResolved && verified.m_bSelectionReady &&
                        verified.m_bProvenanceComplete &&
                        !verified.m_bProvenanceConflict &&
                        bRecheckGroupMatches &&
                        stringOf(jsEpisode, "episode_id") == strVerifiedEpisode &&
                        !strVerifiedTask.empty() && !strVerifiedScene.empty() &&
                        !strVerifiedBatch.empty() && isSha256(strVerifiedSource) &&
                        optStarted.has_value();
                    if (bRecheckAncestryVerified) {
                        jsVerifiedRevocationIdentity = {
                            {"episode_id", strVerifiedEpisode},
                            {"source_group_id", strVerifiedSource},
                            {"collection_batch_id", strVerifiedBatch},
                            {"task_id", strVerifiedTask},
                            {"scene_id", strVerifiedScene},
                            {"started_at", formatRfc3339(*optStarted)}};
                    }
                    if (jsVerifyReasons.empty() && optStarted.has_value()) {
                        jsVerifiedQualified = {
                            {"episode_id", strVerifiedEpisode},
                            {"source_group_id", strVerifiedSource},
                            {"collection_batch_id", strVerifiedBatch},
                            {"task_id", strVerifiedTask},
                            {"scene_id", strVerifiedScene},
                            {"started_at", formatRfc3339(*optStarted)}};
                        if (jsQualifiedEvidence.is_null()) {
                            if (!bRecollectionRecheck) {
                                jsQualifiedEvidence = jsVerifiedQualified;
                            }
                        }
                    }
                } catch (const std::exception &) {
                    jsVerifyReasons.push_back("evidence_verification_failed");
                }
            }
        }
        std::string strCurrentStatus = "unknown";
        std::string strCurrentReason = "not_evaluated";
        std::string strQualityState;
        if (bRecollectionRecheck) {
            strQualityState = bRecheckFlowPresent
                                  ? stringOf(jsRecheckFlow, "state")
                                  : std::string();
            if (!bRecheckAncestryVerified) {
                strCurrentReason = "evidence_ancestry_unresolved";
            } else if (!bRecheckReportedDerivedResolved) {
                strCurrentReason = "derived_ref_unresolved";
            } else if (bRecheckFlowConflict) {
                strCurrentReason = "quality_flow_read_conflict";
            } else if (!bRecheckFlowPresent) {
                strCurrentReason = bRecheckFlowUnreadable ? "quality_flow_unreadable"
                                                          : "quality_flow_absent";
            } else if (!bRecheckFlowAnnotationMatches) {
                strCurrentReason = "quality_flow_annotation_version_mismatch";
            } else if (strQualityState == "APPROVED") {
                if (!jsVerifiedQualified.is_null()) {
                    strCurrentStatus = "valid";
                    strCurrentReason = "quality_approved";
                } else {
                    strCurrentReason = "quality_approved_not_admissible";
                }
            } else if (!qualityStateIsKnown(strQualityState)) {
                strCurrentReason = "quality_state_unknown";
            } else if (qualityStateExplicitlyDisqualifies(strQualityState)) {
                if (jsVerifiedRevocationIdentity.is_object()) {
                    strCurrentStatus = "invalid";
                    strCurrentReason = "quality_state_" + strQualityState;
                } else {
                    strCurrentReason = "revocation_identity_unresolved";
                }
            } else {
                strCurrentReason = "quality_state_not_final";
            }
            if (strCurrentStatus == "valid") {
                ++u64RecheckValid;
                if (jsQualifiedEvidence.is_null()) {
                    jsQualifiedEvidence = jsVerifiedQualified;
                }
            } else if (strCurrentStatus == "invalid") {
                ++u64RecheckInvalid;
            } else {
                ++u64RecheckUnknown;
            }
        }
        Json jsQualifiedOut = std::move(jsVerifiedQualified);
        if (bRecollectionRecheck && strCurrentStatus != "valid") {
            jsQualifiedOut = nullptr;
        }
        Json jsEpisodeRecord = {
            {"episode_id", stringOf(jsEpisode, "episode_id")},
            {"recording_status", strRecording},
            {"operator_outcome", strOutcome},
            {"declared_qualification", strQualification},
            {"declared_qualification_trusted", false},
            {"verified_episode", !jsQualifiedOut.is_null()},
            {"verified_episode_reasons", std::move(jsVerifyReasons)},
            {"qualified_evidence", std::move(jsQualifiedOut)},
            {"admission", std::move(jsAdmission)},
            {"episode_evidence_ref", std::move(jsEvidenceRef)}};
        if (bRecollectionRecheck) {
            jsEpisodeRecord["current_evidence_status"] = strCurrentStatus;
            jsEpisodeRecord["current_evidence_reason"] = strCurrentReason;
            jsEpisodeRecord["current_evidence_verified"] = bRecheckAncestryVerified;
            jsEpisodeRecord["current_quality_state"] =
                bRecheckFlowPresent ? Json(strQualityState) : Json(nullptr);
            jsEpisodeRecord["declared_current_evidence_status"] =
                strDeclaredEvidenceStatus.empty() ? Json(nullptr)
                                                  : Json(strDeclaredEvidenceStatus);
            if (strCurrentStatus == "invalid" &&
                jsVerifiedRevocationIdentity.is_object()) {
                jsEpisodeRecord["verified_revocation"] = {
                    {"verified", true},
                    {"reason", strCurrentReason},
                    {"identity", jsVerifiedRevocationIdentity}};
            }
        }
        jsEpisodes.push_back(std::move(jsEpisodeRecord));
    }
    if (bRecollectionRecheck && u64RecheckValid == 0) {
        jsQualifiedEvidence = nullptr;
    }
    if (const Json *pCounts = findObjectField(jsRecordIn, "counts"); pCounts != nullptr) {
        jsCounts = *pCounts;
    }
    jsCounts["computed"] = {{"attempts", u64Attempts},
                            {"saved", u64Saved},
                            {"success", u64Success},
                            {"failure", u64Failure},
                            {"ambiguous", u64Ambiguous},
                            {"declared_qualified", u64DeclaredQualified}};
    Json jsTrainingUsage = jsRecordIn.value("training_usage", Json::object());
    if (!jsTrainingUsage.is_object()) {
        jsTrainingUsage = Json::object();
    }
    jsTrainingUsage["verified"] = false;
    if (!jsTrainingUsage.contains("status")) {
        jsTrainingUsage["status"] = "unknown";
    }

    PreparedEvidence prepared;
    prepared.m_bOk = true;
    prepared.m_nStatus = 200;
    prepared.m_jsRecord = {
        {"schema_version", 1},
        {"kind", "record"},
        {"artifact", normalizedRef(refTop, Json::object())},
        {"result_id", stringOf(jsRecordIn, "result_id")},
        {"revision", asUint(jsRecordIn["revision"])},
        {"plan_id", stringOf(jsRecordIn, "plan_id")},
        {"plan_revision", asUint(jsRecordIn["plan_revision"])},
        {"produced_by", stringOf(jsRecordIn, "produced_by")},
        {"producer_version", stringOf(jsRecordIn, "producer_version")},
        {"produced_at", stringOf(jsRecordIn, "produced_at")},
        {"task_id", stringOf(jsRecordIn, "task_id")},
        {"scene_id", stringOf(jsRecordIn, "scene_id")},
        {"collection_batch_id", stringOf(jsRecordIn, "collection_batch_id")},
        {"collection_task_ref", *pTaskRef},
        {"execution_order_refs",
         jsRecordIn.value("execution_order_refs", Json::array())},
        {"episodes", std::move(jsEpisodes)},
        {"declared_counts", std::move(jsCounts)},
        {"target", jsRecordIn.value("target", Json(nullptr))},
        {"shortfall", jsRecordIn.value("shortfall", Json(nullptr))},
        {"target_met", jsRecordIn.value("target_met", Json(nullptr))},
        {"training_usage", std::move(jsTrainingUsage)},
        {"subsequent_feedback_refs",
         jsRecordIn.value("subsequent_feedback_refs", Json::array())},
        {"qualified_evidence", jsQualifiedEvidence},
        {"verification", {{"status", "unverified"},
                          {"reason", "fixed_file_not_adjudicated"},
                          {"byte_validation", "passed"}}},
        {"case_status", "unverified"},
        {"result_status", "unverified"}};
    if (bRecollectionRecheck) {
        prepared.m_jsRecord["preparation_kind"] = "record:recollection_recheck";
        prepared.m_jsRecord["current_evidence_status_counts"] = {
            {"valid", u64RecheckValid},
            {"invalid", u64RecheckInvalid},
            {"unknown", u64RecheckUnknown}};
    }
    prepared.m_jsGuards = buildGuards(strProject, guardRefs, source);
    return prepared;
}

// ---- collection_episode ----
//
// 采集尝试登记与主动学习结果记录共用固定包/Manifest/Blob/摘要检查，但事实来源不同：
//   - `not_saved` 没有原始轨迹，描述文件就是固定尝试记录，只登记身份与绑定，不计交付；
//   - `saved` 的 operator_id/robot_id/instruction/task/order 绑定取自固定 provenance
//     文件，描述文件的自填值只用于一致性核对，不能覆盖已核验来源；
//   - 交付先于合格：原始 HDF5 的实际包版本/Manifest 条目/已提交对象摘要一致即算交付；
//     不超过证据读取上限时再按字节复核，超过上限的原始文件按对象元数据完整性判断，
//     不因 JSON/控制证据的 8 MiB 读取上限拒绝真实大文件；
//   - 合格仍只来自既有质检流转、`workflow::admission` 与精确派生版本，自填
//     `qualification` 不构成结论；同源去重使用实际原始 SHA-256。

struct CollectionFixedRef {
    std::string m_strId;
    std::uint64_t m_u64Revision = 0;
    std::string m_strSha256;
};

bool parseCollectionFixedRef(const Json &jsRef, const char *szIdField,
                             CollectionFixedRef &refOut, std::string &strReason) {
    if (!jsRef.is_object()) {
        strReason = "ref_not_object";
        return false;
    }
    if (!hasBoundedString(jsRef, szIdField)) {
        strReason = "ref_id_missing";
        return false;
    }
    if (!jsRef.contains("revision") || !isUint(jsRef["revision"]) ||
        asUint(jsRef["revision"]) == 0) {
        strReason = "ref_revision_invalid";
        return false;
    }
    if (!isSha256(stringOf(jsRef, "sha256"))) {
        strReason = "ref_sha256_invalid";
        return false;
    }
    refOut.m_strId = stringOf(jsRef, szIdField);
    refOut.m_u64Revision = asUint(jsRef["revision"]);
    refOut.m_strSha256 = stringOf(jsRef, "sha256");
    return true;
}

Json collectionFixedRefJson(const char *szIdField, const CollectionFixedRef &ref) {
    return {{szIdField, ref.m_strId},
            {"revision", ref.m_u64Revision},
            {"sha256", ref.m_strSha256}};
}

bool sameCollectionFixedRef(const CollectionFixedRef &left,
                            const CollectionFixedRef &right) {
    return left.m_strId == right.m_strId &&
           left.m_u64Revision == right.m_u64Revision &&
           left.m_strSha256 == right.m_strSha256;
}

// 原始 HDF5 的交付判定。对象/Manifest 摘要核对总是执行；字节复核只在文件不超过
// 证据 artifact 读取上限时执行，较大原始文件以已提交对象元数据为准并显式标记。
struct CollectionRawResolution {
    bool m_bManifestVerified = false;
    bool m_bObjectVerified = false;
    bool m_bBytesVerified = false;
    bool m_bDelivered = false;
    std::string m_strSha256;
    std::uint64_t m_u64Size = 0;
    Json m_jsOriginal = Json::object();
    std::vector<std::string> m_vecGaps;
};

CollectionRawResolution resolveCollectionRaw(EvidenceReadSource &source, const Json &jsDoc,
                                             GuardRefs &guardRefs) {
    CollectionRawResolution resolved;
    const Json *pOriginal = findObjectField(jsDoc, "original");
    if (pOriginal == nullptr) {
        resolved.m_vecGaps.push_back("original_missing");
        return resolved;
    }
    FixedRef refOriginal;
    std::string strReason;
    if (!parsePackagePin(*pOriginal, refOriginal, strReason)) {
        resolved.m_vecGaps.push_back("original_ref_" + strReason);
        return resolved;
    }
    const std::string strPath = stringOf(*pOriginal, "path");
    if (strPath.empty()) {
        resolved.m_vecGaps.push_back("original_path_missing");
        return resolved;
    }
    const std::string strDeclaredSha = stringOf(*pOriginal, "sha256");
    if (!isSha256(strDeclaredSha)) {
        // 原始交付引用必须自带精确摘要，不能从顶层 artifact 或 Manifest 回填。
        resolved.m_vecGaps.push_back("original_sha256_missing");
        return resolved;
    }

    Json jsVersion;
    if (!readVersionOrGap(source, refOriginal, jsVersion, resolved.m_vecGaps)) {
        return resolved;
    }
    refOriginal.m_strManifestDigest = stringOf(jsVersion, "manifest_digest");
    Json jsEntry;
    if (!findUniqueManifestEntry(jsVersion, strPath, jsEntry)) {
        resolved.m_vecGaps.push_back("original_hdf5_missing");
        return resolved;
    }
    // 原始交付必须是 Manifest 中 role=raw 且 HDF5 后缀的文件；v1 不把任意大的
    // auxiliary/标注文件当成可交付示范。
    if (stringOf(jsEntry, "role") != "raw") {
        resolved.m_vecGaps.push_back("original_not_raw_role");
        return resolved;
    }
    std::string strLowerPath = strPath;
    std::transform(strLowerPath.begin(), strLowerPath.end(), strLowerPath.begin(),
                   [](char cChar) {
                       return (cChar >= 'A' && cChar <= 'Z')
                                  ? static_cast<char>(cChar - 'A' + 'a')
                                  : cChar;
                   });
    if (!strLowerPath.ends_with(".hdf5") && !strLowerPath.ends_with(".h5")) {
        resolved.m_vecGaps.push_back("original_not_hdf5_path");
        return resolved;
    }
    std::string strEntrySha;
    if (!isCommittedEntry(jsEntry, strEntrySha)) {
        resolved.m_vecGaps.push_back("original_hdf5_uncommitted");
        return resolved;
    }
    if (!strDeclaredSha.empty() && strDeclaredSha != strEntrySha) {
        resolved.m_vecGaps.push_back("original_sha256_conflict");
        return resolved;
    }
    refOriginal.m_strPath = strPath;
    refOriginal.m_strSha256 = strEntrySha;
    addGuardPackage(guardRefs, refOriginal);
    resolved.m_bManifestVerified = true;
    resolved.m_strSha256 = strEntrySha;
    resolved.m_u64Size = jsEntry.value("size_bytes", std::uint64_t{0});
    resolved.m_jsOriginal = refToJson(refOriginal);
    resolved.m_jsOriginal["size_bytes"] = resolved.m_u64Size;

    // 已提交对象是平台对原始数据的权威摘要；未提交、跨租户或摘要不符都不计交付。
    const std::string strBlobId = stringOf(jsEntry, "blob_id");
    Json jsObject;
    bool bPresent = false;
    std::string strObjectError;
    if (strBlobId.empty() ||
        !source.readObject(strBlobId, jsObject, bPresent, strObjectError) || !bPresent) {
        resolved.m_vecGaps.push_back("original_object_unreadable");
        return resolved;
    }
    const std::string strState = stringOf(jsObject, "state");
    const std::string strObjectSha = stringOf(jsObject, "sha256");
    const std::uint64_t u64ObjectSize = jsObject.value("size_bytes", std::uint64_t{0});
    if (u64ObjectSize > 0) {
        resolved.m_u64Size = u64ObjectSize;
        resolved.m_jsOriginal["size_bytes"] = u64ObjectSize;
    }
    if (strState != "COMMITTED" || strObjectSha != strEntrySha) {
        resolved.m_vecGaps.push_back("original_object_not_committed_or_digest_mismatch");
        return resolved;
    }
    resolved.m_bObjectVerified = true;
    jsEntry["size_bytes"] = resolved.m_u64Size;
    addGuardObjectFromEntry(guardRefs, jsEntry, strPath);

    // 实际字节摘要用分块流式读取，不把大文件整段读入内存，也不因 8 MiB JSON
    // 上限把真实原始 HDF5 拒绝或降级成"只看元数据"。
    std::string strDigestSha;
    std::uint64_t u64DigestSize = 0;
    std::string strCode;
    std::string strMessage;
    EvidenceReadStatus eStatus = EvidenceReadStatus::kOk;
    if (!source.readArtifactDigest(refToJson(refOriginal), strDigestSha, u64DigestSize,
                                   strCode, strMessage, eStatus)) {
        resolved.m_vecGaps.push_back("original_bytes_unavailable");
        return resolved;
    }
    if (strDigestSha != strEntrySha) {
        resolved.m_vecGaps.push_back("original_bytes_digest_mismatch");
        return resolved;
    }
    if (u64DigestSize != 0) {
        resolved.m_u64Size = u64DigestSize;
        resolved.m_jsOriginal["size_bytes"] = u64DigestSize;
    }
    resolved.m_bBytesVerified = true;
    resolved.m_bDelivered = true;
    return resolved;
}

struct CollectionProvenanceResolution {
    bool m_bRead = false;
    bool m_bControlTrusted = false;
    bool m_bTeleopOnly = false;
    bool m_bMarkedByMatchesOperator = false;
    bool m_bMarkedAtNotBeforeStartedAt = false;
    bool m_bHasTaskRef = false;
    bool m_bHasOrderRef = false;
    std::string m_strEpisodeId;
    std::string m_strTaskId;
    std::string m_strSceneId;
    std::string m_strBatchId;
    std::string m_strSourceGroupId;
    std::string m_strRecordingStatus;
    std::string m_strOperatorId;
    std::string m_strRobotId;
    std::string m_strInstruction;
    std::string m_strStartedAt;
    std::string m_strMarkedBy;
    std::string m_strMarkedAt;
    std::string m_strOutcome;
    std::string m_strOutcomeSource;
    CollectionFixedRef m_taskRef;
    CollectionFixedRef m_orderRef;
    FixedRef m_refProvenance;
    Json m_jsProvenance = Json::object();
    std::vector<std::string> m_vecGaps;
};

CollectionProvenanceResolution readCollectionProvenance(
    EvidenceReadSource &source, const FixedRef &refTop, const Json &jsDoc,
    GuardRefs &guardRefs) {
    CollectionProvenanceResolution resolved;
    const Json *pProvenanceRef = findObjectField(jsDoc, "provenance_ref");
    if (pProvenanceRef == nullptr) {
        resolved.m_vecGaps.push_back("provenance_ref_missing");
        return resolved;
    }
    std::string strReason;
    if (!parseNestedRef(*pProvenanceRef, refTop, resolved.m_refProvenance, strReason)) {
        resolved.m_vecGaps.push_back("provenance_ref_" + strReason);
        return resolved;
    }
    std::string strBytes;
    Json jsArtifact;
    std::string strCode;
    std::string strMessage;
    EvidenceReadStatus eStatus = EvidenceReadStatus::kOk;
    if (!source.readArtifact(refToJson(resolved.m_refProvenance), strBytes, jsArtifact,
                             strCode, strMessage, eStatus)) {
        resolved.m_vecGaps.push_back("provenance_unavailable");
        return resolved;
    }
    addGuardPackage(guardRefs, resolved.m_refProvenance);
    addGuardObjectFromArtifact(guardRefs, jsArtifact);
    Json jsProvenance;
    try {
        jsProvenance = parseBounded(strBytes);
    } catch (const EvidenceError &) {
        resolved.m_vecGaps.push_back("provenance_invalid_json");
        return resolved;
    }
    resolved.m_bRead = true;
    resolved.m_jsProvenance = jsProvenance;
    resolved.m_strEpisodeId = stringOf(jsProvenance, "episode_id");
    resolved.m_strTaskId = stringOf(jsProvenance, "task_id");
    resolved.m_strSceneId = stringOf(jsProvenance, "scene_id");
    resolved.m_strBatchId = stringOf(jsProvenance, "collection_batch_id");
    resolved.m_strSourceGroupId = stringOf(jsProvenance, "source_group_id");
    resolved.m_strRecordingStatus = stringOf(jsProvenance, "recording_status");
    resolved.m_strOperatorId = stringOf(jsProvenance, "operator_id");
    resolved.m_strRobotId = stringOf(jsProvenance, "robot_id");
    resolved.m_strInstruction = stringOf(jsProvenance, "instruction");
    resolved.m_strStartedAt = stringOf(jsProvenance, "started_at");
    resolved.m_strMarkedBy = stringOf(jsProvenance, "marked_by");
    resolved.m_strMarkedAt = stringOf(jsProvenance, "marked_at");
    resolved.m_strOutcome = stringOf(jsProvenance, "outcome");
    resolved.m_strOutcomeSource = stringOf(jsProvenance, "outcome_source");

    const Json *pTaskRef = findObjectField(jsProvenance, "collection_task_ref");
    if (pTaskRef == nullptr ||
        !parseCollectionFixedRef(*pTaskRef, "collection_task_id", resolved.m_taskRef,
                                 strReason)) {
        resolved.m_vecGaps.push_back("provenance_task_ref_invalid");
    } else {
        resolved.m_bHasTaskRef = true;
    }
    const Json *pOrderRef = findObjectField(jsProvenance, "execution_order_ref");
    if (pOrderRef == nullptr ||
        !parseCollectionFixedRef(*pOrderRef, "execution_order_id", resolved.m_orderRef,
                                 strReason)) {
        resolved.m_vecGaps.push_back("provenance_order_ref_invalid");
    } else {
        resolved.m_bHasOrderRef = true;
    }

    resolved.m_bMarkedByMatchesOperator =
        !resolved.m_strMarkedBy.empty() &&
        resolved.m_strMarkedBy == resolved.m_strOperatorId;
    const auto optStarted = parseRfc3339(resolved.m_strStartedAt);
    const auto optMarked = parseRfc3339(resolved.m_strMarkedAt);
    resolved.m_bMarkedAtNotBeforeStartedAt =
        optStarted.has_value() && optMarked.has_value() && *optMarked >= *optStarted;

    // 控制块本身来自已验证的固定 provenance；证据文件必须实际可读才认为控制来源可信。
    const Json *pControl = findObjectField(jsProvenance, "control");
    if (pControl == nullptr) {
        resolved.m_vecGaps.push_back("provenance_control_missing");
        return resolved;
    }
    resolved.m_bTeleopOnly =
        stringOf(*pControl, "mode") == "teleop_only" &&
        stringOf(*pControl, "coverage") == "complete" &&
        pControl->value("autonomous_intervals", std::int64_t{-1}) == 0 &&
        pControl->value("takeover_count", std::int64_t{-1}) == 0;
    const Json *pControlRef = findObjectField(*pControl, "evidence_ref");
    FixedRef refControl;
    if (pControlRef == nullptr ||
        !parseNestedRef(*pControlRef, resolved.m_refProvenance, refControl, strReason)) {
        resolved.m_vecGaps.push_back("provenance_control_ref_invalid");
        return resolved;
    }
    std::string strControlBytes;
    Json jsControlArtifact;
    std::string strControlCode;
    std::string strControlMessage;
    EvidenceReadStatus eControlStatus = EvidenceReadStatus::kOk;
    if (!source.readArtifact(refToJson(refControl), strControlBytes, jsControlArtifact,
                             strControlCode, strControlMessage, eControlStatus)) {
        resolved.m_vecGaps.push_back("provenance_control_unreadable");
        return resolved;
    }
    addGuardPackage(guardRefs, refControl);
    addGuardObjectFromArtifact(guardRefs, jsControlArtifact);
    resolved.m_bControlTrusted = true;
    return resolved;
}

bool verifyCollectionDerivedData(EvidenceReadSource &source,
                                 const EpisodeResolution &derived,
                                 std::vector<std::string> &vecGaps,
                                 std::string &strReason) {
    // 只复核被选中的派生数据文件；其它辅助派生文件不在本次交付门槛内。
    const Json jsDerived = derived.m_jsRecord.value("derived", Json::object());
    const Json jsDataEntry = jsDerived.value("data_entry_ref", Json::object());
    FixedRef ref;
    ref.m_strPackageId = derived.m_strDerivedPackageId;
    ref.m_u64Version = derived.m_u64DerivedVersion;
    ref.m_strManifestDigest = stringOf(jsDerived, "manifest_digest");
    ref.m_strPath = stringOf(jsDataEntry, "path");
    ref.m_strSha256 = stringOf(jsDataEntry, "sha256");
    if (!isPackageId(ref.m_strPackageId) || ref.m_u64Version == 0 ||
        !isSha256(ref.m_strManifestDigest) || ref.m_strPath.empty() ||
        !isSha256(ref.m_strSha256)) {
        strReason = "derived_data_ref_incomplete";
        vecGaps.push_back(strReason);
        return false;
    }
    std::string strDigestSha;
    std::uint64_t u64DigestSize = 0;
    std::string strCode;
    std::string strMessage;
    EvidenceReadStatus eStatus = EvidenceReadStatus::kOk;
    if (!source.readArtifactDigest(refToJson(ref), strDigestSha, u64DigestSize, strCode,
                                   strMessage, eStatus)) {
        strReason = eStatus == EvidenceReadStatus::kInvalid
                        ? "derived_bytes_digest_mismatch"
                        : "derived_bytes_unavailable";
        vecGaps.push_back(strReason + (strCode.empty() ? std::string()
                                                       : ":" + strCode));
        return false;
    }
    if (strDigestSha != ref.m_strSha256) {
        strReason = "derived_bytes_digest_mismatch";
        vecGaps.push_back(strReason);
        return false;
    }
    return true;
}

PreparedEvidence prepareCollectionEpisode(const std::string &strProject, const FixedRef &refTop,
                                          const Json &jsDoc, const Json &jsTopArtifact,
                                          EvidenceReadSource &source) {
    if (jsDoc.value("schema_version", 0) != 1) {
        failEvidence(422, "collection_episode_schema_unsupported",
                     "采集尝试文件必须是 schema_version=1");
    }
    for (const char *szField :
         {"episode_id", "task_id", "scene_id", "collection_batch_id"}) {
        if (!hasBoundedString(jsDoc, szField)) {
            failEvidence(422, "collection_episode_identity_missing",
                         std::string("采集尝试缺少身份字段：") + szField);
        }
    }
    const std::string strRecording = stringOf(jsDoc, "recording_status");
    if (strRecording != "saved" && strRecording != "not_saved") {
        failEvidence(422, "collection_episode_recording_status_invalid",
                     "recording_status 必须是 saved/not_saved");
    }
    CollectionFixedRef taskRef;
    CollectionFixedRef orderRef;
    std::string strReason;
    const Json *pTaskRef = findObjectField(jsDoc, "collection_task_ref");
    if (pTaskRef == nullptr ||
        !parseCollectionFixedRef(*pTaskRef, "collection_task_id", taskRef, strReason)) {
        failEvidence(422, "collection_episode_task_ref_invalid",
                     "采集尝试缺少固定 collection_task_ref：" + strReason);
    }
    const Json *pOrderRef = findObjectField(jsDoc, "execution_order_ref");
    if (pOrderRef == nullptr ||
        !parseCollectionFixedRef(*pOrderRef, "execution_order_id", orderRef, strReason)) {
        failEvidence(422, "collection_episode_order_ref_invalid",
                     "采集尝试缺少固定 execution_order_ref：" + strReason);
    }

    GuardRefs guardRefs;
    guardRefs.m_bStrictFixedPins = true;
    addGuardPackage(guardRefs, refTop);
    addGuardObjectFromArtifact(guardRefs, jsTopArtifact);

    const std::string strEpisodeId = stringOf(jsDoc, "episode_id");
    const std::string strTaskId = stringOf(jsDoc, "task_id");
    const std::string strSceneId = stringOf(jsDoc, "scene_id");
    const std::string strBatchId = stringOf(jsDoc, "collection_batch_id");
    const Json jsTaskRefJson = collectionFixedRefJson("collection_task_id", taskRef);
    const Json jsOrderRefJson = collectionFixedRefJson("execution_order_id", orderRef);

    if (strRecording == "not_saved") {
        const std::string strOperatorId = stringOf(jsDoc, "operator_id");
        const std::string strRobotId = stringOf(jsDoc, "robot_id");
        const std::string strInstruction = stringOf(jsDoc, "instruction");
        if (strOperatorId.empty() || strRobotId.empty() || strInstruction.empty()) {
            failEvidence(422, "collection_episode_attempt_fields_missing",
                         "未保存尝试缺少 operator_id/robot_id/instruction");
        }
        const auto optStarted = parseRfc3339(stringOf(jsDoc, "started_at"));
        if (!optStarted.has_value()) {
            failEvidence(422, "collection_episode_started_at_invalid",
                         "started_at 必须是含时区的 RFC 3339 时间");
        }
        std::vector<std::string> vecGaps;
        if (findObjectField(jsDoc, "original") != nullptr ||
            findObjectField(jsDoc, "provenance_ref") != nullptr ||
            !stringOf(jsDoc, "source_group_id").empty()) {
            vecGaps.push_back("not_saved_ignores_delivery_fields");
        }
        PreparedEvidence prepared;
        prepared.m_bOk = true;
        prepared.m_nStatus = 200;
        prepared.m_jsRecord = {
            {"schema_version", 1},
            {"kind", "collection_episode"},
            {"artifact", typedObservedRef(refTop, jsTopArtifact)},
            {"episode_id", strEpisodeId},
            {"task_id", strTaskId},
            {"scene_id", strSceneId},
            {"collection_batch_id", strBatchId},
            {"recording_status", strRecording},
            {"source_group_id", nullptr},
            {"collection_task_ref", jsTaskRefJson},
            {"execution_order_ref", jsOrderRefJson},
            {"operator_id", strOperatorId},
            {"robot_id", strRobotId},
            {"instruction", strInstruction},
            {"started_at", formatRfc3339(*optStarted)},
            {"delivered", false},
            {"qualification", "excluded"},
            {"reason_codes", Json::array({"not_saved"})},
            {"counts_toward_target", false},
            {"original", nullptr},
            {"derived", nullptr},
            {"provenance_ref", nullptr},
            {"review_eligibility", "not_applicable"},
            {"annotation_version", nullptr},
            {"admission", {{"eligible", false}, {"reasons", Json::array({"not_saved"})}}},
            {"training_evidence_check", {{"status", "not_applicable"}}},
            {"declared", {{"qualification",
                           jsDoc.value("qualification", Json(nullptr))},
                          {"trusted", false}}},
            {"gaps", vecGaps},
            {"verification",
             {{"status", "unverified"},
              {"byte_validation", "not_applicable"},
              {"delivered_basis", "not_saved"}}},
        };
        prepared.m_jsGuards = buildGuards(strProject, guardRefs, source);
        return prepared;
    }

    // saved：描述文件必须携带原始/来源固定引用；实际人员、设备、指令和任务绑定从
    // 已验证的 provenance 读取，描述文件对应字段只做一致性核对。
    const std::string strSourceGroup = stringOf(jsDoc, "source_group_id");
    if (!isSha256(strSourceGroup)) {
        failEvidence(422, "collection_episode_source_group_invalid",
                     "saved 采集尝试缺少规范 source_group_id");
    }
    if (findObjectField(jsDoc, "original") == nullptr ||
        findObjectField(jsDoc, "provenance_ref") == nullptr) {
        failEvidence(422, "collection_episode_delivery_refs_missing",
                     "saved 采集尝试缺少 original/provenance_ref");
    }

    CollectionRawResolution raw = resolveCollectionRaw(source, jsDoc, guardRefs);
    if (!raw.m_bManifestVerified) {
        failEvidence(422, "collection_episode_original_unverifiable",
                     "原始 HDF5 固定包/Manifest 无法核验");
    }
    CollectionProvenanceResolution provenance =
        readCollectionProvenance(source, refTop, jsDoc, guardRefs);
    if (!provenance.m_bRead) {
        failEvidence(422, "collection_episode_provenance_unverifiable",
                     "保存尝试缺少可核验的固定 provenance 文件");
    }

    const auto fnBindingMismatch = [](const std::string &strWhat) {
        failEvidence(409, "collection_episode_binding_mismatch",
                     "采集尝试与已核验来源不一致：" + strWhat);
    };
    if (provenance.m_strEpisodeId != strEpisodeId) {
        fnBindingMismatch("episode_id");
    }
    if (provenance.m_strTaskId != strTaskId) {
        fnBindingMismatch("task_id");
    }
    if (provenance.m_strSceneId != strSceneId) {
        fnBindingMismatch("scene_id");
    }
    if (provenance.m_strBatchId != strBatchId) {
        fnBindingMismatch("collection_batch_id");
    }
    if (provenance.m_strRecordingStatus != "saved") {
        fnBindingMismatch("recording_status");
    }
    if (provenance.m_strSourceGroupId != strSourceGroup) {
        fnBindingMismatch("source_group_id");
    }
    if (raw.m_strSha256 != provenance.m_strSourceGroupId) {
        fnBindingMismatch("source_group_id_not_canonical_raw_sha");
    }
    if (!provenance.m_bHasTaskRef ||
        !sameCollectionFixedRef(taskRef, provenance.m_taskRef)) {
        fnBindingMismatch("collection_task_ref");
    }
    if (!provenance.m_bHasOrderRef ||
        !sameCollectionFixedRef(orderRef, provenance.m_orderRef)) {
        fnBindingMismatch("execution_order_ref");
    }
    const std::string strDescriptorOperator = stringOf(jsDoc, "operator_id");
    if (!strDescriptorOperator.empty() &&
        strDescriptorOperator != provenance.m_strOperatorId) {
        fnBindingMismatch("operator_id");
    }
    const std::string strDescriptorRobot = stringOf(jsDoc, "robot_id");
    if (!strDescriptorRobot.empty() && strDescriptorRobot != provenance.m_strRobotId) {
        fnBindingMismatch("robot_id");
    }
    const auto optProvenanceStarted = parseRfc3339(provenance.m_strStartedAt);
    if (!optProvenanceStarted.has_value()) {
        failEvidence(422, "collection_episode_started_at_invalid",
                     "provenance started_at 必须是含时区的 RFC 3339 时间");
    }
    const std::string strDescriptorStarted = stringOf(jsDoc, "started_at");
    if (!strDescriptorStarted.empty()) {
        const auto optDescriptorStarted = parseRfc3339(strDescriptorStarted);
        if (!optDescriptorStarted.has_value()) {
            failEvidence(422, "collection_episode_started_at_invalid",
                         "started_at 必须是含时区的 RFC 3339 时间");
        }
        if (formatRfc3339(*optDescriptorStarted) !=
            formatRfc3339(*optProvenanceStarted)) {
            fnBindingMismatch("started_at");
        }
    }

    std::vector<std::string> vecGaps = raw.m_vecGaps;
    vecGaps.insert(vecGaps.end(), provenance.m_vecGaps.begin(),
                   provenance.m_vecGaps.end());
    std::vector<std::string> vecReasons;
    const auto fnReason = [&vecReasons](const std::string &strReasonCode) {
        if (std::find(vecReasons.begin(), vecReasons.end(), strReasonCode) ==
            vecReasons.end()) {
            vecReasons.push_back(strReasonCode);
        }
    };
    const std::string strDescriptorInstruction = stringOf(jsDoc, "instruction");
    if (!strDescriptorInstruction.empty() &&
        strDescriptorInstruction != provenance.m_strInstruction) {
        // 描述文件自填指令不能覆盖已核验 provenance；显式冲突与其它身份冲突一样拒绝。
        fnBindingMismatch("instruction");
    }
    if (provenance.m_strOperatorId.empty() || provenance.m_strRobotId.empty()) {
        vecGaps.push_back("provenance_operator_or_robot_missing");
    }
    if (provenance.m_strInstruction.empty()) {
        vecGaps.push_back("provenance_instruction_missing");
    }

    const bool bTrustedSuccess =
        provenance.m_strOutcome == "success" &&
        provenance.m_strOutcomeSource == "operator" &&
        provenance.m_bMarkedByMatchesOperator &&
        provenance.m_bMarkedAtNotBeforeStartedAt;
    const bool bTrustedFailure =
        provenance.m_strOutcome == "failure" &&
        provenance.m_strOutcomeSource == "operator" &&
        provenance.m_bMarkedByMatchesOperator &&
        provenance.m_bMarkedAtNotBeforeStartedAt;
    if (!provenance.m_bMarkedByMatchesOperator) {
        fnReason("outcome_marked_by_mismatch");
    }
    if (!provenance.m_bMarkedAtNotBeforeStartedAt) {
        fnReason("marked_at_before_started_at");
    }
    if (!provenance.m_bControlTrusted) {
        fnReason("control_evidence_untrusted");
    }
    if (!provenance.m_strOperatorId.empty() &&
        !provenance.m_strRobotId.empty()) {
        // 缺实际归属时保留数据但仍然不能合格。
    } else {
        fnReason("operator_or_robot_missing");
    }
    if (provenance.m_strInstruction.empty()) {
        fnReason("instruction_missing");
    }

    std::string strQualification = "pending";
    if (bTrustedFailure) {
        strQualification = "excluded";
        fnReason("task_failure");
    } else if (provenance.m_bControlTrusted && !provenance.m_bTeleopOnly) {
        strQualification = "excluded";
        fnReason("non_teleop");
    } else if (!bTrustedSuccess) {
        fnReason("outcome_untrusted");
    }
    if (!raw.m_bDelivered) {
        fnReason("raw_not_delivered");
    }

    const bool bHasDerived = findObjectField(jsDoc, "derived") != nullptr;
    EpisodeResolution derived;
    std::string strReviewEligibility = "pending_evidence";
    Json jsAdmission = {{"eligible", false},
                        {"reasons", Json::array({"conversion_pending"})}};
    Json jsTrainingCheck = {{"status", "not_checked"}};
    bool bAnnotationMatches = false;
    bool bTrainingEvidenceMatches = false;
    std::uint64_t u64DerivedVersion = 0;
    if (bHasDerived) {
        derived = resolveInventoryEpisode(source, refTop, jsDoc, guardRefs);
        vecGaps.insert(vecGaps.end(), derived.m_vecGaps.begin(), derived.m_vecGaps.end());
        u64DerivedVersion = derived.m_u64DerivedVersion;
        if (!derived.m_bSelectionReady) {
            fnReason("conversion_unverified");
        } else {
            strReviewEligibility = derived.m_strReviewEligibility;
            if (derived.m_bQualityFlowPresent) {
                jsAdmission = workflow::admission(derived.m_jsQualityFlow);
                const std::string strState =
                    stringOf(derived.m_jsQualityFlow, "state");
                const std::string strMachine =
                    stringOf(derived.m_jsQualityFlow, "machine_decision");
                const Json jsReview =
                    derived.m_jsQualityFlow.value("review", Json::object());
                const std::string strReviewDecision =
                    jsReview.is_object() ? stringOf(jsReview, "decision")
                                         : std::string();
                bAnnotationMatches =
                    derived.m_jsQualityFlow.value("annotation_version",
                                                  std::uint64_t{0}) ==
                    derived.m_u64DerivedVersion;
                if (!bAnnotationMatches) {
                    // 旧标注版本的质检/审核结论不能用来认定当前 episode 已拒绝或合格；
                    // 保守保持 pending，由重新质检/重新登记处理。
                    strReviewEligibility = "pending_evidence";
                    fnReason("annotation_version_mismatch");
                    if (strQualification != "excluded") {
                        fnReason("quality_flow_annotation_version_mismatch");
                    }
                } else if (strQualification != "excluded") {
                    if (strState == "QUARANTINED" ||
                        strReviewDecision == "REJECT_DATA") {
                        strQualification = "rejected";
                        fnReason("review_reject_data");
                    } else if (strMachine == "REJECT") {
                        strQualification = "rejected";
                        fnReason("qc_reject");
                    } else if (strReviewEligibility == "approved") {
                        const Json jsTraining = derived.m_jsQualityFlow.value(
                            "training_evidence", Json::object());
                        jsTrainingCheck = {{"status", "checked"}};
                        bTrainingEvidenceMatches = jsTraining.is_object() &&
                                                   !jsTraining.empty();
                        if (!bTrainingEvidenceMatches) {
                            fnReason("training_evidence_missing");
                        } else {
                            const bool bInstruction =
                                stringOf(jsTraining, "instruction") ==
                                provenance.m_strInstruction;
                            const bool bRobot =
                                stringOf(jsTraining, "robot_id") ==
                                provenance.m_strRobotId;
                            const bool bGroup =
                                stringOf(jsTraining, "task_id") == strTaskId &&
                                stringOf(jsTraining, "scene_id") == strSceneId &&
                                stringOf(jsTraining, "collection_batch_id") ==
                                    strBatchId;
                            jsTrainingCheck["instruction_matches"] = bInstruction;
                            jsTrainingCheck["robot_matches"] = bRobot;
                            jsTrainingCheck["task_scene_batch_matches"] = bGroup;
                            if (!bInstruction) {
                                fnReason("training_evidence_instruction_mismatch");
                            }
                            if (!bRobot) {
                                fnReason("training_evidence_robot_mismatch");
                            }
                            if (!bGroup) {
                                fnReason("training_evidence_group_mismatch");
                            }
                            bTrainingEvidenceMatches =
                                bInstruction && bRobot && bGroup;
                        }
                        if (!jsAdmission.value("eligible", false)) {
                            fnReason("admission_not_eligible");
                        }
                    } else {
                        fnReason("quality_" + strReviewEligibility);
                    }
                }
            } else {
                fnReason("quality_flow_missing");
            }
        }
    } else {
        fnReason("conversion_pending");
    }

    const bool bFactsQualified =
        raw.m_bDelivered && bTrustedSuccess &&
        provenance.m_bControlTrusted && provenance.m_bTeleopOnly &&
        !provenance.m_strOperatorId.empty() &&
        !provenance.m_strRobotId.empty() &&
        !provenance.m_strInstruction.empty() &&
        strQualification != "excluded" && strQualification != "rejected";
    if (bFactsQualified && bHasDerived && derived.m_bSelectionReady &&
        strReviewEligibility == "approved" &&
        jsAdmission.value("eligible", false) && bAnnotationMatches &&
        bTrainingEvidenceMatches) {
        // 合格前再核对实际派生数据文件；原文 pin 存在但文件损坏/不可读时保持 pending。
        std::string strDerivedReason;
        if (verifyCollectionDerivedData(source, derived, vecGaps, strDerivedReason)) {
            strQualification = "qualified";
            vecReasons.clear();
        } else {
            fnReason(strDerivedReason);
        }
    }

    Json jsDerivedOut = nullptr;
    if (derived.m_bSelectionReady && derived.m_jsSelection.is_object()) {
        jsDerivedOut = derived.m_jsSelection.value("derived", Json(nullptr));
    }
    Json jsReviewBasis = derived.m_jsReviewBasis.is_object()
                             ? derived.m_jsReviewBasis
                             : Json::object();
    const bool bVerified = strQualification == "qualified";
    const std::string strVerificationStatus =
        bVerified ? "verified" : (raw.m_bDelivered ? "partial" : "unverified");
    PreparedEvidence prepared;
    prepared.m_bOk = true;
    prepared.m_nStatus = 200;
    prepared.m_jsRecord = {
        {"schema_version", 1},
        {"kind", "collection_episode"},
        {"artifact", typedObservedRef(refTop, jsTopArtifact)},
        {"episode_id", strEpisodeId},
        {"task_id", strTaskId},
        {"scene_id", strSceneId},
        {"collection_batch_id", strBatchId},
        {"recording_status", strRecording},
        {"source_group_id",
         raw.m_bManifestVerified ? Json(raw.m_strSha256) : Json(nullptr)},
        {"collection_task_ref", jsTaskRefJson},
        {"execution_order_ref", jsOrderRefJson},
        {"operator_id", provenance.m_strOperatorId},
        {"robot_id", provenance.m_strRobotId},
        {"instruction", provenance.m_strInstruction},
        {"started_at", formatRfc3339(*optProvenanceStarted)},
        {"delivered", raw.m_bDelivered},
        {"qualification", strQualification},
        {"reason_codes", vecReasons},
        {"counts_toward_target", bVerified},
        {"original", raw.m_bManifestVerified ? raw.m_jsOriginal : Json(nullptr)},
        {"derived", jsDerivedOut},
        {"provenance_ref", refToJson(provenance.m_refProvenance)},
        {"provenance",
         {{"recording_status", provenance.m_strRecordingStatus},
          {"outcome", provenance.m_strOutcome},
          {"outcome_source", provenance.m_strOutcomeSource},
          {"marked_by", provenance.m_strMarkedBy},
          {"marked_at", provenance.m_strMarkedAt},
          {"operator_id", provenance.m_strOperatorId},
          {"robot_id", provenance.m_strRobotId},
          {"instruction", provenance.m_strInstruction},
          {"collection_task_ref", provenance.m_bHasTaskRef
                                      ? collectionFixedRefJson(
                                            "collection_task_id", provenance.m_taskRef)
                                      : Json(nullptr)},
          {"execution_order_ref", provenance.m_bHasOrderRef
                                       ? collectionFixedRefJson(
                                             "execution_order_id", provenance.m_orderRef)
                                       : Json(nullptr)},
          {"control",
           {{"trusted", provenance.m_bControlTrusted},
            {"teleop_only", provenance.m_bTeleopOnly}}}}},
        {"review_eligibility", strReviewEligibility},
        {"annotation_version",
         bHasDerived ? Json(u64DerivedVersion) : Json(nullptr)},
        {"review_basis", jsReviewBasis},
        {"admission", jsAdmission},
        {"training_evidence_check", jsTrainingCheck},
        {"declared", {{"qualification",
                       jsDoc.value("qualification", Json(nullptr))},
                      {"trusted", false}}},
        {"gaps", vecGaps},
        {"verification",
         {{"status", strVerificationStatus},
          {"byte_validation", raw.m_bBytesVerified
                                  ? "passed"
                                  : (raw.m_bDelivered ? "metadata_only"
                                                      : "not_performed")},
          {"delivered_basis", raw.m_bBytesVerified
                                  ? "raw_bytes"
                                  : (raw.m_bDelivered ? "raw_object_metadata"
                                                      : "none")}}},
    };
    prepared.m_jsGuards = buildGuards(strProject, guardRefs, source);
    return prepared;
}

// ---- feedback 实现（需要顶层字节） ----

PreparedEvidence prepareFeedbackWithBytes(const std::string &strProject, const FixedRef &refTop,
                                          const Json &jsTopArtifact,
                                          const std::string &strBytes,
                                          EvidenceReadSource &source,
                                          bool bStrictFixedPins = false) {
    Json jsInspected;
    try {
        jsInspected = inspectActiveLearningFeedback(strBytes);
    } catch (const std::exception &) {
        failEvidence(500, "internal_error", "反馈检查失败");
    }
    if (!jsInspected.is_object() || !jsInspected.contains("inspection") ||
        !jsInspected["inspection"].is_object() ||
        !jsInspected["inspection"].contains("status") ||
        !jsInspected["inspection"]["status"].is_string()) {
        failEvidence(500, "internal_error", "反馈检查结果形状非法");
    }
    const std::string strStatus =
        jsInspected["inspection"]["status"].get<std::string>();
    Json jsRaw;
    bool bRawParsed = false;
    try {
        jsRaw = parseBounded(strBytes);
        bRawParsed = true;
    } catch (const EvidenceError &) {
        bRawParsed = false;
    }

    std::vector<std::string> vecReasons;
    RequiredRefScan scan;
    scan.m_bComplete = bRawParsed;
    Json jsModelRef = nullptr;
    Json jsModelEvidenceRefs = Json::array();
    Json jsDataRef = nullptr;
    Json jsEvaluationConfigRef = nullptr;
    Json jsContextMappingRef = nullptr;
    GuardRefs guardRefs;
    guardRefs.m_bStrictFixedPins = bStrictFixedPins;
    addGuardPackage(guardRefs, refTop);
    addGuardObjectFromArtifact(guardRefs, jsTopArtifact);

    if (bRawParsed) {
        const Json *pModelRef = findObjectField(jsRaw, "model_ref");
        const ModelIdentity model =
            pModelRef != nullptr ? normalizeModelRef(*pModelRef) : ModelIdentity{};
        if (model.m_bValid) {
            jsModelRef = model.m_jsNormalized;
        } else {
            vecReasons.push_back("model_ref_unresolved");
        }
        const Json *pEvidenceRefs = findArrayField(jsRaw, "model_evidence_refs");
        if (pEvidenceRefs == nullptr ||
            !scanRefArray(*pEvidenceRefs, refTop, "model_evidence_refs", false, false, "",
                          scan, source, guardRefs)) {
            vecReasons.push_back("model_evidence_refs_missing");
        } else {
            jsModelEvidenceRefs = scan.m_jsRefs;
        }
        const Json *pDataRef = findObjectField(jsRaw, "data_ref");
        if (pDataRef == nullptr) {
            vecReasons.push_back("data_ref_missing");
        } else {
            Json jsData = *pDataRef;
            bool bHasFixed = false;
            for (const char *szField : {"members_ref", "attempts_ref", "session_evidence_ref"}) {
                const Json *pRef = findObjectField(*pDataRef, szField);
                if (pRef == nullptr) {
                    continue;
                }
                FixedRef refNested;
                std::string strReason;
                if (parseNestedRef(*pRef, refTop, refNested, strReason) &&
                    scanRefArray(Json::array({*pRef}), refTop, szField, false, false, "", scan, source, guardRefs)) {
                    bHasFixed = true;
                    jsData[szField] = refToJson(refNested);
                } else {
                    vecReasons.push_back(std::string(szField) + "_invalid");
                }
            }
            if (!bHasFixed) {
                vecReasons.push_back("data_ref_fixed_ref_missing");
            }
            jsDataRef = std::move(jsData);
        }
        const Json *pEvalRef = findObjectField(jsRaw, "evaluation_config_ref");
        if (pEvalRef == nullptr) {
            vecReasons.push_back("evaluation_config_ref_missing");
        } else {
            FixedRef refNested;
            std::string strReason;
            if (parseNestedRef(*pEvalRef, refTop, refNested, strReason) &&
                scanRefArray(Json::array({*pEvalRef}), refTop, "evaluation_config_ref", false,
                             false, "", scan, source, guardRefs)) {
                jsEvaluationConfigRef = refToJson(refNested);
            } else {
                vecReasons.push_back("evaluation_config_ref_invalid");
            }
        }
        const Json *pContextRef = findObjectField(jsRaw, "context_mapping_ref");
        if (pContextRef == nullptr) {
            vecReasons.push_back("context_mapping_ref_missing");
        } else {
            FixedRef refNested;
            std::string strReason;
            if (parseNestedRef(*pContextRef, refTop, refNested, strReason) &&
                scanRefArray(Json::array({*pContextRef}), refTop, "context_mapping_ref", false,
                             false, "", scan, source, guardRefs)) {
                jsContextMappingRef = refToJson(refNested);
            } else {
                vecReasons.push_back("context_mapping_ref_invalid");
            }
        }
        const Json *pGroups = findArrayField(jsRaw, "groups");
        if (pGroups == nullptr || pGroups->empty() ||
            pGroups->size() > kActiveLearningFeedbackMaxGroups) {
            vecReasons.push_back("groups_missing");
        } else {
            std::set<std::pair<std::string, std::string>> setGroupKeys;
            for (const Json &jsGroup : *pGroups) {
                if (!jsGroup.is_object() || !hasBoundedString(jsGroup, "task_id") ||
                    !hasBoundedString(jsGroup, "scene_id") ||
                    findObjectField(jsGroup, "sample_counts") == nullptr) {
                    vecReasons.push_back("group_task_scene_or_counts_missing");
                } else if (!setGroupKeys
                                .emplace(stringOf(jsGroup, "task_id"),
                                         stringOf(jsGroup, "scene_id"))
                                .second) {
                    // 同一任务×场景重复分组无法确定唯一评估范围，禁止计划级使用。
                    vecReasons.push_back("group_task_scene_ambiguous");
                }
                const Json *pSourceReports = findArrayField(jsGroup, "source_report_refs");
                const std::string strGapReason =
                    stringOf(jsGroup, "source_report_gap_reason");
                if (pSourceReports == nullptr ||
                    !scanRefArray(*pSourceReports, refTop, "source_report_refs", false, false,
                                  "", scan, source, guardRefs)) {
                    if (strGapReason.empty()) {
                        vecReasons.push_back("source_report_refs_missing");
                    }
                }
                const Json *pCaseRefs = findArrayField(jsGroup, "case_refs");
                const std::string strCaseGap = stringOf(jsGroup, "case_gap_reason");
                if (pCaseRefs == nullptr ||
                    !scanRefArray(*pCaseRefs, refTop, "case_refs", true, true, strCaseGap,
                                  scan, source, guardRefs)) {
                    if (strCaseGap.empty()) {
                        vecReasons.push_back("case_refs_missing");
                    }
                }
            }
        }
    } else {
        vecReasons.push_back("feedback_json_unreadable");
    }

    const std::string strDatasetRole = stringOf(jsRaw, "dataset_role");
    if (strStatus == "audit_only" || strDatasetRole == "independent_test") {
        vecReasons.push_back("dataset_role_independent_test");
    } else if (strStatus != "unverified") {
        vecReasons.push_back("inspection_status_" + strStatus);
    }
    if (strDatasetRole != "validation" && strDatasetRole != "diagnostic") {
        vecReasons.push_back("dataset_role_not_plannable");
    }
    if (!scan.m_bComplete) {
        vecReasons.push_back("required_nested_ref_incomplete");
    }
    const bool bPlannable = vecReasons.empty();

    Json jsFeedback = jsInspected.value("feedback", Json::object());
    if (!jsFeedback.is_object()) {
        jsFeedback = Json::object();
    }
    if (bRawParsed) {
        jsFeedback["model_ref"] = jsModelRef;
        jsFeedback["model_evidence_refs"] = std::move(jsModelEvidenceRefs);
        jsFeedback["data_ref"] = std::move(jsDataRef);
        jsFeedback["evaluation_config_ref"] = std::move(jsEvaluationConfigRef);
        jsFeedback["context_mapping_ref"] = jsContextMappingRef;
    }

    PreparedEvidence prepared;
    prepared.m_bOk = true;
    prepared.m_nStatus = 200;
    prepared.m_jsRecord = {
        {"schema_version", 1},
        {"kind", "feedback"},
        {"artifact", jsTopArtifact.is_object() ? jsTopArtifact
                                               : normalizedRef(refTop, Json::object())},
        {"inspection", jsInspected["inspection"]},
        {"feedback", std::move(jsFeedback)},
        {"groups", jsInspected.value("groups", Json::array())},
        {"context_mapping_ref", jsContextMappingRef},
        {"nested_refs", std::move(scan.m_jsRefs)},
        {"gaps", jsInspected.value("gaps", Json::array())},
        {"exclusions", jsInspected.value("exclusions", Json::array())},
        {"plannable", bPlannable},
        {"plannable_reasons", vecReasons},
        {"verification", {{"status", strDatasetRole == "independent_test" ? "audit_only"
                                                                          : "unverified"},
                          {"nested_ref_resolution",
                           scan.m_bComplete ? "bytes_verified" : "incomplete"},
                          {"byte_validation", "passed"}}},
        {"comparability", "not_evaluated"},
        {"authority", "not_verified"}};
    prepared.m_jsGuards = buildGuards(strProject, guardRefs, source);
    return prepared;
}

// ---- 类型化结果（record:annotation/quality/training/validation） ----
//
// 这四类结果是外部提交的“已报告结果”，不是服务端质检、训练或验证结论：
//   - 只登记固定文件字节与其中显式声明的字段；不从快照成员推断消费，不从缺失推断未消费。
//   - annotation/quality 的 episode 关联按固定文件归一化，供工作流与确认名单逐项比对。
//   - quality 的 PASS/APPROVE 不改变服务端现有质量状态，也不表示当前训练就绪。
//   - training 的 data_usage 只作为报告的使用声明，不独立核验训练运行。
//   - validation 复用反馈观察器做形状/角色检查，保持 not_evaluated 可比性与独立测试审计。

constexpr std::size_t kTypedTrainingMaxItems = 10000;
constexpr std::size_t kTypedTrainingMaxRoles = 5;

struct TypedRecordCommon {
    std::string m_strResultType;
    std::string m_strResultId;
    std::uint64_t m_u64Revision = 0;
    std::string m_strPlanId;
    std::uint64_t m_u64PlanRevision = 0;
    std::string m_strTaskId;
    std::string m_strSceneId;
    std::string m_strProducedBy;
    std::string m_strProducerVersion;
    std::string m_strProducedAt;
};

struct TypedAnnotationIdentity {
    std::string m_strEpisodeId;
    std::string m_strPackageId;
    std::uint64_t m_u64EpisodeIndex = 0;
    std::uint64_t m_u64AnnotationVersion = 0;
    std::string m_strAnnotationDigest;
};

struct TypedNestedDoc {
    FixedRef m_ref;
    std::string m_strBytes;
    Json m_jsDoc = Json::object();
    Json m_jsArtifact = Json::object();
};

bool hasSchemaVersionOne(const Json &jsObject) {
    if (!jsObject.is_object()) {
        return false;
    }
    const auto iterSchema = jsObject.find("schema_version");
    return iterSchema != jsObject.end() && isUint(*iterSchema) &&
           asUint(*iterSchema) == 1;
}

std::string requiredTypedString(const Json &jsObject, const char *szKey,
                                const std::string &strCode,
                                const std::string &strMessage) {
    const std::string strValue = stringOf(jsObject, szKey);
    if (strValue.empty() || strValue.size() > kActiveLearningEvidenceMaxStringBytes) {
        failEvidence(422, strCode, strMessage);
    }
    return strValue;
}

std::uint64_t requiredTypedUint(const Json &jsObject, const char *szKey, bool bPositive,
                                const std::string &strCode,
                                const std::string &strMessage) {
    if (!jsObject.is_object()) {
        failEvidence(422, strCode, strMessage);
    }
    const auto iterField = jsObject.find(szKey);
    if (iterField == jsObject.end() || !isUint(*iterField) ||
        (bPositive && asUint(*iterField) == 0)) {
        failEvidence(422, strCode, strMessage);
    }
    return asUint(*iterField);
}

std::string requiredTypedTime(const Json &jsObject, const char *szKey,
                              const std::string &strCode,
                              const std::string &strMessage) {
    const std::string strValue = requiredTypedString(jsObject, szKey, strCode, strMessage);
    if (!parseRfc3339(strValue).has_value()) {
        failEvidence(422, strCode, strMessage);
    }
    return strValue;
}

TypedRecordCommon parseTypedRecordCommon(const Json &jsTop,
                                         const std::string &strExpectedType) {
    if (!hasSchemaVersionOne(jsTop)) {
        failEvidence(422, "record_schema_unsupported", "记录文件必须是 schema_version=1");
    }
    TypedRecordCommon common;
    common.m_strResultType = stringOf(jsTop, "result_type");
    if (common.m_strResultType != strExpectedType) {
        failEvidence(422, "record_result_type_mismatch",
                     "result_type 必须等于请求结果子类型");
    }
    common.m_strResultId =
        requiredTypedString(jsTop, "result_id", "record_identity_missing",
                            "记录缺少 result_id");
    common.m_u64Revision =
        requiredTypedUint(jsTop, "revision", true, "record_revision_invalid",
                          "记录 revision 必须是正整数");
    common.m_strPlanId =
        requiredTypedString(jsTop, "plan_id", "record_identity_missing",
                            "记录缺少 plan_id");
    common.m_u64PlanRevision =
        requiredTypedUint(jsTop, "plan_revision", true, "record_revision_invalid",
                          "记录 plan_revision 必须是正整数");
    common.m_strTaskId = requiredTypedString(jsTop, "task_id", "record_group_missing",
                                             "记录缺少 task_id");
    common.m_strSceneId = requiredTypedString(jsTop, "scene_id", "record_group_missing",
                                              "记录缺少 scene_id");
    common.m_strProducedBy =
        requiredTypedString(jsTop, "produced_by", "record_identity_missing",
                            "记录缺少 produced_by");
    common.m_strProducerVersion =
        requiredTypedString(jsTop, "producer_version", "record_identity_missing",
                            "记录缺少 producer_version");
    common.m_strProducedAt =
        requiredTypedTime(jsTop, "produced_at", "record_produced_at_invalid",
                          "produced_at 必须是带时区的 RFC 3339");
    return common;
}

TypedNestedDoc readTypedNestedDoc(EvidenceReadSource &source, const FixedRef &refBase,
                                  const Json &jsParent, const char *szField,
                                  GuardRefs &guardRefs) {
    const Json *pRef = findObjectField(jsParent, szField);
    if (pRef == nullptr) {
        failEvidence(422, std::string("record_") + szField + "_missing",
                     std::string("类型化记录缺少固定引用 ") + szField);
    }
    TypedNestedDoc doc;
    std::string strReason;
    if (!parseNestedRef(*pRef, refBase, doc.m_ref, strReason)) {
        failEvidence(422, std::string("record_") + szField + "_invalid",
                     std::string("类型化固定引用无效：") + strReason);
    }
    std::string strCode;
    std::string strMessage;
    EvidenceReadStatus eStatus = EvidenceReadStatus::kOk;
    if (!source.readArtifact(refToJson(doc.m_ref), doc.m_strBytes, doc.m_jsArtifact, strCode,
                             strMessage, eStatus)) {
        const int nStatus =
            eStatus == EvidenceReadStatus::kOk ? 422 : static_cast<int>(eStatus);
        failEvidence(nStatus == 200 ? 422 : nStatus,
                     strCode.empty() ? "record_nested_artifact_unavailable" : strCode,
                     strMessage.empty() ? "类型化固定证据不可读取" : strMessage);
    }
    addGuardPackage(guardRefs, doc.m_ref);
    addGuardObjectFromArtifact(guardRefs, doc.m_jsArtifact);
    doc.m_jsDoc = parseBounded(doc.m_strBytes);
    return doc;
}

TypedAnnotationIdentity parseTypedAnnotationIdentity(const Json &jsDoc,
                                                     const std::string &strWhere) {
    if (!hasSchemaVersionOne(jsDoc)) {
        failEvidence(422, strWhere + "_schema_unsupported",
                     strWhere + " 必须是 schema_version=1");
    }
    TypedAnnotationIdentity identity;
    identity.m_strEpisodeId =
        requiredTypedString(jsDoc, "episode_id", strWhere + "_episode_missing",
                            strWhere + " 缺少 episode_id");
    identity.m_strPackageId = stringOf(jsDoc, "package_id");
    if (!isPackageId(identity.m_strPackageId)) {
        failEvidence(422, strWhere + "_package_invalid",
                     strWhere + " 的 package_id 必须是 32 位小写十六进制");
    }
    identity.m_u64EpisodeIndex =
        requiredTypedUint(jsDoc, "episode_index", false, strWhere + "_episode_index_invalid",
                          strWhere + " 的 episode_index 必须是非负整数");
    identity.m_u64AnnotationVersion =
        requiredTypedUint(jsDoc, "annotation_version", true,
                          strWhere + "_version_invalid",
                          strWhere + " 的 annotation_version 必须是正整数");
    identity.m_strAnnotationDigest = stringOf(jsDoc, "annotation_digest");
    if (!isSha256(identity.m_strAnnotationDigest)) {
        failEvidence(422, strWhere + "_digest_invalid",
                     strWhere + " 的 annotation_digest 必须是 64 位小写十六进制");
    }
    return identity;
}

bool sameAnnotationIdentity(const TypedAnnotationIdentity &left,
                            const TypedAnnotationIdentity &right) {
    return left.m_strEpisodeId == right.m_strEpisodeId &&
           left.m_strPackageId == right.m_strPackageId &&
           left.m_u64EpisodeIndex == right.m_u64EpisodeIndex &&
           left.m_u64AnnotationVersion == right.m_u64AnnotationVersion &&
           left.m_strAnnotationDigest == right.m_strAnnotationDigest;
}

// 标注/质量文件的包身份可解析时必须是对应项目内的 PUBLISHED 版本；不可解析时只登记
// “未解析”，不声称已发布。实际名单归属仍由工作流按固定 association 逐项核对。
Json verifyTypedPackageIdentity(EvidenceReadSource &source,
                                const TypedAnnotationIdentity &identity,
                                GuardRefs &guardRefs, std::vector<std::string> &vecGaps,
                                const std::string &strGapPrefix) {
    Json jsVersion;
    std::string strError;
    if (!source.readVersion(identity.m_strPackageId, identity.m_u64AnnotationVersion,
                            jsVersion, strError)) {
        vecGaps.push_back(strGapPrefix + "_version_unresolved");
        return {{"resolution", "unresolved"},
                {"package_id", identity.m_strPackageId},
                {"version", identity.m_u64AnnotationVersion},
                {"reason", strError}};
    }
    if (!jsVersion.is_object() ||
        stringOf(jsVersion, "package_id") != identity.m_strPackageId ||
        jsVersion.value("version", std::uint64_t{0}) != identity.m_u64AnnotationVersion) {
        failEvidence(422, strGapPrefix + "_version_mismatch",
                     "标注包身份与已登记版本不一致");
    }
    const std::string strState = stringOf(jsVersion, "state");
    const std::string strManifestDigest = stringOf(jsVersion, "manifest_digest");
    if (strState != "PUBLISHED" || !isSha256(strManifestDigest)) {
        failEvidence(422, strGapPrefix + "_not_published",
                     "标注包版本必须已发布且带清单摘要");
    }
    FixedRef ref;
    ref.m_strPackageId = identity.m_strPackageId;
    ref.m_u64Version = identity.m_u64AnnotationVersion;
    ref.m_strManifestDigest = strManifestDigest;
    addGuardPackage(guardRefs, ref);
    return {{"resolution", "published"},
            {"package_id", identity.m_strPackageId},
            {"version", identity.m_u64AnnotationVersion},
            {"state", strState},
            {"manifest_digest", strManifestDigest}};
}

Json typedRecordBase(const TypedRecordCommon &common, const FixedRef &refTop,
                     const Json &jsTopArtifact) {
    return {{"schema_version", 1},
            {"kind", "record"},
            {"result_type", common.m_strResultType},
            {"result_id", common.m_strResultId},
            {"revision", common.m_u64Revision},
            {"plan_id", common.m_strPlanId},
            {"plan_revision", common.m_u64PlanRevision},
            {"produced_by", common.m_strProducedBy},
            {"producer_version", common.m_strProducerVersion},
            {"produced_at", common.m_strProducedAt},
            {"task_id", common.m_strTaskId},
            {"scene_id", common.m_strSceneId},
            {"group",
             {{"task_id", common.m_strTaskId}, {"scene_id", common.m_strSceneId}}},
            {"artifact", typedObservedRef(refTop, jsTopArtifact)},
            {"authority", "reported"},
            {"verification",
             {{"status", "unverified"},
              {"basis", "reported_fixed_file"},
              {"byte_validation", "passed"}}},
            {"gaps", Json::array()}};
}

PreparedEvidence finishTypedPrepared(const std::string &strProject, Json jsRecord,
                                     GuardRefs &guardRefs, EvidenceReadSource &source) {
    PreparedEvidence prepared;
    prepared.m_bOk = true;
    prepared.m_nStatus = 200;
    prepared.m_jsRecord = std::move(jsRecord);
    prepared.m_jsGuards = buildGuards(strProject, guardRefs, source);
    return prepared;
}

// 两个 guard 快照按条目键取并集；同键异投影说明准备期间读取不一致，只能 complete=false。
// 这样 validation 复用反馈解析器的嵌套引用 guard 不会丢失，也不会用重新读取替换快照。
Json mergeGuardArrays(const Json &left, const Json &right, const char *szField,
                      const std::function<std::string(const Json &)> &fnKey,
                      const std::function<bool(const Json &, const Json &)> &fnSame,
                      bool &bComplete) {
    std::map<std::string, Json> mapEntries;
    for (const Json *pGuards : {&left, &right}) {
        if (!pGuards->is_object()) {
            bComplete = false;
            continue;
        }
        const auto iterField = pGuards->find(szField);
        if (iterField == pGuards->end() || !iterField->is_array()) {
            bComplete = false;
            continue;
        }
        for (const Json &jsEntry : *iterField) {
            if (!jsEntry.is_object()) {
                bComplete = false;
                continue;
            }
            const std::string strKey = fnKey(jsEntry);
            if (strKey.empty()) {
                bComplete = false;
                continue;
            }
            const auto [iterExisting, bInserted] = mapEntries.emplace(strKey, jsEntry);
            if (!bInserted && !fnSame(iterExisting->second, jsEntry)) {
                bComplete = false;
            }
        }
    }
    Json jsOut = Json::array();
    for (const auto &pairEntry : mapEntries) {
        jsOut.push_back(pairEntry.second);
    }
    return jsOut;
}

Json mergeEvidenceGuards(const std::string &strProject, const Json &left,
                         const Json &right) {
    bool bComplete = true;
    for (const Json *pGuards : {&left, &right}) {
        if (!pGuards->is_object()) {
            bComplete = false;
            continue;
        }
        const auto iterSchema = pGuards->find("schema_version");
        if (stringOf(*pGuards, "project_id") != strProject ||
            iterSchema == pGuards->end() || !isUint(*iterSchema) ||
            asUint(*iterSchema) != 1 || !pGuards->value("complete", false)) {
            bComplete = false;
        }
    }
    const auto fnPackageKey = [](const Json &jsEntry) {
        const std::string strPackageId = stringOf(jsEntry, "package_id");
        if (strPackageId.empty()) {
            return std::string();
        }
        return strPackageId + "#" +
               std::to_string(jsEntry.value("version", std::uint64_t{0}));
    };
    const auto fnObjectKey = [](const Json &jsEntry) { return stringOf(jsEntry, "blob_id"); };
    const auto fnQualityKey = [](const Json &jsEntry) {
        const std::string strPackageId = stringOf(jsEntry, "package_id");
        if (strPackageId.empty()) {
            return std::string();
        }
        return strPackageId + "#" +
               std::to_string(jsEntry.value("episode_index", std::uint64_t{0}));
    };
    const auto fnSplitKey = [](const Json &jsEntry) {
        const std::string strKind = stringOf(jsEntry, "kind");
        const std::string strKey = stringOf(jsEntry, "key");
        if (strKind.empty() || strKey.empty()) {
            return std::string();
        }
        return strKind + "#" + strKey;
    };
    const auto fnSameJson = [](const Json &leftEntry, const Json &rightEntry) {
        return canonicalJson(leftEntry) == canonicalJson(rightEntry);
    };
    // 同一 blob 可能通过不同观测路径被别名引用；guard 身份按 blob_id，路径不构成冲突。
    const auto fnSameObject = [](const Json &leftEntry, const Json &rightEntry) {
        Json jsLeft = leftEntry;
        Json jsRight = rightEntry;
        jsLeft.erase("path");
        jsRight.erase("path");
        return canonicalJson(jsLeft) == canonicalJson(jsRight);
    };
    Json jsPackages =
        mergeGuardArrays(left, right, "packages", fnPackageKey, fnSameJson, bComplete);
    Json jsObjects =
        mergeGuardArrays(left, right, "objects", fnObjectKey, fnSameObject, bComplete);
    Json jsQuality =
        mergeGuardArrays(left, right, "quality", fnQualityKey, fnSameJson, bComplete);
    Json jsSplits =
        mergeGuardArrays(left, right, "splits", fnSplitKey, fnSameJson, bComplete);
    Json jsOut = {{"schema_version", 1},
                  {"project_id", strProject},
                  {"complete", bComplete},
                  {"packages", std::move(jsPackages)},
                  {"objects", std::move(jsObjects)},
                  {"quality", std::move(jsQuality)},
                  {"splits", std::move(jsSplits)}};
    if ((left.is_object() && left.value("strict_fixed_pins", false)) ||
        (right.is_object() && right.value("strict_fixed_pins", false))) {
        jsOut["strict_fixed_pins"] = true;
    }
    return jsOut;
}

PreparedEvidence prepareTypedAnnotationRecord(const std::string &strProject,
                                              const FixedRef &refTop,
                                              const Json &jsTop,
                                              const Json &jsTopArtifact,
                                              EvidenceReadSource &source) {
    const TypedRecordCommon common = parseTypedRecordCommon(jsTop, "annotation");
    const std::string strEpisodeId =
        requiredTypedString(jsTop, "episode_id", "annotation_episode_missing",
                            "标注结果缺少 episode_id");
    GuardRefs guardRefs;
    guardRefs.m_bStrictFixedPins = true;
    addGuardPackage(guardRefs, refTop);
    addGuardObjectFromArtifact(guardRefs, jsTopArtifact);

    const TypedNestedDoc annotation =
        readTypedNestedDoc(source, refTop, jsTop, "annotation_ref", guardRefs);
    const TypedAnnotationIdentity identity =
        parseTypedAnnotationIdentity(annotation.m_jsDoc, "annotation");
    if (identity.m_strEpisodeId != strEpisodeId) {
        failEvidence(422, "annotation_episode_mismatch",
                     "结果 episode_id 与固定标注文件不一致");
    }
    const std::string strSubmittedBy =
        requiredTypedString(annotation.m_jsDoc, "submitted_by", "annotation_submitter_missing",
                            "标注文件缺少 submitted_by");
    const std::string strSubmittedAt =
        requiredTypedTime(annotation.m_jsDoc, "submitted_at", "annotation_submitted_at_invalid",
                          "标注文件 submitted_at 必须是带时区的 RFC 3339");

    std::vector<std::string> vecGaps;
    const Json jsPackageIdentity =
        verifyTypedPackageIdentity(source, identity, guardRefs, vecGaps, "annotation_package");

    Json jsRecord = typedRecordBase(common, refTop, jsTopArtifact);
    jsRecord["association"] = {{"episode_id", identity.m_strEpisodeId},
                               {"package_id", identity.m_strPackageId},
                               {"episode_index", identity.m_u64EpisodeIndex}};
    jsRecord["annotation_ref"] = typedObservedRef(annotation.m_ref, annotation.m_jsArtifact);
    jsRecord["annotation"] = {
        {"schema_version", 1},
        {"episode_id", identity.m_strEpisodeId},
        {"package_id", identity.m_strPackageId},
        {"episode_index", identity.m_u64EpisodeIndex},
        {"annotation_version", identity.m_u64AnnotationVersion},
        {"annotation_digest", identity.m_strAnnotationDigest},
        {"submitted_by", strSubmittedBy},
        {"submitted_at", strSubmittedAt},
        {"authority", "reported_external_submission"},
        {"qc_status", "not_evaluated"},
        {"review_status", "not_evaluated"},
        {"package_identity", jsPackageIdentity}};
    jsRecord["gaps"] = vecGaps;
    return finishTypedPrepared(strProject, std::move(jsRecord), guardRefs, source);
}

PreparedEvidence prepareTypedQualityRecord(const std::string &strProject,
                                           const FixedRef &refTop, const Json &jsTop,
                                           const Json &jsTopArtifact,
                                           EvidenceReadSource &source) {
    const TypedRecordCommon common = parseTypedRecordCommon(jsTop, "quality");
    const std::string strEpisodeId =
        requiredTypedString(jsTop, "episode_id", "quality_episode_missing",
                            "质量结果缺少 episode_id");
    GuardRefs guardRefs;
    guardRefs.m_bStrictFixedPins = true;
    addGuardPackage(guardRefs, refTop);
    addGuardObjectFromArtifact(guardRefs, jsTopArtifact);

    const TypedNestedDoc qc =
        readTypedNestedDoc(source, refTop, jsTop, "qc_ref", guardRefs);
    const TypedNestedDoc review =
        readTypedNestedDoc(source, refTop, jsTop, "review_ref", guardRefs);
    const TypedAnnotationIdentity qcIdentity =
        parseTypedAnnotationIdentity(qc.m_jsDoc, "quality_qc");
    const TypedAnnotationIdentity reviewIdentity =
        parseTypedAnnotationIdentity(review.m_jsDoc, "quality_review");
    if (!sameAnnotationIdentity(qcIdentity, reviewIdentity)) {
        failEvidence(422, "quality_identity_mismatch",
                     "QC 与审核文件的 episode/包/标注版本/摘要必须一致");
    }
    if (qcIdentity.m_strEpisodeId != strEpisodeId) {
        failEvidence(422, "quality_episode_mismatch",
                     "结果 episode_id 与固定质量文件不一致");
    }

    const std::string strQcDecision = stringOf(qc.m_jsDoc, "decision");
    if (strQcDecision != "PASS" && strQcDecision != "REJECT") {
        failEvidence(422, "quality_qc_decision_invalid", "QC decision 必须是 PASS/REJECT");
    }
    const std::string strReviewDecision = stringOf(review.m_jsDoc, "decision");
    if (strReviewDecision != "APPROVE" && strReviewDecision != "REJECT") {
        failEvidence(422, "quality_review_decision_invalid",
                     "审核 decision 必须是 APPROVE/REJECT");
    }
    const std::string strReviewedBy =
        requiredTypedString(review.m_jsDoc, "reviewed_by", "quality_reviewer_missing",
                            "审核文件缺少 reviewed_by");
    const std::string strReviewedAt =
        requiredTypedTime(review.m_jsDoc, "reviewed_at", "quality_reviewed_at_invalid",
                          "审核文件 reviewed_at 必须是带时区的 RFC 3339");
    const std::string strReviewQcSha = stringOf(review.m_jsDoc, "qc_sha256");
    if (!isSha256(strReviewQcSha) || strReviewQcSha != qc.m_ref.m_strSha256 ||
        strReviewQcSha != sha256Hex(qc.m_strBytes)) {
        failEvidence(422, "quality_review_qc_sha_mismatch",
                     "审核文件 qc_sha256 必须等于实际引用 QC 文件摘要");
    }

    std::vector<std::string> vecGaps;
    const Json jsPackageIdentity = verifyTypedPackageIdentity(
        source, qcIdentity, guardRefs, vecGaps, "quality_package");

    Json jsRecord = typedRecordBase(common, refTop, jsTopArtifact);
    jsRecord["association"] = {{"episode_id", qcIdentity.m_strEpisodeId},
                               {"package_id", qcIdentity.m_strPackageId},
                               {"episode_index", qcIdentity.m_u64EpisodeIndex}};
    jsRecord["qc_ref"] = typedObservedRef(qc.m_ref, qc.m_jsArtifact);
    jsRecord["review_ref"] = typedObservedRef(review.m_ref, review.m_jsArtifact);
    jsRecord["quality"] = {
        {"schema_version", 1},
        {"episode_id", qcIdentity.m_strEpisodeId},
        {"package_id", qcIdentity.m_strPackageId},
        {"episode_index", qcIdentity.m_u64EpisodeIndex},
        {"annotation_version", qcIdentity.m_u64AnnotationVersion},
        {"annotation_digest", qcIdentity.m_strAnnotationDigest},
        {"qc", {{"decision", strQcDecision}}},
        {"review",
         {{"decision", strReviewDecision},
          {"reviewed_by", strReviewedBy},
          {"reviewed_at", strReviewedAt}}},
        {"reported_result",
         {{"qc_decision", strQcDecision}, {"review_decision", strReviewDecision}}},
        {"authority", "reported"},
        {"server_quality_effect", "not_applied"},
        {"current_training_ready", "not_evaluated"},
        {"package_identity", jsPackageIdentity}};
    jsRecord["gaps"] = vecGaps;
    return finishTypedPrepared(strProject, std::move(jsRecord), guardRefs, source);
}

Json parseTypedDerivedRef(const Json &jsRef, const std::string &strCode) {
    if (!jsRef.is_object() || stringOf(jsRef, "kind") != "derived_episode") {
        failEvidence(422, strCode, "episode_ref 必须是 derived_episode 引用");
    }
    const std::string strId =
        requiredTypedString(jsRef, "id", strCode, "episode_ref 缺少 id");
    const std::uint64_t u64Version =
        requiredTypedUint(jsRef, "version", true, strCode,
                          "episode_ref 的 version 必须是正整数");
    const std::uint64_t u64EpisodeIndex =
        requiredTypedUint(jsRef, "episode_index", false, strCode,
                          "episode_ref 的 episode_index 必须是非负整数");
    Json jsOut = {{"kind", "derived_episode"},
                  {"id", strId},
                  {"version", u64Version},
                  {"episode_index", u64EpisodeIndex}};
    if (jsRef.contains("digest")) {
        const std::string strDigest = stringOf(jsRef, "digest");
        if (!isSha256(strDigest)) {
            failEvidence(422, strCode, "episode_ref 的 digest 必须是 sha256");
        }
        jsOut["digest"] = strDigest;
    }
    return jsOut;
}

PreparedEvidence prepareTypedTrainingRecord(const std::string &strProject,
                                            const FixedRef &refTop, const Json &jsTop,
                                            const Json &jsTopArtifact,
                                            EvidenceReadSource &source) {
    const TypedRecordCommon common = parseTypedRecordCommon(jsTop, "training");
    GuardRefs guardRefs;
    guardRefs.m_bStrictFixedPins = true;
    addGuardPackage(guardRefs, refTop);
    addGuardObjectFromArtifact(guardRefs, jsTopArtifact);

    const TypedNestedDoc usage =
        readTypedNestedDoc(source, refTop, jsTop, "usage_ref", guardRefs);
    const Json &jsUsage = usage.m_jsDoc;
    if (!hasSchemaVersionOne(jsUsage)) {
        failEvidence(422, "training_usage_schema_unsupported",
                     "data_usage 必须是 schema_version=1");
    }
    const std::string strRunId =
        requiredTypedString(jsUsage, "run_id", "training_usage_identity_missing",
                            "data_usage 缺少 run_id");
    const std::string strAttemptId =
        requiredTypedString(jsUsage, "attempt_id", "training_usage_identity_missing",
                            "data_usage 缺少 attempt_id");
    const std::string strSnapshotId =
        requiredTypedString(jsUsage, "snapshot_id", "training_usage_identity_missing",
                            "data_usage 缺少 snapshot_id");
    if (stringOf(jsUsage, "scope") != "CHECKPOINT") {
        failEvidence(422, "training_usage_scope_invalid",
                     "data_usage scope 必须是 CHECKPOINT");
    }
    const std::uint64_t u64ThroughStep =
        requiredTypedUint(jsUsage, "through_step", false, "training_usage_through_step_invalid",
                          "data_usage through_step 必须是非负整数");
    const std::string strInventorySha = stringOf(jsUsage, "checkpoint_inventory_sha256");
    if (!isSha256(strInventorySha)) {
        failEvidence(422, "training_usage_inventory_sha_invalid",
                     "data_usage checkpoint_inventory_sha256 必须是 sha256");
    }
    const std::string strCoverage = stringOf(jsUsage, "coverage");
    if (strCoverage != "complete" && strCoverage != "partial" &&
        strCoverage != "unknown") {
        failEvidence(422, "training_usage_coverage_invalid",
                     "data_usage coverage 必须是 complete/partial/unknown");
    }
    Json jsCoverageReason = nullptr;
    if (jsUsage.contains("coverage_reason") && !jsUsage["coverage_reason"].is_null()) {
        if (!jsUsage["coverage_reason"].is_string() ||
            jsUsage["coverage_reason"].get_ref<const std::string &>().size() >
                kActiveLearningEvidenceMaxStringBytes) {
            failEvidence(422, "training_usage_coverage_reason_invalid",
                         "data_usage coverage_reason 必须是有界字符串或 null");
        }
        jsCoverageReason = jsUsage["coverage_reason"];
    }
    Json jsInheritedUsageRefs = Json::array();
    if (jsUsage.contains("inherited_usage_refs")) {
        if (!jsUsage["inherited_usage_refs"].is_array() ||
            jsUsage["inherited_usage_refs"].size() > kTypedTrainingMaxItems) {
            failEvidence(422, "training_usage_inherited_refs_invalid",
                         "data_usage inherited_usage_refs 必须是有界数组");
        }
        for (const Json &jsInherited : jsUsage["inherited_usage_refs"]) {
            if (!jsInherited.is_object() || !hasBoundedString(jsInherited, "kind")) {
                failEvidence(422, "training_usage_inherited_refs_invalid",
                             "data_usage inherited_usage_refs[] 必须是 entity_ref 对象");
            }
            const std::string strInheritedKind = stringOf(jsInherited, "kind");
            if (strInheritedKind == "checkpoint") {
                // lineage checkpoint entity_ref 的规范形状：run_id/attempt_id/step/digest，
                // 没有 id；这里只保留有界声明，不解析该继承检查点。
                if (!hasBoundedString(jsInherited, "run_id") ||
                    !hasBoundedString(jsInherited, "attempt_id") ||
                    !jsInherited.contains("step") || !isUint(jsInherited["step"]) ||
                    !isSha256(stringOf(jsInherited, "digest"))) {
                    failEvidence(422, "training_usage_inherited_refs_invalid",
                                 "data_usage 继承检查点必须含 run_id/attempt_id/step/digest");
                }
            } else if (!hasBoundedString(jsInherited, "id")) {
                failEvidence(422, "training_usage_inherited_refs_invalid",
                             "data_usage inherited_usage_refs[] 非检查点实体缺少 id");
            }
            jsInheritedUsageRefs.push_back(jsInherited);
        }
    }
    const Json *pItems = findArrayField(jsUsage, "items");
    if (pItems == nullptr || pItems->size() > kTypedTrainingMaxItems) {
        failEvidence(422, "training_usage_items_invalid",
                     "data_usage items 必须是有界数组");
    }

    Json jsBySplit = {{"train", Json::array()},
                      {"val", Json::array()},
                      {"test", Json::array()}};
    std::set<std::string> setExplicitSplits;
    for (const Json &jsItem : *pItems) {
        if (!jsItem.is_object()) {
            failEvidence(422, "training_usage_item_invalid",
                         "data_usage items[] 必须是对象");
        }
        const std::string strSplit = stringOf(jsItem, "split");
        if (strSplit != "train" && strSplit != "val" && strSplit != "test") {
            failEvidence(422, "training_usage_item_split_invalid",
                         "data_usage items[].split 必须是 train/val/test");
        }
        const std::string strItemEpisodeId = stringOf(jsItem, "episode_id");
        const Json *pEpisodeRef = findObjectField(jsItem, "episode_ref");
        if (strItemEpisodeId.empty() && pEpisodeRef == nullptr) {
            failEvidence(422, "training_usage_item_identity_missing",
                         "data_usage items[] 必须声明 episode_id 或 episode_ref");
        }
        if (!strItemEpisodeId.empty() &&
            strItemEpisodeId.size() > kActiveLearningEvidenceMaxStringBytes) {
            failEvidence(422, "training_usage_item_invalid",
                         "data_usage items[].episode_id 超过长度上限");
        }
        Json jsItemOut = {{"split", strSplit}};
        if (!strItemEpisodeId.empty()) {
            jsItemOut["episode_id"] = strItemEpisodeId;
        }
        if (pEpisodeRef != nullptr) {
            jsItemOut["episode_ref"] =
                parseTypedDerivedRef(*pEpisodeRef, "training_usage_item_episode_ref_invalid");
        }
        if (jsItem.contains("sampling_exposures")) {
            if (!isUint(jsItem["sampling_exposures"])) {
                failEvidence(422, "training_usage_item_exposures_invalid",
                             "data_usage sampling_exposures 必须是非负整数");
            }
            jsItemOut["sampling_exposures"] = asUint(jsItem["sampling_exposures"]);
        }
        Json jsRoles = Json::array();
        if (jsItem.contains("input_roles")) {
            if (!jsItem["input_roles"].is_array() || jsItem["input_roles"].empty() ||
                jsItem["input_roles"].size() > kTypedTrainingMaxRoles) {
                failEvidence(422, "training_usage_item_roles_invalid",
                             "data_usage input_roles 必须是 1..5 项数组");
            }
            std::set<std::string> setRoles;
            for (const Json &jsRole : jsItem["input_roles"]) {
                if (!jsRole.is_string()) {
                    failEvidence(422, "training_usage_item_roles_invalid",
                                 "data_usage input_roles 项必须是字符串");
                }
                const std::string strRole = jsRole.get<std::string>();
                if (strRole != "OBSERVATION" && strRole != "ACTION_TARGET" &&
                    strRole != "INSTRUCTION" && strRole != "ANNOTATION_TARGET" &&
                    strRole != "UNKNOWN") {
                    failEvidence(422, "training_usage_item_roles_invalid",
                                 "data_usage input_roles 含未知角色");
                }
                if (!setRoles.insert(strRole).second) {
                    failEvidence(422, "training_usage_item_roles_invalid",
                                 "data_usage input_roles 不得重复");
                }
                jsRoles.push_back(strRole);
            }
        }
        jsItemOut["input_roles"] = std::move(jsRoles);
        if (jsItem.contains("exclusions")) {
            if (!jsItem["exclusions"].is_array() ||
                jsItem["exclusions"].size() > kTypedTrainingMaxItems) {
                failEvidence(422, "training_usage_item_exclusions_invalid",
                             "data_usage exclusions 必须是有界数组");
            }
            for (const Json &jsExclusion : jsItem["exclusions"]) {
                if (!jsExclusion.is_object()) {
                    failEvidence(422, "training_usage_item_exclusions_invalid",
                                 "data_usage exclusions 项必须是对象");
                }
            }
            jsItemOut["exclusions"] = jsItem["exclusions"];
        }
        if (jsItem.contains("evaluation_ref") && !jsItem["evaluation_ref"].is_null()) {
            const Json &jsEvaluationRef = jsItem["evaluation_ref"];
            if (!jsEvaluationRef.is_object() ||
                stringOf(jsEvaluationRef, "kind") != "evaluation") {
                failEvidence(422, "training_usage_item_evaluation_ref_invalid",
                             "data_usage evaluation_ref 必须是 evaluation 引用或 null");
            }
            const std::string strEvaluationId =
                requiredTypedString(jsEvaluationRef, "id",
                                    "training_usage_item_evaluation_ref_invalid",
                                    "data_usage evaluation_ref 缺少 id");
            Json jsEvaluationOut = {{"kind", "evaluation"}, {"id", strEvaluationId}};
            if (jsEvaluationRef.contains("digest")) {
                const std::string strDigest = stringOf(jsEvaluationRef, "digest");
                if (!isSha256(strDigest)) {
                    failEvidence(422, "training_usage_item_evaluation_ref_invalid",
                                 "data_usage evaluation_ref.digest 必须是 sha256");
                }
                jsEvaluationOut["digest"] = strDigest;
            }
            jsItemOut["evaluation_ref"] = std::move(jsEvaluationOut);
        }
        // 训练端声明的派生字段保留原值用于追溯，但本解析器不解析窗口/标注实体，
        // 只做有界类型检查并显式标记“已报告、未解析”。
        Json jsDeclarations = Json::object();
        if (jsItem.contains("snapshot_evidence_file")) {
            const Json &jsEvidenceFile = jsItem["snapshot_evidence_file"];
            if (!(jsEvidenceFile.is_string() || jsEvidenceFile.is_object())) {
                failEvidence(422, "training_usage_item_declaration_invalid",
                             "data_usage snapshot_evidence_file 必须是字符串或对象");
            }
            if (jsEvidenceFile.is_string() &&
                (jsEvidenceFile.get_ref<const std::string &>().empty() ||
                 jsEvidenceFile.get_ref<const std::string &>().size() >
                     kActiveLearningEvidenceMaxStringBytes)) {
                failEvidence(422, "training_usage_item_declaration_invalid",
                             "data_usage snapshot_evidence_file 必须是有界非空字符串");
            }
            jsDeclarations["snapshot_evidence_file"] = jsEvidenceFile;
        }
        if (jsItem.contains("effective_windows")) {
            const Json &jsWindows = jsItem["effective_windows"];
            if (!jsWindows.is_object()) {
                failEvidence(422, "training_usage_item_declaration_invalid",
                             "data_usage effective_windows 必须是对象");
            }
            if (jsWindows.contains("source_frame_starts")) {
                const Json &jsStarts = jsWindows["source_frame_starts"];
                if (!jsStarts.is_array() ||
                    jsStarts.size() > kTypedTrainingMaxItems) {
                    failEvidence(422, "training_usage_item_declaration_invalid",
                                 "data_usage effective_windows.source_frame_starts 必须是有界数组");
                }
                for (const Json &jsStart : jsStarts) {
                    if (!jsStart.is_object() ||
                        (jsStart.contains("start") && !isUint(jsStart["start"])) ||
                        (jsStart.contains("end_inclusive") &&
                         !isUint(jsStart["end_inclusive"]))) {
                        failEvidence(422, "training_usage_item_declaration_invalid",
                                     "data_usage source_frame_starts[] 的 start/end_inclusive "
                                     "必须是非负整数");
                    }
                }
            }
            if (jsWindows.contains("horizon") && !isUint(jsWindows["horizon"])) {
                failEvidence(422, "training_usage_item_declaration_invalid",
                             "data_usage effective_windows.horizon 必须是非负整数");
            }
            jsDeclarations["effective_windows"] = jsWindows;
        }
        if (jsItem.contains("distinct_windows_consumed")) {
            if (!isUint(jsItem["distinct_windows_consumed"])) {
                failEvidence(422, "training_usage_item_declaration_invalid",
                             "data_usage distinct_windows_consumed 必须是非负整数");
            }
            jsDeclarations["distinct_windows_consumed"] =
                asUint(jsItem["distinct_windows_consumed"]);
        }
        if (jsItem.contains("annotation_ref") && !jsItem["annotation_ref"].is_null()) {
            const Json &jsAnnotationRef = jsItem["annotation_ref"];
            const std::string strKind = stringOf(jsAnnotationRef, "kind");
            const std::string strId = stringOf(jsAnnotationRef, "id");
            if (!jsAnnotationRef.is_object() ||
                (strKind != "annotation" && strKind != "qc") || !isPackageId(strId) ||
                !jsAnnotationRef.contains("version") ||
                !isUint(jsAnnotationRef["version"]) ||
                asUint(jsAnnotationRef["version"]) == 0 ||
                !jsAnnotationRef.contains("episode_index") ||
                !isUint(jsAnnotationRef["episode_index"]) ||
                !isSha256(stringOf(jsAnnotationRef, "digest"))) {
                failEvidence(422, "training_usage_item_declaration_invalid",
                             "data_usage annotation_ref 必须是完整 annotation/qc 实体引用");
            }
            jsDeclarations["annotation_ref"] = jsAnnotationRef;
        }
        jsItemOut["declarations"] = std::move(jsDeclarations);
        jsItemOut["declarations_resolution"] = "reported_not_resolved";
        jsBySplit[strSplit].push_back(std::move(jsItemOut));
        setExplicitSplits.insert(strSplit);
    }

    Json jsWithoutExplicit = Json::array();
    for (const char *szSplit : {"train", "val", "test"}) {
        if (!setExplicitSplits.contains(szSplit)) {
            jsWithoutExplicit.push_back(szSplit);
        }
    }
    Json jsExplicit = Json::array();
    for (const std::string &strSplit : setExplicitSplits) {
        jsExplicit.push_back(strSplit);
    }
    const Json jsConsumption = {
        {"reported", !pItems->empty()},
        {"by_split", std::move(jsBySplit)},
        {"splits_with_explicit_items", std::move(jsExplicit)},
        {"splits_without_explicit_items", std::move(jsWithoutExplicit)},
        {"absence_does_not_imply_unused", true},
        {"snapshot_membership_is_not_consumption", true}};

    Json jsRecord = typedRecordBase(common, refTop, jsTopArtifact);
    jsRecord["usage_ref"] = typedObservedRef(usage.m_ref, usage.m_jsArtifact);
    jsRecord["training"] = {
        {"schema_version", 1},
        {"run_id", strRunId},
        {"attempt_id", strAttemptId},
        {"snapshot_id", strSnapshotId},
        {"scope", "CHECKPOINT"},
        {"through_step", u64ThroughStep},
        {"checkpoint_inventory_sha256", strInventorySha},
        {"coverage", strCoverage},
        {"coverage_resolution", "reported_not_verified"},
        {"coverage_reason", jsCoverageReason},
        {"item_count", pItems->size()},
        {"consumption", jsConsumption},
        {"declarations", {{"inherited_usage_refs", jsInheritedUsageRefs}}},
        {"declarations_resolution", "reported_not_resolved"},
        {"authority", "reported"},
        {"run_verification", "not_independently_verified"},
        {"absence_does_not_imply_unused", true},
        {"snapshot_only_is_not_consumption", true}};
    return finishTypedPrepared(strProject, std::move(jsRecord), guardRefs, source);
}

PreparedEvidence prepareTypedValidationRecord(const std::string &strProject,
                                              const FixedRef &refTop,
                                              const Json &jsTop,
                                              const Json &jsTopArtifact,
                                              EvidenceReadSource &source) {
    const TypedRecordCommon common = parseTypedRecordCommon(jsTop, "validation");
    GuardRefs guardRefs;
    guardRefs.m_bStrictFixedPins = true;
    addGuardPackage(guardRefs, refTop);
    addGuardObjectFromArtifact(guardRefs, jsTopArtifact);

    const TypedNestedDoc feedback =
        readTypedNestedDoc(source, refTop, jsTop, "feedback_ref", guardRefs);
    // 复用完整反馈准备：实际读取反馈内全部计划级固定引用（不只是校验 JSON 形状），
    // 并把反馈解析器产出的 package/object guard 合并进本次结果快照。
    const PreparedEvidence feedbackPrepared =
        prepareFeedbackWithBytes(strProject, feedback.m_ref, feedback.m_jsArtifact,
                                 feedback.m_strBytes, source, true);
    if (!feedbackPrepared.m_bOk) {
        failEvidence(feedbackPrepared.m_nStatus,
                     feedbackPrepared.m_strCode.empty() ? "validation_feedback_invalid"
                                                        : feedbackPrepared.m_strCode,
                     feedbackPrepared.m_strMessage.empty() ? "验证反馈文件检查失败"
                                                           : feedbackPrepared.m_strMessage);
    }
    const Json &jsFeedbackRecord = feedbackPrepared.m_jsRecord;
    const Json *pInspection = findObjectField(jsFeedbackRecord, "inspection");
    if (pInspection == nullptr) {
        failEvidence(422, "validation_feedback_invalid", "验证反馈检查结果形状非法");
    }
    const std::string strStatus = stringOf(*pInspection, "status");
    if (strStatus != "unverified" && strStatus != "audit_only") {
        failEvidence(422, "validation_feedback_not_ready",
                     "验证反馈必须可读且处于 unverified 或 audit_only 状态");
    }
    const Json *pFeedback = findObjectField(jsFeedbackRecord, "feedback");
    if (pFeedback == nullptr) {
        failEvidence(422, "validation_feedback_invalid", "验证反馈缺少归一化文件字段");
    }
    const std::string strDatasetRole = stringOf(*pFeedback, "dataset_role");
    const bool bIndependentTest = strDatasetRole == "independent_test";
    // 独立测试只能以 audit_only 登记；普通验证/诊断不得被误标为审计专用。
    if (bIndependentTest != (strStatus == "audit_only")) {
        failEvidence(422, "validation_feedback_role_state_mismatch",
                     "独立测试必须为 audit_only，其他角色不得为 audit_only");
    }
    const Json *pGroups = findArrayField(jsFeedbackRecord, "groups");
    if (pGroups == nullptr || pGroups->empty()) {
        failEvidence(422, "validation_feedback_groups_missing",
                     "验证反馈必须包含报告分组");
    }
    int nMatches = 0;
    Json jsMatchedGroup;
    for (const Json &jsGroup : *pGroups) {
        if (stringOf(jsGroup, "task_id") != common.m_strTaskId ||
            stringOf(jsGroup, "scene_id") != common.m_strSceneId) {
            continue;
        }
        ++nMatches;
        jsMatchedGroup = jsGroup;
    }
    if (nMatches == 0) {
        failEvidence(422, "validation_group_mismatch",
                     "验证报告没有与结果 task_id/scene_id 对应的分组");
    }
    if (nMatches > 1) {
        failEvidence(422, "validation_group_ambiguous",
                     "验证报告的 task_id/scene_id 分组不唯一");
    }

    Json jsRecord = typedRecordBase(common, refTop, jsTopArtifact);
    jsRecord["association"] = {
        {"task_id", common.m_strTaskId}, {"scene_id", common.m_strSceneId}};
    jsRecord["feedback_ref"] = typedObservedRef(feedback.m_ref, feedback.m_jsArtifact);
    jsRecord["validation"] = {
        {"feedback", *pFeedback},
        {"feedback_ref", typedObservedRef(feedback.m_ref, feedback.m_jsArtifact)},
        {"groups", *pGroups},
        {"group", jsMatchedGroup},
        {"inspection", *pInspection},
        {"nested_refs", jsFeedbackRecord.value("nested_refs", Json::array())},
        {"feedback_gaps", jsFeedbackRecord.value("gaps", Json::array())},
        {"feedback_exclusions", jsFeedbackRecord.value("exclusions", Json::array())},
        {"feedback_plannable", jsFeedbackRecord.value("plannable", false)},
        {"feedback_plannable_reasons",
         jsFeedbackRecord.value("plannable_reasons", Json::array())},
        {"feedback_verification", jsFeedbackRecord.value("verification", Json::object())},
        {"association",
         {{"task_id", common.m_strTaskId}, {"scene_id", common.m_strSceneId}}},
        {"comparability", "not_evaluated"},
        {"authority", "reported"},
        {"independent_test_audit_only", bIndependentTest},
        {"effect_conclusion", "not_established"}};
    // 类型化 apply 响应直接暴露证据状态；独立测试必须是 audit_only。
    jsRecord["verification"] = {{"status", strStatus},
                                {"basis", "reported_fixed_file"},
                                {"byte_validation", "passed"}};
    Json jsGuards = buildGuards(strProject, guardRefs, source);
    jsGuards = mergeEvidenceGuards(strProject, jsGuards, feedbackPrepared.m_jsGuards);

    PreparedEvidence prepared;
    prepared.m_bOk = true;
    prepared.m_nStatus = 200;
    prepared.m_jsRecord = std::move(jsRecord);
    prepared.m_jsGuards = std::move(jsGuards);
    return prepared;
}

}  // namespace

PreparedEvidence prepareActiveLearningEvidenceRecord(const std::string &strProject,
                                                     const std::string &strKind,
                                                     const Json &jsArtifact,
                                                     EvidenceReadSource &source) {
    PreparedEvidence prepared;
    try {
        if (strProject.empty()) {
            failEvidence(403, "project_required", "需要当前项目");
        }
        if (strKind != "feedback" && strKind != "inventory" && strKind != "record" &&
            strKind != "collection_episode" && strKind != "record:annotation" &&
            strKind != "record:quality" && strKind != "record:training" &&
            strKind != "record:validation" &&
            strKind != "record:recollection_recheck") {
            failEvidence(400, "invalid_kind",
                         "kind 必须是 feedback/inventory/record/collection_episode/"
                         "record:annotation/record:quality/record:training/"
                         "record:validation/record:recollection_recheck");
        }
        FixedRef refTop;
        std::string strReason;
        if (!parseFixedRef(jsArtifact, refTop, strReason)) {
            failEvidence(422, "artifact_ref_invalid", "artifact 固定引用不完整：" + strReason);
        }
        std::string strBytes;
        Json jsArtifactNormalized;
        std::string strCode;
        std::string strMessage;
        EvidenceReadStatus eStatus = EvidenceReadStatus::kOk;
        if (!source.readArtifact(refToJson(refTop), strBytes, jsArtifactNormalized, strCode,
                                 strMessage, eStatus)) {
            failEvidence(static_cast<int>(eStatus) == 200 ? 422 : static_cast<int>(eStatus),
                         strCode.empty() ? "artifact_unavailable" : strCode,
                         strMessage.empty() ? "证据 artifact 不可读" : strMessage);
        }
        if (strBytes.size() > kActiveLearningEvidenceMaxArtifactBytes) {
            failEvidence(413, "request_too_large", "证据文件超过读取上限");
        }
        if (strKind == "feedback") {
            return prepareFeedbackWithBytes(strProject, refTop, jsArtifactNormalized, strBytes,
                                            source);
        }
        Json jsParsed = parseBounded(strBytes);
        if (strKind == "inventory") {
            return prepareInventory(strProject, refTop, jsParsed, jsArtifactNormalized, source);
        }
        if (strKind == "collection_episode") {
            return prepareCollectionEpisode(strProject, refTop, jsParsed, jsArtifactNormalized,
                                            source);
        }
        if (strKind == "record:annotation") {
            return prepareTypedAnnotationRecord(strProject, refTop, jsParsed,
                                                 jsArtifactNormalized, source);
        }
        if (strKind == "record:quality") {
            return prepareTypedQualityRecord(strProject, refTop, jsParsed,
                                              jsArtifactNormalized, source);
        }
        if (strKind == "record:training") {
            return prepareTypedTrainingRecord(strProject, refTop, jsParsed,
                                               jsArtifactNormalized, source);
        }
        if (strKind == "record:validation") {
            return prepareTypedValidationRecord(strProject, refTop, jsParsed,
                                                 jsArtifactNormalized, source);
        }
        if (strKind == "record:recollection_recheck") {
            return prepareRecord(strProject, refTop, jsParsed, jsArtifactNormalized, source,
                                 true);
        }
        return prepareRecord(strProject, refTop, jsParsed, jsArtifactNormalized, source);
    } catch (const EvidenceError &error) {
        prepared.m_bOk = false;
        prepared.m_nStatus = error.m_nStatus;
        prepared.m_strCode = error.m_strCode;
        prepared.m_strMessage = error.m_strMessage;
        return prepared;
    } catch (const std::exception &) {
        prepared.m_bOk = false;
        prepared.m_nStatus = 500;
        prepared.m_strCode = "internal_error";
        prepared.m_strMessage = "证据归一化失败";
        return prepared;
    }
}

bool activeLearningEvidenceGuardsCurrent(const std::string &strProject, const Json &jsGuards,
                                         EvidenceReadSource &source, std::string &strReason) {
    strReason.clear();
    try {
        if (strProject.empty() || !jsGuards.is_object() ||
            jsGuards.value("schema_version", 0) != 1 ||
            stringOf(jsGuards, "project_id") != strProject) {
            strReason = "guards_project_or_schema_mismatch";
            return false;
        }
        if (!jsGuards.value("complete", false)) {
            strReason = "guards_incomplete";
            return false;
        }
        const bool bStrictFixedPins = jsGuards.value("strict_fixed_pins", false);
        const Json *pPackages = findArrayField(jsGuards, "packages");
        const Json *pObjects = findArrayField(jsGuards, "objects");
        const Json *pQuality = findArrayField(jsGuards, "quality");
        const Json *pSplits = findArrayField(jsGuards, "splits");
        if (pPackages == nullptr || pObjects == nullptr || pQuality == nullptr ||
            pSplits == nullptr ||
            pPackages->size() > kActiveLearningEvidenceMaxGuardEntries ||
            pObjects->size() > kActiveLearningEvidenceMaxGuardEntries ||
            pQuality->size() > kActiveLearningEvidenceMaxGuardEntries ||
            pSplits->size() > kActiveLearningEvidenceMaxGuardEntries) {
            strReason = "guards_shape_invalid";
            return false;
        }
        for (const Json &jsEntry : *pPackages) {
            if (!jsEntry.is_object()) {
                strReason = "guards_package_invalid";
                return false;
            }
            const std::string strPackageId = stringOf(jsEntry, "package_id");
            const std::uint64_t u64Version = jsEntry.value("version", std::uint64_t{0});
            Json jsVersion;
            std::string strError;
            const bool bRead = source.readVersion(strPackageId, u64Version, jsVersion, strError);
            if (!bRead || !jsVersion.is_object() ||
                !jsEntry.value("present", false)) {
                strReason = "guards_package_changed";
                return false;
            }
            const std::string strState = stringOf(jsVersion, "state");
            const std::string strManifest = stringOf(jsVersion, "manifest_digest");
            if (bStrictFixedPins &&
                (!jsEntry.value("matches_expected", true) ||
                 stringOf(jsEntry, "expected_state") != "PUBLISHED" ||
                 !isSha256(stringOf(jsEntry, "expected_manifest_digest")) ||
                 strState != "PUBLISHED" ||
                 strManifest != stringOf(jsEntry, "expected_manifest_digest"))) {
                strReason = "guards_package_changed";
                return false;
            }
            if (jsEntry.value("state", Json()) != Json(strState) ||
                jsEntry.value("manifest_digest", Json()) != Json(strManifest)) {
                strReason = "guards_package_changed";
                return false;
            }
            const Json jsCore = {{"present", true},
                                 {"state", strState},
                                 {"manifest_digest", strManifest}};
            if (!guardsEntryDigestMatches(stringOf(jsEntry, "digest"), jsCore)) {
                strReason = "guards_package_changed";
                return false;
            }
        }
        for (const Json &jsEntry : *pObjects) {
            if (!jsEntry.is_object()) {
                strReason = "guards_object_invalid";
                return false;
            }
            const std::string strBlobId = stringOf(jsEntry, "blob_id");
            Json jsObject;
            bool bPresent = false;
            std::string strError;
            const bool bRead = source.readObject(strBlobId, jsObject, bPresent, strError);
            if (!bRead) {
                strReason = "guards_object_unreadable";
                return false;
            }
            const bool bEntryPresent = jsEntry.value("present", false);
            if (bEntryPresent != bPresent) {
                strReason = "guards_object_changed";
                return false;
            }
            if (!bPresent) {
                if (stringOf(jsEntry, "digest") != "absent") {
                    strReason = "guards_object_changed";
                    return false;
                }
                continue;
            }
            const std::string strState = stringOf(jsObject, "state");
            const std::string strSha = stringOf(jsObject, "sha256");
            const std::uint64_t u64Size = jsObject.value("size_bytes", std::uint64_t{0});
            if (bStrictFixedPins) {
                const std::string strExpectedSha = stringOf(jsEntry, "expected_sha256");
                const std::uint64_t u64ExpectedSize =
                    jsEntry.value("expected_size_bytes", std::uint64_t{0});
                if (!jsEntry.value("matches_expected", true) ||
                    !isSha256(strExpectedSha) || strState != "COMMITTED" ||
                    strSha != strExpectedSha || u64Size != u64ExpectedSize) {
                    strReason = "guards_object_changed";
                    return false;
                }
            }
            if (jsEntry.value("state", Json()) != Json(strState) ||
                jsEntry.value("sha256", Json()) != Json(strSha) ||
                jsEntry.value("size_bytes", Json()) != Json(u64Size) ||
                stringOf(jsEntry, "digest") !=
                    sha256Hex(canonicalJson(Json{{"present", true},
                                                 {"state", strState},
                                                 {"sha256", strSha},
                                                 {"size_bytes", u64Size}}))) {
                strReason = "guards_object_changed";
                return false;
            }
        }
        for (const Json &jsEntry : *pQuality) {
            if (!jsEntry.is_object()) {
                strReason = "guards_quality_invalid";
                return false;
            }
            const std::string strPackageId = stringOf(jsEntry, "package_id");
            const std::uint64_t u64EpisodeIndex =
                jsEntry.value("episode_index", std::uint64_t{0});
            Json jsFlow;
            bool bPresent = false;
            std::string strError;
            const bool bRead =
                source.readQualityFlow(strPackageId, u64EpisodeIndex, jsFlow, bPresent, strError);
            if (!bRead) {
                strReason = "guards_quality_unreadable";
                return false;
            }
            const bool bEntryPresent = jsEntry.value("present", false);
            if (bEntryPresent != bPresent) {
                strReason = "guards_quality_changed";
                return false;
            }
            if (!bPresent) {
                if (stringOf(jsEntry, "digest") != "absent") {
                    strReason = "guards_quality_changed";
                    return false;
                }
                continue;
            }
            if (jsEntry.value("state", Json()) != Json(stringOf(jsFlow, "state")) ||
                jsEntry.value("revision", Json()) !=
                    Json(jsFlow.value("revision", std::uint64_t{0})) ||
                stringOf(jsEntry, "digest") != sha256Hex(canonicalJson(jsFlow))) {
                strReason = "guards_quality_changed";
                return false;
            }
        }
        for (const Json &jsEntry : *pSplits) {
            if (!jsEntry.is_object()) {
                strReason = "guards_split_invalid";
                return false;
            }
            const std::string strKind = stringOf(jsEntry, "kind");
            const std::string strKey = stringOf(jsEntry, "key");
            Json jsSplit;
            bool bPresent = false;
            std::string strError;
            const bool bRead =
                source.readSplit(strKind, strKey, jsSplit, bPresent, strError);
            if (!bRead) {
                strReason = "guards_split_unreadable";
                return false;
            }
            const bool bEntryPresent = jsEntry.value("present", false);
            if (bEntryPresent != bPresent) {
                strReason = "guards_split_changed";
                return false;
            }
            if (!bPresent) {
                if (stringOf(jsEntry, "digest") != "absent") {
                    strReason = "guards_split_changed";
                    return false;
                }
                continue;
            }
            const std::string strSplit = stringOf(jsSplit, "split");
            if (jsEntry.value("split", Json()) != Json(strSplit) ||
                stringOf(jsEntry, "digest") !=
                    sha256Hex(canonicalJson(Json{{"present", true}, {"split", strSplit}}))) {
                strReason = "guards_split_changed";
                return false;
            }
        }
        return true;
    } catch (const std::exception &) {
        strReason = "guards_check_failed";
        return false;
    }
}


namespace {

EngineResult evidenceError(int nStatus, const std::string &strCode,
                           const std::string &strMessage) {
    EngineResult result{nStatus, {{"error", {{"code", strCode}, {"message", strMessage}}}}};
    result.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
    return result;
}

// 用捕获 this 的 lambda 适配引擎私有读取；纯逻辑仍只看到 EvidenceReadSource。
class LambdaEvidenceReadSource final : public EvidenceReadSource {
public:
    std::function<bool(const Json &, std::string &, Json &, std::string &, std::string &,
                       EvidenceReadStatus &)>
        m_fnArtifact;
    std::function<bool(const std::string &, std::uint64_t, Json &, std::string &)>
        m_fnVersion;
    std::function<bool(const std::string &, std::uint64_t, Json &, bool &, std::string &)>
        m_fnQuality;
    std::function<bool(const std::string &, const std::string &, Json &, bool &, std::string &)>
        m_fnSplit;
    std::function<bool(const std::string &, Json &, bool &, std::string &)> m_fnObject;
    std::function<bool(const Json &, std::string &, std::uint64_t &, std::string &,
                       std::string &, EvidenceReadStatus &)>
        m_fnDigest;

    bool readArtifact(const Json &jsRef, std::string &strBytes, Json &jsArtifact,
                      std::string &strCode, std::string &strMessage,
                      EvidenceReadStatus &eStatus) override {
        return m_fnArtifact(jsRef, strBytes, jsArtifact, strCode, strMessage, eStatus);
    }
    bool readVersion(const std::string &strPackageId, std::uint64_t u64Version,
                     Json &jsVersion, std::string &strError) override {
        return m_fnVersion(strPackageId, u64Version, jsVersion, strError);
    }
    bool readQualityFlow(const std::string &strPackageId, std::uint64_t u64EpisodeIndex,
                         Json &jsFlow, bool &bPresent, std::string &strError) override {
        return m_fnQuality(strPackageId, u64EpisodeIndex, jsFlow, bPresent, strError);
    }
    bool readSplit(const std::string &strKind, const std::string &strKey, Json &jsSplit,
                   bool &bPresent, std::string &strError) override {
        return m_fnSplit(strKind, strKey, jsSplit, bPresent, strError);
    }
    bool readObject(const std::string &strBlobId, Json &jsObject, bool &bPresent,
                    std::string &strError) override {
        return m_fnObject(strBlobId, jsObject, bPresent, strError);
    }
    bool readArtifactDigest(const Json &jsRef, std::string &strSha256Out,
                            std::uint64_t &u64SizeOut, std::string &strCode,
                            std::string &strMessage,
                            EvidenceReadStatus &eStatus) override {
        if (m_fnDigest) {
            return m_fnDigest(jsRef, strSha256Out, u64SizeOut, strCode, strMessage, eStatus);
        }
        return EvidenceReadSource::readArtifactDigest(jsRef, strSha256Out, u64SizeOut,
                                                      strCode, strMessage, eStatus);
    }
};

}  // namespace

EngineResult DistributedEngine::prepareActiveLearningEvidence(
    const std::string &strProject, const std::string &strKind, const Json &jsArtifact) {
    LambdaEvidenceReadSource source;
    source.m_fnArtifact = [this, strProject](const Json &jsRef, std::string &strBytes,
                                             Json &jsArtifactOut, std::string &strCode,
                                             std::string &strMessage,
                                             EvidenceReadStatus &eStatus) {
        EngineResult resRead = readActiveLearningArtifact(strProject, jsRef, strBytes);
        if (resRead.m_nStatus != 200) {
            eStatus = static_cast<EvidenceReadStatus>(resRead.m_nStatus);
            const Json jsError = resRead.m_jsBody.value("error", Json::object());
            strCode = jsError.value("code", std::string("artifact_unavailable"));
            strMessage = jsError.value("message", std::string("固定证据不可读取"));
            return false;
        }
        jsArtifactOut = resRead.m_jsBody;
        eStatus = EvidenceReadStatus::kOk;
        return true;
    };
    source.m_fnVersion = [this, strProject](const std::string &strPackageId,
                                            std::uint64_t u64Version, Json &jsVersionOut,
                                            std::string &strError) {
        const auto optPackage = readPackageMetaStrict(*m_meta, strPackageId);
        if (!optPackage.has_value()) {
            strError = "package_missing";
            return false;
        }
        const PackageStore packageEntry = packageFromJson(*optPackage);
        if (packageEntry.m_strProjectId != strProject) {
            strError = "package_cross_project";
            return false;
        }
        const auto optRaw = m_meta->getPackageVersion(strPackageId, u64Version);
        if (!optRaw.has_value()) {
            strError = "version_missing";
            return false;
        }
        const VersionStore version = versionFromJson(*optRaw);
        if (version.m_strPackageId != strPackageId || version.m_u64Version != u64Version) {
            strError = "version_mismatch";
            return false;
        }
        Json jsVersion = versionToJson(version, packageEntry.m_u64LatestVersion);
        if (jsVersion.contains("manifest") && jsVersion["manifest"].is_object()) {
            Json &jsEntries = jsVersion["manifest"]["entries"];
            if (jsEntries.is_array()) {
                for (Json &jsEntry : jsEntries) {
                    const std::string strBlobId = stringOf(jsEntry, "blob_id");
                    const auto optObject = m_meta->getObject(strBlobId);
                    if (!optObject.has_value() ||
                        optObject->m_strTenant != strProject) {
                        jsEntry["committed"] = false;
                        continue;
                    }
                    jsEntry["committed"] =
                        optObject->m_eState == ObjectState::kCommitted;
                    jsEntry["sha256"] = optObject->m_strSha256;
                    jsEntry["size_bytes"] = optObject->m_u64Size;
                }
            }
        }
        jsVersionOut = std::move(jsVersion);
        return true;
    };
    source.m_fnQuality = [this, strProject](const std::string &strPackageId,
                                             std::uint64_t u64EpisodeIndex, Json &jsFlowOut,
                                             bool &bPresent, std::string &strError) {
        const auto optRaw = m_meta->getGeneric(
            MetaState::cfMeta(),
            workflow::key(strProject, strPackageId, u64EpisodeIndex));
        if (!optRaw.has_value()) {
            bPresent = false;
            return true;
        }
        try {
            jsFlowOut = parseJsonStrict(*optRaw, "quality flow");
        } catch (const std::exception &) {
            strError = "quality_flow_invalid";
            return false;
        }
        bPresent = true;
        return true;
    };
    source.m_fnSplit = [this, strProject](const std::string &strSplitKind,
                                           const std::string &strKey, Json &jsSplitOut,
                                           bool &bPresent, std::string &strError) {
        std::string strPrefix;
        if (strSplitKind == "batch") {
            strPrefix = "training/split/";
        } else if (strSplitKind == "source") {
            strPrefix = "training/source-split/";
        } else {
            strError = "split_kind_invalid";
            return false;
        }
        const auto optRaw = m_meta->getGeneric(
            MetaState::cfMeta(),
            strPrefix + encodeSegment(strProject) + encodeSegment(strKey));
        if (!optRaw.has_value()) {
            bPresent = false;
            return true;
        }
        try {
            jsSplitOut = parseJsonStrict(*optRaw, "training split");
        } catch (const std::exception &) {
            strError = "split_invalid";
            return false;
        }
        bPresent = true;
        return true;
    };
    source.m_fnObject = [this, strProject](const std::string &strBlobId, Json &jsObjectOut,
                                            bool &bPresent, std::string &strError) {
        (void)strError;
        const auto optObject = m_meta->getObject(strBlobId);
        if (!optObject.has_value() || optObject->m_strTenant != strProject) {
            bPresent = false;
            return true;
        }
        jsObjectOut = {{"tenant", optObject->m_strTenant},
                       {"state", objectStateName(optObject->m_eState)},
                       {"sha256", optObject->m_strSha256},
                       {"size_bytes", optObject->m_u64Size}};
        bPresent = true;
        return true;
    };

    source.m_fnDigest = [this, strProject](const Json &jsRef, std::string &strSha256Out,
                                           std::uint64_t &u64SizeOut, std::string &strCode,
                                           std::string &strMessage,
                                           EvidenceReadStatus &eStatus) {
        strSha256Out.clear();
        u64SizeOut = 0;
        if (!jsRef.is_object()) {
            eStatus = EvidenceReadStatus::kInvalid;
            strCode = "invalid_request";
            strMessage = "artifact 固定引用必须是对象";
            return false;
        }
        const std::string strPackageId = stringOf(jsRef, "package_id");
        const std::string strManifestDigest = stringOf(jsRef, "manifest_digest");
        const std::string strPath = stringOf(jsRef, "path");
        const std::string strSha256 = stringOf(jsRef, "sha256");
        std::uint64_t u64Version = 0;
        if (jsRef.contains("version") && isUint(jsRef["version"])) {
            u64Version = asUint(jsRef["version"]);
        }
        try {
            validateId(strPackageId);
            validateHash(strManifestDigest);
            validateHash(strSha256);
            if (u64Version == 0 ||
                u64Version > static_cast<std::uint64_t>(nMaxPackageVersion)) {
                throw err::invalidRequest("version 必须是正整数");
            }
            validateManifestPath(strPath);
        } catch (const Error &errorRequest) {
            eStatus = static_cast<EvidenceReadStatus>(errorRequest.m_nStatus);
            strCode = errorRequest.m_strCode;
            strMessage = errorRequest.what();
            return false;
        }
        if (!ensureFreshRead()) {
            eStatus = EvidenceReadStatus::kUnavailable;
            strCode = "database_unavailable";
            strMessage = "元数据未追上或没有 Leader，请重试";
            return false;
        }
        const auto optPackage = readPackageMetaStrict(*m_meta, strPackageId);
        if (!optPackage.has_value() ||
            packageFromJson(*optPackage).m_strProjectId != strProject) {
            eStatus = EvidenceReadStatus::kNotFound;
            strCode = "not_found";
            strMessage = "数据包不存在";
            return false;
        }
        const auto optRaw = m_meta->getPackageVersion(strPackageId, u64Version);
        if (!optRaw.has_value()) {
            eStatus = EvidenceReadStatus::kNotFound;
            strCode = "not_found";
            strMessage = "版本不存在";
            return false;
        }
        const VersionStore version = versionFromJson(*optRaw);
        if (version.m_strPackageId != strPackageId ||
            version.m_u64Version != u64Version) {
            eStatus = EvidenceReadStatus::kNotFound;
            strCode = "not_found";
            strMessage = "版本不存在";
            return false;
        }
        if (version.m_strState != "PUBLISHED") {
            eStatus = EvidenceReadStatus::kConflict;
            strCode = "invalid_state";
            strMessage = "版本不是已发布状态";
            return false;
        }
        if (version.m_strManifestDigest != strManifestDigest) {
            eStatus = EvidenceReadStatus::kConflict;
            strCode = "invalid_state";
            strMessage = "manifest_digest 不一致";
            return false;
        }
        const Json *pEntries = nullptr;
        if (version.m_optManifest.has_value() && version.m_optManifest->is_object()) {
            const auto iterEntries = version.m_optManifest->find("entries");
            if (iterEntries != version.m_optManifest->end() && iterEntries->is_array()) {
                pEntries = &(*iterEntries);
            }
        }
        if (pEntries == nullptr) {
            eStatus = EvidenceReadStatus::kConflict;
            strCode = "invalid_state";
            strMessage = "已发布版本缺少可用 Manifest";
            return false;
        }
        const Json *pEntry = nullptr;
        int nMatches = 0;
        for (const Json &jsEntry : *pEntries) {
            if (jsEntry.is_object() && stringOf(jsEntry, "path") == strPath) {
                ++nMatches;
                pEntry = &jsEntry;
            }
        }
        if (nMatches != 1 || pEntry == nullptr) {
            eStatus = EvidenceReadStatus::kNotFound;
            strCode = "not_found";
            strMessage = "Manifest 文件不存在";
            return false;
        }
        const std::string strBlobId = stringOf(*pEntry, "blob_id");
        const auto optObject = m_meta->getObject(strBlobId);
        if (strBlobId.empty() || !optObject.has_value() ||
            optObject->m_strTenant != strProject ||
            optObject->m_eState != ObjectState::kCommitted) {
            eStatus = EvidenceReadStatus::kNotFound;
            strCode = "not_found";
            strMessage = "文件不可见";
            return false;
        }
        const ObjectRecord record = *optObject;
        const auto iterEntrySha = pEntry->find("sha256");
        const bool bEntryShaMismatch =
            iterEntrySha != pEntry->end() &&
            (!iterEntrySha->is_string() ||
             iterEntrySha->get<std::string>() != strSha256);
        if (record.m_strSha256 != strSha256 || bEntryShaMismatch) {
            eStatus = EvidenceReadStatus::kInvalid;
            strCode = "checksum_mismatch";
            strMessage = "文件摘要与声明不一致";
            return false;
        }

        // 分块计算实际字节摘要，峰值内存与文件大小无关。
        Sha256 hasher;
        auto spCache = std::make_shared<ObjectReadCache>();
        constexpr std::uint64_t kChunkBytes = 4ULL * 1024ULL * 1024ULL;
        std::uint64_t u64Offset = 0;
        while (u64Offset < record.m_u64Size) {
            const std::uint64_t u64Length =
                std::min(kChunkBytes, record.m_u64Size - u64Offset);
            std::string strChunk;
            if (!readObjectCached(record, u64Offset, u64Length, *spCache, strChunk,
                                  BlobReadMode::kNoLocalPersistence) ||
                strChunk.size() != u64Length) {
                eStatus = EvidenceReadStatus::kUnavailable;
                strCode = "blob_unavailable";
                strMessage = "文件暂时不可读，请重试";
                return false;
            }
            hasher.update(strChunk);
            u64Offset += u64Length;
        }
        const std::string strActualSha = hasher.hex();
        if (strActualSha != strSha256 || strActualSha != record.m_strSha256) {
            eStatus = EvidenceReadStatus::kInvalid;
            strCode = "checksum_mismatch";
            strMessage = "文件字节摘要与声明不一致";
            return false;
        }
        strSha256Out = strActualSha;
        u64SizeOut = record.m_u64Size;
        eStatus = EvidenceReadStatus::kOk;
        return true;
    };

    const PreparedEvidence prepared =
        prepareActiveLearningEvidenceRecord(strProject, strKind, jsArtifact, source);
    if (!prepared.m_bOk) {
        return evidenceError(prepared.m_nStatus, prepared.m_strCode, prepared.m_strMessage);
    }
    EngineResult result{200,
                        {{"record", prepared.m_jsRecord}, {"guards", prepared.m_jsGuards}}};
    result.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
    return result;
}

bool DistributedEngine::activeLearningEvidenceGuardsCurrent(const std::string &strProject,
                                                             const Json &jsGuards) {
    LambdaEvidenceReadSource source;
    source.m_fnArtifact = [](const Json &, std::string &, Json &, std::string &,
                             std::string &, EvidenceReadStatus &) { return false; };
    source.m_fnVersion = [this, strProject](const std::string &strPackageId,
                                            std::uint64_t u64Version, Json &jsVersionOut,
                                            std::string &strError) {
        const auto optPackage = readPackageMetaStrict(*m_meta, strPackageId);
        if (!optPackage.has_value()) {
            strError = "package_missing";
            return false;
        }
        const PackageStore packageEntry = packageFromJson(*optPackage);
        if (packageEntry.m_strProjectId != strProject) {
            strError = "package_cross_project";
            return false;
        }
        const auto optRaw = m_meta->getPackageVersion(strPackageId, u64Version);
        if (!optRaw.has_value()) {
            strError = "version_missing";
            return false;
        }
        const VersionStore version = versionFromJson(*optRaw);
        if (version.m_strPackageId != strPackageId || version.m_u64Version != u64Version) {
            strError = "version_mismatch";
            return false;
        }
        jsVersionOut = versionToJson(version, packageEntry.m_u64LatestVersion);
        return true;
    };
    source.m_fnQuality = [this, strProject](const std::string &strPackageId,
                                             std::uint64_t u64EpisodeIndex, Json &jsFlowOut,
                                             bool &bPresent, std::string &strError) {
        const auto optRaw = m_meta->getGeneric(
            MetaState::cfMeta(),
            workflow::key(strProject, strPackageId, u64EpisodeIndex));
        if (!optRaw.has_value()) {
            bPresent = false;
            return true;
        }
        try {
            jsFlowOut = parseJsonStrict(*optRaw, "quality flow");
        } catch (const std::exception &) {
            strError = "quality_flow_invalid";
            return false;
        }
        bPresent = true;
        return true;
    };
    source.m_fnSplit = [this, strProject](const std::string &strSplitKind,
                                           const std::string &strKey, Json &jsSplitOut,
                                           bool &bPresent, std::string &strError) {
        std::string strPrefix;
        if (strSplitKind == "batch") {
            strPrefix = "training/split/";
        } else if (strSplitKind == "source") {
            strPrefix = "training/source-split/";
        } else {
            strError = "split_kind_invalid";
            return false;
        }
        const auto optRaw = m_meta->getGeneric(
            MetaState::cfMeta(),
            strPrefix + encodeSegment(strProject) + encodeSegment(strKey));
        if (!optRaw.has_value()) {
            bPresent = false;
            return true;
        }
        try {
            jsSplitOut = parseJsonStrict(*optRaw, "training split");
        } catch (const std::exception &) {
            strError = "split_invalid";
            return false;
        }
        bPresent = true;
        return true;
    };
    source.m_fnObject = [this, strProject](const std::string &strBlobId, Json &jsObjectOut,
                                            bool &bPresent, std::string &strError) {
        (void)strError;
        const auto optObject = m_meta->getObject(strBlobId);
        if (!optObject.has_value() || optObject->m_strTenant != strProject) {
            bPresent = false;
            return true;
        }
        jsObjectOut = {{"tenant", optObject->m_strTenant},
                       {"state", objectStateName(optObject->m_eState)},
                       {"sha256", optObject->m_strSha256},
                       {"size_bytes", optObject->m_u64Size}};
        bPresent = true;
        return true;
    };
    std::string strReason;
    return ::sp::engine::activeLearningEvidenceGuardsCurrent(strProject, jsGuards, source,
                                                             strReason);
}

}  // namespace engine
}  // namespace sp
