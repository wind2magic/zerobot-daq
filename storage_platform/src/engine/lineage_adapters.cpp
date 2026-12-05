/**
 * @file lineage_adapters.cpp
 * @brief 平台内部 native@1 适配器（实现见 docs/data-lineage-design.md §10.2/§17.5）。
 *
 * 约束：
 *   - 纯函数：只读已解析 JSON，不访问文件、网络、时钟或状态机。
 *   - 身份只来自固定包版本、episode_index、review_id 等稳定字段；文件名、标签不参与推断。
 *   - links/gaps 先按 §17.1 规范化，再由 validateNativeFact 复核注册表约束。
 *   - PACKAGE_MANIFEST/WORKFLOW_HISTORY 的源副本是 JCS+LF；普通文件沿原字节摘要，
 *     后者无法从已解析对象还原，必须由 AdapterContext 提供。
 */

#include "engine/lineage_adapters.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "common/crypto.h"
#include "common/error.h"
#include "common/pathcheck.h"
#include "engine/lineage.h"

namespace sp::engine::lineage {
namespace {

constexpr int64_t kMaxSafeInteger = 9007199254740991LL;
constexpr size_t kMaxFieldBytes = 256;
constexpr size_t kMaxReasonBytes = 512;

// 适配器生成的缺口原因；字段名带数组下标便于定位，不猜测缺失值。
constexpr char kGapReferenceMissing[] = "REFERENCE_MISSING";
constexpr char kGapAmbiguousReference[] = "AMBIGUOUS_REFERENCE";
constexpr char kGapInvalidPayload[] = "INVALID_PAYLOAD";
constexpr char kGapValueMismatch[] = "VALUE_MISMATCH";
constexpr char kGapDigestMismatch[] = "DIGEST_MISMATCH";
constexpr char kGapNotRecorded[] = "NOT_RECORDED";

// ---------------------------------------------------------------------------
// 基础读取
// ---------------------------------------------------------------------------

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

bool isId32(const std::string &strValue) { return isLowerHex(strValue, 32); }
bool isSha256(const std::string &strValue) { return isLowerHex(strValue, 64); }

bool readUint(const Json &jsValue, uint64_t &u64Out) {
    if (jsValue.is_number_unsigned()) {
        const uint64_t u64Value = jsValue.get<uint64_t>();
        if (u64Value > static_cast<uint64_t>(kMaxSafeInteger)) {
            return false;
        }
        u64Out = u64Value;
        return true;
    }
    if (jsValue.is_number_integer()) {
        const int64_t i64Value = jsValue.get<int64_t>();
        if (i64Value < 0) {
            return false;
        }
        u64Out = static_cast<uint64_t>(i64Value);
        return true;
    }
    return false;
}

const Json *findField(const Json &jsObject, std::initializer_list<const char *> vKeys) {
    if (!jsObject.is_object()) {
        return nullptr;
    }
    for (const char *szKey : vKeys) {
        const auto iter = jsObject.find(szKey);
        if (iter != jsObject.end()) {
            return &*iter;
        }
    }
    return nullptr;
}

std::string stringField(const Json &jsObject, std::initializer_list<const char *> vKeys) {
    if (!jsObject.is_object()) {
        return {};
    }
    for (const char *szKey : vKeys) {
        const auto iter = jsObject.find(szKey);
        if (iter != jsObject.end() && iter->is_string()) {
            return iter->get<std::string>();
        }
    }
    return {};
}

bool hasAnyField(const Json &jsObject, std::initializer_list<const char *> vKeys) {
    if (!jsObject.is_object()) {
        return false;
    }
    for (const char *szKey : vKeys) {
        if (jsObject.find(szKey) != jsObject.end()) {
            return true;
        }
    }
    return false;
}

/** @brief 按 UTF-8 字节边界截断，保证 gap 字段仍是合法 UTF-8。 */
std::string truncateBytes(const std::string &strValue, size_t nMaxBytes) {
    if (strValue.size() <= nMaxBytes) {
        return strValue;
    }
    size_t nEnd = nMaxBytes;
    while (nEnd > 0 && (static_cast<unsigned char>(strValue[nEnd]) & 0xC0U) == 0x80U) {
        --nEnd;
    }
    return strValue.substr(0, nEnd);
}

std::string zeroPad(uint64_t u64Value, size_t nWidth) {
    std::string strValue = std::to_string(u64Value);
    while (strValue.size() < nWidth) {
        strValue.insert(strValue.begin(), '0');
    }
    return strValue;
}

bool isValidUtf8Text(const std::string &strValue) { return isValidUtf8(strValue); }

/** @brief 线上反馈原始包的 raw 路径复用清单路径规则，不另行放宽或修正。 */
bool isSafeManifestPath(const std::string &strPath, std::string &strError) {
    try {
        sp::validateManifestPath(strPath);
        return true;
    } catch (const std::exception &ex) {
        strError = ex.what();
        return false;
    }
}

bool isHdf5Path(const std::string &strPath) {
    std::string strLower = strPath;
    for (char &cChar : strLower) {
        if (cChar >= 'A' && cChar <= 'Z') {
            cChar = static_cast<char>(cChar - 'A' + 'a');
        }
    }
    return strLower.ends_with(".hdf5") || strLower.ends_with(".h5");
}

/** @brief 读取并校验线上反馈标签；缺标签返回 kOrdinary，半套/畸形返回 kInvalid。 */
OnlineFeedbackStatus readOnlineFeedbackTags(const Json &jsVersionManifest,
                                            std::string &strEpisodeId, std::string &strRawSha,
                                            std::string &strError) {
    strEpisodeId.clear();
    strRawSha.clear();
    if (!jsVersionManifest.is_object()) {
        strError = "包版本 Manifest 必须是对象";
        return OnlineFeedbackStatus::kInvalid;
    }
    const Json *pMetadata = findField(jsVersionManifest, {"metadata"});
    if (pMetadata == nullptr || !pMetadata->is_object()) {
        return OnlineFeedbackStatus::kOrdinary;
    }
    const Json *pTags = findField(*pMetadata, {"tags"});
    if (pTags == nullptr || !pTags->is_object()) {
        return OnlineFeedbackStatus::kOrdinary;
    }
    const auto iterEpisode = pTags->find("online_feedback_episode_id");
    const auto iterSha = pTags->find("online_feedback_raw_sha256");
    if (iterEpisode == pTags->end() && iterSha == pTags->end()) {
        return OnlineFeedbackStatus::kOrdinary;
    }
    if (iterEpisode == pTags->end() || iterSha == pTags->end() || !iterEpisode->is_string() ||
        !iterSha->is_string()) {
        strError = "线上反馈标签必须同时给出字符串 episode_id 与 raw_sha256";
        return OnlineFeedbackStatus::kInvalid;
    }
    strEpisodeId = iterEpisode->get<std::string>();
    strRawSha = iterSha->get<std::string>();
    if (strEpisodeId.empty() || strEpisodeId.size() > kMaxBusinessIdBytes ||
        !isValidUtf8Text(strEpisodeId)) {
        strError = "online_feedback_episode_id 必须是非空 UTF-8 文本且不超过 256 字节";
        return OnlineFeedbackStatus::kInvalid;
    }
    if (!isSha256(strRawSha)) {
        strError = "online_feedback_raw_sha256 必须是 64 位小写十六进制";
        return OnlineFeedbackStatus::kInvalid;
    }
    return OnlineFeedbackStatus::kResolved;
}

// ---------------------------------------------------------------------------
// 引用构造
// ---------------------------------------------------------------------------

struct PackageRef {
    std::string m_strId;
    uint64_t m_u64Version = 0;
    std::string m_strDigest;
};

Json packageEntityRef(const PackageRef &ref) {
    return Json{{"kind", "package"},
                {"id", ref.m_strId},
                {"version", ref.m_u64Version},
                {"digest", ref.m_strDigest}};
}

Json derivedEpisodeRef(const std::string &strId, uint64_t u64Version, uint64_t u64EpisodeIndex,
                       const std::string &strDigest) {
    return Json{{"kind", "derived_episode"},
                {"id", strId},
                {"version", u64Version},
                {"episode_index", u64EpisodeIndex},
                {"digest", strDigest}};
}

Json annotationEntityRef(const std::string &strId, uint64_t u64Version, uint64_t u64EpisodeIndex,
                         const std::string &strDigest) {
    return Json{{"kind", "annotation"},
                {"id", strId},
                {"version", u64Version},
                {"episode_index", u64EpisodeIndex},
                {"digest", strDigest}};
}

Json qcEntityRef(const std::string &strId, uint64_t u64Version, uint64_t u64EpisodeIndex,
                 const std::string &strDigest) {
    return Json{{"kind", "qc"},
                {"id", strId},
                {"version", u64Version},
                {"episode_index", u64EpisodeIndex},
                {"digest", strDigest}};
}

Json sourceLocator(const std::string &strPath, const std::string &strSha256,
                   const char *szLocatorKind, const Json &jsLocatorValue) {
    return Json{{"path", strPath},
                {"sha256", strSha256},
                {"locator", {{"kind", szLocatorKind}, {"value", jsLocatorValue}}}};
}

std::string composeNativeId(const std::string &strType, const std::string &strSuffix,
                            const Json &jsIdentity) {
    const std::string strId = strType + "/" + strSuffix;
    if (strId.size() <= kMaxBusinessIdBytes) {
        return strId;
    }
    // §10.2：超过 business_id 上限时改用 record_type + 完整身份 JCS 摘要，避免截短碰撞。
    return strType + "/" + sha256Hex(canonicalJson(jsIdentity));
}

Json baseFact(const char *szRecordType, const std::string &strNativeId, const Json &jsSubject,
              const Json &jsSourceRef, const Json &jsNativeRef, const Json &jsSource) {
    return Json{{"schema_version", 1},
                {"record_type", szRecordType},
                {"native_id", strNativeId},
                {"subject", jsSubject},
                {"source_ref", jsSourceRef},
                {"source", jsSource},
                {"links", Json::array()},
                {"gaps", Json::array()},
                {"native_ref", jsNativeRef}};
}

void addGap(Json &jsGaps, const std::string &strField, const char *szReason) {
    jsGaps.push_back(Json{{"field", truncateBytes(strField, kMaxFieldBytes)},
                          {"reason", truncateBytes(std::string(szReason), kMaxReasonBytes)}});
}

void addLink(Json &jsLinks, const char *szType, const Json &jsFrom, const Json &jsTo,
             std::initializer_list<const char *> vRoles = {}) {
    Json jsRoles = Json::array();
    for (const char *szRole : vRoles) {
        jsRoles.push_back(szRole);
    }
    jsLinks.push_back(Json{{"type", szType},
                           {"from", jsFrom},
                           {"to", jsTo},
                           {"scope", "RECORD"},
                           {"input_roles", jsRoles}});
}

/** @brief 规范化并复核；links 超过单事实容量时拒绝，由调用方走分片。 */
bool finishFact(Json &jsFact, Json &jsLinks, Json &jsGaps, std::string &strError) {
    if (jsLinks.size() > kMaxLinksPerFact) {
        strError = "单个源事实的关系数超过 100 条，需先规范化再分片";
        return false;
    }
    jsFact["links"] = std::move(jsLinks);
    jsFact["gaps"] = std::move(jsGaps);
    if (!normalizeNativeFact(jsFact, strError)) {
        return false;
    }
    return validateNativeFact(jsFact, strError);
}

// ---------------------------------------------------------------------------
// 固定包版本
// ---------------------------------------------------------------------------

bool extractPackageRefObject(const Json &jsObject, PackageRef &ref, bool &bFound,
                             std::string &strError) {
    bFound = false;
    if (!jsObject.is_object()) {
        return true;
    }
    if (!hasAnyField(jsObject, {"package_id", "id"})) {
        return true;
    }
    bFound = true;
    const std::string strId = stringField(jsObject, {"package_id", "id"});
    if (!isId32(strId)) {
        strError = "固定包引用缺少 32 位小写十六进制 package_id";
        return false;
    }
    const Json *pVersion = findField(jsObject, {"version", "package_version"});
    uint64_t u64Version = 0;
    if (pVersion == nullptr || !readUint(*pVersion, u64Version) || u64Version == 0) {
        strError = "固定包引用缺少合法 version";
        return false;
    }
    const std::string strDigest = stringField(jsObject, {"manifest_digest", "digest"});
    if (!isSha256(strDigest)) {
        strError = "固定包引用缺少合法 manifest_digest";
        return false;
    }
    ref.m_strId = strId;
    ref.m_u64Version = u64Version;
    ref.m_strDigest = strDigest;
    return true;
}

bool resolvePackageRef(const Json &jsObject, std::initializer_list<const char *> vNestedKeys,
                       PackageRef &ref, bool &bFound, std::string &strError) {
    bFound = false;
    if (!jsObject.is_object()) {
        return true;
    }
    for (const char *szKey : vNestedKeys) {
        const auto iter = jsObject.find(szKey);
        if (iter == jsObject.end() || !iter->is_object()) {
            continue;
        }
        bool bInner = false;
        if (!extractPackageRefObject(*iter, ref, bInner, strError)) {
            return false;
        }
        if (bInner) {
            bFound = true;
            return true;
        }
    }
    return extractPackageRefObject(jsObject, ref, bFound, strError);
}

bool samePackageRef(const PackageRef &left, const PackageRef &right) {
    return left.m_strId == right.m_strId && left.m_u64Version == right.m_u64Version &&
           left.m_strDigest == right.m_strDigest;
}

// ---------------------------------------------------------------------------
// 入库 episode 映射
// ---------------------------------------------------------------------------

struct IngestMapping {
    std::string m_strEpisodeId;
    std::string m_strPath;
    std::string m_strFileSha256;
    std::string m_strRole;
    bool m_bHasPackage = false;
    PackageRef m_package;
};

bool parseIngestEntry(const Json &jsEntry, const std::string &strFallbackPath,
                      IngestMapping &out) {
    if (!jsEntry.is_object()) {
        return false;
    }
    out.m_strEpisodeId = stringField(jsEntry, {"episode_id"});
    if (out.m_strEpisodeId.empty() || out.m_strEpisodeId.size() > kMaxBusinessIdBytes ||
        !isValidUtf8Text(out.m_strEpisodeId)) {
        return false;
    }
    out.m_strPath = strFallbackPath;
    const std::string strPath = stringField(jsEntry, {"path"});
    if (!strPath.empty()) {
        out.m_strPath = strPath;
    }
    const std::string strSha = stringField(jsEntry, {"file_sha256", "sha256"});
    if (isSha256(strSha)) {
        out.m_strFileSha256 = strSha;
    }
    // 可选角色限定：线上反馈映射声明 role=raw，避免同摘要的辅助文件被误判入库。
    out.m_strRole = stringField(jsEntry, {"role"});
    bool bPackageFound = false;
    const Json *pPackage = findField(jsEntry, {"package_ref"});
    if (pPackage != nullptr && pPackage->is_object()) {
        std::string strIgnore;
        if (!extractPackageRefObject(*pPackage, out.m_package, bPackageFound, strIgnore)) {
            bPackageFound = false;
        }
    } else if (hasAnyField(jsEntry, {"package_id"})) {
        std::string strIgnore;
        if (!extractPackageRefObject(jsEntry, out.m_package, bPackageFound, strIgnore)) {
            bPackageFound = false;
        }
    }
    out.m_bHasPackage = bPackageFound;
    return true;
}

std::vector<IngestMapping> parseEpisodeMap(const Json &jsMap) {
    std::vector<IngestMapping> vOut;
    if (jsMap.is_array()) {
        for (const Json &jsEntry : jsMap) {
            IngestMapping mapping;
            if (parseIngestEntry(jsEntry, "", mapping)) {
                vOut.push_back(std::move(mapping));
            }
        }
        return vOut;
    }
    if (!jsMap.is_object()) {
        return vOut;
    }
    const auto iterIngest = jsMap.find("ingest_mapping");
    if (iterIngest != jsMap.end() && iterIngest->is_array()) {
        for (const Json &jsEntry : *iterIngest) {
            IngestMapping mapping;
            if (parseIngestEntry(jsEntry, "", mapping)) {
                vOut.push_back(std::move(mapping));
            }
        }
        return vOut;
    }
    for (auto iter = jsMap.begin(); iter != jsMap.end(); ++iter) {
        IngestMapping mapping;
        if (iter.value().is_string()) {
            mapping.m_strEpisodeId = iter.value().get<std::string>();
            mapping.m_strPath = iter.key();
            if (!mapping.m_strEpisodeId.empty() &&
                mapping.m_strEpisodeId.size() <= kMaxBusinessIdBytes &&
                isValidUtf8Text(mapping.m_strEpisodeId)) {
                vOut.push_back(std::move(mapping));
            }
            continue;
        }
        if (parseIngestEntry(iter.value(), iter.key(), mapping)) {
            vOut.push_back(std::move(mapping));
        }
    }
    return vOut;
}

enum class MappingStatus { kFound, kMissing, kAmbiguous };

MappingStatus resolveEpisodeId(const std::vector<IngestMapping> &vMappings,
                               const std::string &strPath, const std::string &strSha,
                               const std::string &strRole, const PackageRef *pPackage,
                               std::string &strEpisodeId) {
    std::set<std::string> setIds;
    const auto collect = [&](bool bMatchPath) {
        for (const IngestMapping &mapping : vMappings) {
            if (!mapping.m_strRole.empty() && mapping.m_strRole != strRole) {
                continue;
            }
            const bool bMatch = bMatchPath ? (!mapping.m_strPath.empty() &&
                                              mapping.m_strPath == strPath)
                                           : (!mapping.m_strFileSha256.empty() &&
                                              mapping.m_strFileSha256 == strSha);
            if (!bMatch) {
                continue;
            }
            if (pPackage != nullptr && mapping.m_bHasPackage &&
                (mapping.m_package.m_strId != pPackage->m_strId ||
                 mapping.m_package.m_u64Version != pPackage->m_u64Version)) {
                continue;
            }
            if (!mapping.m_strFileSha256.empty() && !strSha.empty() &&
                mapping.m_strFileSha256 != strSha) {
                continue;
            }
            setIds.insert(mapping.m_strEpisodeId);
        }
    };
    collect(true);
    if (setIds.empty()) {
        collect(false);
    }
    if (setIds.size() == 1) {
        strEpisodeId = *setIds.begin();
        return MappingStatus::kFound;
    }
    return setIds.empty() ? MappingStatus::kMissing : MappingStatus::kAmbiguous;
}

// ---------------------------------------------------------------------------
// 已冻结证据引用
// ---------------------------------------------------------------------------

std::string episodeEvidenceKey(const char *szKind, const std::string &strId, uint64_t u64Version,
                               uint64_t u64EpisodeIndex) {
    return std::string(szKind) + "/" + strId + "/v" + std::to_string(u64Version) + "/episode/" +
           std::to_string(u64EpisodeIndex);
}

std::string evidenceKeyOf(const Json &jsRef, const char *szKind) {
    const std::string strId = stringField(jsRef, {"id"});
    if (std::string(szKind) == "review") {
        return "review/" + strId;
    }
    uint64_t u64Version = 0;
    uint64_t u64EpisodeIndex = 0;
    const Json *pVersion = findField(jsRef, {"version"});
    const Json *pIndex = findField(jsRef, {"episode_index"});
    if (pVersion == nullptr || !readUint(*pVersion, u64Version) || pIndex == nullptr ||
        !readUint(*pIndex, u64EpisodeIndex)) {
        return {};
    }
    return episodeEvidenceKey(szKind, strId, u64Version, u64EpisodeIndex);
}

bool asEntityRef(const Json &jsValue, const char *szKind, Json &jsRef) {
    if (!jsValue.is_object()) {
        return false;
    }
    const auto iterKind = jsValue.find("kind");
    if (iterKind != jsValue.end() && iterKind->is_string()) {
        if (iterKind->get<std::string>() != szKind) {
            return false;
        }
        std::string strError;
        if (!validateEntityRef(jsValue, strError)) {
            return false;
        }
        jsRef = jsValue;
        return true;
    }
    const auto iterSubject = jsValue.find("subject");
    if (iterSubject != jsValue.end() && iterSubject->is_object()) {
        return asEntityRef(*iterSubject, szKind, jsRef);
    }
    return false;
}

bool lookupEvidenceRef(const Json &jsContainer, const std::string &strKey, const char *szKind,
                       Json &jsRef) {
    if (jsContainer.is_array()) {
        for (const Json &jsEntry : jsContainer) {
            Json jsCandidate;
            if (!asEntityRef(jsEntry, szKind, jsCandidate)) {
                continue;
            }
            if (evidenceKeyOf(jsCandidate, szKind) == strKey) {
                jsRef = std::move(jsCandidate);
                return true;
            }
        }
        return false;
    }
    if (!jsContainer.is_object()) {
        return false;
    }
    const auto iter = jsContainer.find(strKey);
    if (iter != jsContainer.end()) {
        if (asEntityRef(*iter, szKind, jsRef)) {
            return true;
        }
        if (iter->is_array() && lookupEvidenceRef(*iter, strKey, szKind, jsRef)) {
            return true;
        }
    }
    const auto iterRefs = jsContainer.find("refs");
    if (iterRefs != jsContainer.end() && iterRefs->is_array()) {
        return lookupEvidenceRef(*iterRefs, strKey, szKind, jsRef);
    }
    return false;
}

/** @brief 按成员证据文件分组的引用：{"<file>": {"qc": ref}}。 */
bool lookupEvidenceBucket(const Json &jsContainer, const std::string &strEvidenceFile,
                          const char *szKind, Json &jsRef) {
    if (!jsContainer.is_object() || strEvidenceFile.empty()) {
        return false;
    }
    const auto iterFile = jsContainer.find(strEvidenceFile);
    if (iterFile == jsContainer.end() || !iterFile->is_object()) {
        return false;
    }
    const auto iterKind = iterFile->find(szKind);
    if (iterKind == iterFile->end()) {
        return false;
    }
    return asEntityRef(*iterKind, szKind, jsRef);
}

std::string lookupSourceSha256(const AdapterContext &ctx, const std::string &strPath) {
    if (!ctx.m_jsSourceSha256.is_object()) {
        return {};
    }
    const auto iter = ctx.m_jsSourceSha256.find(strPath);
    if (iter == ctx.m_jsSourceSha256.end() || !iter->is_string()) {
        return {};
    }
    const std::string strSha = iter->get<std::string>();
    return isSha256(strSha) ? strSha : std::string();
}

// ---------------------------------------------------------------------------
// 被检标注引用（QC 适配器）
// ---------------------------------------------------------------------------

enum class RefStatus { kAbsent, kResolved, kInvalid };

bool buildAnnotationRefFields(const Json &jsSource, uint64_t u64FallbackIndex, Json &jsRef,
                              bool &bFound) {
    bFound = false;
    // qc_ref 同时带 QC 结果包与 source 包：优先取被检标注所属 source 包。
    const bool bHasSource = hasAnyField(jsSource, {"source_package_id"});
    if (!hasAnyField(jsSource, {"package_id", "source_package_id", "id"})) {
        return true;
    }
    bFound = true;
    const std::string strId =
        bHasSource ? stringField(jsSource, {"source_package_id"})
                   : stringField(jsSource, {"package_id", "id"});
    const Json *pVersion =
        bHasSource ? findField(jsSource, {"source_version"})
                   : findField(jsSource, {"version", "package_version"});
    const Json *pIndex = findField(jsSource, {"episode_index"});
    uint64_t u64Version = 0;
    uint64_t u64EpisodeIndex = u64FallbackIndex;
    if (pVersion == nullptr || !readUint(*pVersion, u64Version) || u64Version == 0) {
        return false;
    }
    if (pIndex != nullptr && !readUint(*pIndex, u64EpisodeIndex)) {
        return false;
    }
    const std::string strDigest = stringField(jsSource, {"annotation_digest", "digest"});
    if (!isId32(strId) || !isSha256(strDigest)) {
        return false;
    }
    jsRef = annotationEntityRef(strId, u64Version, u64EpisodeIndex, strDigest);
    return true;
}

RefStatus resolveAnnotationRef(const Json &jsSource, uint64_t u64FallbackIndex, Json &jsRef) {
    if (jsSource.is_null()) {
        return RefStatus::kAbsent;
    }
    if (!jsSource.is_object()) {
        return RefStatus::kInvalid;
    }
    const auto iterKind = jsSource.find("kind");
    if (iterKind != jsSource.end()) {
        std::string strError;
        if (!validateEntityRef(jsSource, strError)) {
            return RefStatus::kInvalid;
        }
        if (jsSource.value("kind", "") != "annotation") {
            return RefStatus::kInvalid;
        }
        jsRef = jsSource;
        return RefStatus::kResolved;
    }
    for (const char *szKey : {"annotation", "submission", "qc_ref"}) {
        const auto iter = jsSource.find(szKey);
        if (iter != jsSource.end() && iter->is_object()) {
            const RefStatus status = resolveAnnotationRef(*iter, u64FallbackIndex, jsRef);
            if (status != RefStatus::kAbsent) {
                return status;
            }
        }
    }
    bool bFound = false;
    if (!buildAnnotationRefFields(jsSource, u64FallbackIndex, jsRef, bFound)) {
        return RefStatus::kInvalid;
    }
    return bFound ? RefStatus::kResolved : RefStatus::kAbsent;
}

// ---------------------------------------------------------------------------
// QC 摘要（review/snapshot 的 QC 引用）
// ---------------------------------------------------------------------------

std::string lookupQcDigest(const AdapterContext &ctx, const std::string &strId, uint64_t u64Version,
                           uint64_t u64EpisodeIndex) {
    Json jsRef;
    const std::string strKey = episodeEvidenceKey("qc", strId, u64Version, u64EpisodeIndex);
    if (lookupEvidenceRef(ctx.m_jsEvidenceRefs, strKey, "qc", jsRef)) {
        return stringField(jsRef, {"digest"});
    }
    return {};
}

/** @brief 从按证据文件分组的 {"qc": ref} 取 QC 实体摘要。 */
std::string bucketQcDigest(const Json &jsBucket) {
    if (!jsBucket.is_object()) {
        return {};
    }
    const auto iterQc = jsBucket.find("qc");
    if (iterQc == jsBucket.end()) {
        return {};
    }
    Json jsRef;
    if (!asEntityRef(*iterQc, "qc", jsRef)) {
        return {};
    }
    return stringField(jsRef, {"digest"});
}

// ---------------------------------------------------------------------------
// 快照 split 收集
// ---------------------------------------------------------------------------

struct SplitEntry {
    std::string m_strSplit;
    std::string m_strEpisodeId;
};

void collectSplitGroup(const Json &jsGroup, const std::string &strSplit,
                       std::vector<SplitEntry> &vOut) {
    if (!jsGroup.is_array()) {
        return;
    }
    for (const Json &jsItem : jsGroup) {
        if (jsItem.is_string()) {
            vOut.push_back({strSplit, jsItem.get<std::string>()});
            continue;
        }
        if (!jsItem.is_object()) {
            continue;
        }
        const std::string strEpisodeId = stringField(jsItem, {"episode_id"});
        if (!strEpisodeId.empty()) {
            vOut.push_back({strSplit, strEpisodeId});
        }
    }
}

std::vector<SplitEntry> collectSplits(const Json &jsSplits) {
    std::vector<SplitEntry> vOut;
    if (!jsSplits.is_object()) {
        return vOut;
    }
    const Json *pGroup = &jsSplits;
    const auto iterSplits = jsSplits.find("splits");
    if (iterSplits != jsSplits.end() && iterSplits->is_object()) {
        pGroup = &*iterSplits;
    }
    collectSplitGroup((*pGroup)["train"], "train", vOut);
    collectSplitGroup((*pGroup)["val"], "val", vOut);
    collectSplitGroup((*pGroup)["test"], "test", vOut);
    return vOut;
}

// ---------------------------------------------------------------------------
// 快照成员证据
// ---------------------------------------------------------------------------

bool buildSnapshotMember(const Json &jsLerobot, Json &jsMemberRef, uint64_t &u64EpisodeIndex) {
    const std::string strId = stringField(jsLerobot, {"package_id", "id"});
    const Json *pVersion = findField(jsLerobot, {"version", "package_version"});
    const Json *pIndex = findField(jsLerobot, {"episode_index"});
    uint64_t u64Version = 0;
    uint64_t u64Index = 0;
    if (!isId32(strId) || pVersion == nullptr || !readUint(*pVersion, u64Version) ||
        u64Version == 0 || pIndex == nullptr || !readUint(*pIndex, u64Index)) {
        return false;
    }
    const std::string strDigest = stringField(jsLerobot, {"manifest_digest", "digest"});
    if (!isSha256(strDigest)) {
        return false;
    }
    u64EpisodeIndex = u64Index;
    jsMemberRef = derivedEpisodeRef(strId, u64Version, u64Index, strDigest);
    return true;
}

bool buildSnapshotAnnotationRef(const Json &jsAnnotation, uint64_t u64FallbackIndex,
                                Json &jsRef) {
    const std::string strId = stringField(jsAnnotation, {"package_id", "id"});
    const Json *pVersion = findField(jsAnnotation, {"package_version", "version"});
    const Json *pIndex = findField(jsAnnotation, {"episode_index"});
    uint64_t u64Version = 0;
    uint64_t u64Index = u64FallbackIndex;
    if (!isId32(strId) || pVersion == nullptr || !readUint(*pVersion, u64Version) ||
        u64Version == 0) {
        return false;
    }
    if (pIndex != nullptr && (!readUint(*pIndex, u64Index) || u64Index != u64FallbackIndex)) {
        // 标注集与成员集不一致时不得把标注挂到该成员。
        return false;
    }
    const std::string strDigest = stringField(jsAnnotation, {"digest", "annotation_digest"});
    if (!isSha256(strDigest)) {
        return false;
    }
    jsRef = annotationEntityRef(strId, u64Version, u64Index, strDigest);
    return true;
}

bool buildSnapshotQcRef(const Json &jsQc, uint64_t u64MemberIndex, const AdapterContext &ctx,
                        const Json &jsBucket, Json &jsRef) {
    const std::string strId = stringField(jsQc, {"package_id", "id"});
    const Json *pVersion = findField(jsQc, {"version"});
    const Json *pIndex = findField(jsQc, {"episode_index"});
    uint64_t u64Version = 0;
    uint64_t u64Index = u64MemberIndex;
    if (!isId32(strId) || pVersion == nullptr || !readUint(*pVersion, u64Version) ||
        u64Version == 0) {
        return false;
    }
    if (pIndex != nullptr && (!readUint(*pIndex, u64Index) || u64Index != u64MemberIndex)) {
        return false;
    }
    std::string strDigest = stringField(jsQc, {"digest"});
    if (!isSha256(strDigest)) {
        strDigest = bucketQcDigest(jsBucket);
    }
    if (!isSha256(strDigest)) {
        strDigest = lookupQcDigest(ctx, strId, u64Version, u64Index);
    }
    if (!isSha256(strDigest)) {
        return false;
    }
    jsRef = qcEntityRef(strId, u64Version, u64Index, strDigest);
    return true;
}

bool buildSnapshotReviewRef(const Json &jsReview, const Json &jsBucket, Json &jsRef) {
    const std::string strReviewId = stringField(jsReview, {"review_id"});
    if (!strReviewId.empty() && strReviewId.size() <= kMaxBusinessIdBytes &&
        isValidUtf8Text(strReviewId)) {
        jsRef = Json{{"kind", "review"}, {"id", strReviewId}};
        return true;
    }
    return lookupEvidenceBucket(jsBucket, "", "review", jsRef);
}

}  // namespace

// ---------------------------------------------------------------------------
// 线上反馈原始包与转换报告桥接
// ---------------------------------------------------------------------------

OnlineFeedbackStatus resolveOnlineFeedbackPackageContext(
    const std::string &strProjectId, const Json &jsVersionManifest,
    const BlobFactLookup &fnLookup, AdapterContext &ctx, OnlineFeedbackSource &source,
    std::string &strError) {
    ctx.m_jsEpisodeMap = Json::object();
    source = OnlineFeedbackSource{};
    strError.clear();
    std::string strEpisodeId;
    std::string strTaggedSha;
    const OnlineFeedbackStatus tagStatus =
        readOnlineFeedbackTags(jsVersionManifest, strEpisodeId, strTaggedSha, strError);
    if (tagStatus != OnlineFeedbackStatus::kResolved) {
        return tagStatus;
    }
    const auto iterEntries = jsVersionManifest.find("entries");
    if (iterEntries == jsVersionManifest.end() || !iterEntries->is_array()) {
        strError = "线上反馈包版本 Manifest 缺少 entries 数组";
        return OnlineFeedbackStatus::kInvalid;
    }
    const Json *pRaw = nullptr;
    size_t nRawCount = 0;
    for (const Json &jsEntry : *iterEntries) {
        if (!jsEntry.is_object()) {
            strError = "线上反馈包 Manifest 条目必须是对象";
            return OnlineFeedbackStatus::kInvalid;
        }
        if (stringField(jsEntry, {"role"}) != "raw") {
            continue;
        }
        ++nRawCount;
        pRaw = &jsEntry;
    }
    if (nRawCount != 1 || pRaw == nullptr) {
        strError = "线上反馈原始包必须恰好有一个 role=raw 文件";
        return OnlineFeedbackStatus::kInvalid;
    }
    const std::string strPath = stringField(*pRaw, {"path"});
    std::string strPathError;
    if (!isSafeManifestPath(strPath, strPathError)) {
        strError = "线上反馈 role=raw 路径非法：" + strPathError;
        return OnlineFeedbackStatus::kInvalid;
    }
    if (!isHdf5Path(strPath)) {
        strError = "线上反馈 role=raw 必须是 HDF5 路径";
        return OnlineFeedbackStatus::kInvalid;
    }
    const std::string strBlobId = stringField(*pRaw, {"blob_id"});
    if (strBlobId.empty()) {
        strError = "线上反馈 raw HDF5 条目缺少 blob_id";
        return OnlineFeedbackStatus::kInvalid;
    }
    BlobFact blob;
    if (!fnLookup || !fnLookup(strBlobId, blob)) {
        strError = "线上反馈 raw HDF5 的 Blob 不存在";
        return OnlineFeedbackStatus::kInvalid;
    }
    if (blob.m_strProjectId != strProjectId) {
        strError = "线上反馈 raw HDF5 的 Blob 不属于当前项目";
        return OnlineFeedbackStatus::kInvalid;
    }
    if (!blob.m_bCommitted) {
        strError = "线上反馈 raw HDF5 的 Blob 未提交";
        return OnlineFeedbackStatus::kInvalid;
    }
    if (!isSha256(blob.m_strSha256) || blob.m_strSha256 != strTaggedSha) {
        strError = "Blob 实际摘要与 online_feedback_raw_sha256 不一致";
        return OnlineFeedbackStatus::kInvalid;
    }
    const std::string strManifestSha = stringField(*pRaw, {"sha256"});
    if (!strManifestSha.empty() &&
        (!isSha256(strManifestSha) || strManifestSha != blob.m_strSha256)) {
        strError = "Manifest 条目摘要与 Blob 实际摘要不一致";
        return OnlineFeedbackStatus::kInvalid;
    }
    source.m_strEpisodeId = strEpisodeId;
    source.m_strPath = strPath;
    source.m_strSha256 = blob.m_strSha256;
    ctx.m_jsEpisodeMap = Json::array({Json{{"path", strPath},
                                           {"role", "raw"},
                                           {"file_sha256", blob.m_strSha256},
                                           {"episode_id", strEpisodeId}}});
    return OnlineFeedbackStatus::kResolved;
}

bool prepareConversionReportSource(const Json &jsReport, const Json &jsAuthoritativeSource,
                                   bool bFillMissing, Json &jsOut, std::string &strError) {
    jsOut = Json();
    strError.clear();
    if (!jsReport.is_object()) {
        strError = "转换报告必须是对象";
        return false;
    }
    const std::string strAuthoritativeId =
        stringField(jsAuthoritativeSource, {"package_id", "id"});
    uint64_t u64AuthoritativeVersion = 0;
    const Json *pAuthoritativeVersion = findField(jsAuthoritativeSource, {"version"});
    if (!isId32(strAuthoritativeId) || pAuthoritativeVersion == nullptr ||
        !readUint(*pAuthoritativeVersion, u64AuthoritativeVersion) ||
        u64AuthoritativeVersion == 0) {
        strError = "权威转换来源缺少合法 package_id/version";
        return false;
    }
    const auto iterSource = jsReport.find("source");
    if (iterSource == jsReport.end() || !iterSource->is_object()) {
        strError = "转换报告缺少 source 对象";
        return false;
    }
    const Json &jsSource = *iterSource;
    std::string strDeclaredId;
    bool bHasDeclaredId = false;
    for (const char *szKey : {"package_id", "id"}) {
        const auto iter = jsSource.find(szKey);
        if (iter == jsSource.end()) {
            continue;
        }
        if (!iter->is_string() || iter->get<std::string>().empty()) {
            strError = "转换报告 source 的 package_id/id 必须是非空字符串";
            return false;
        }
        const std::string strValue = iter->get<std::string>();
        if (bHasDeclaredId && strValue != strDeclaredId) {
            strError = "转换报告 source 同时声明了互相矛盾的 package_id 与 id";
            return false;
        }
        strDeclaredId = strValue;
        bHasDeclaredId = true;
    }
    uint64_t u64DeclaredVersion = 0;
    bool bHasDeclaredVersion = false;
    const auto iterVersion = jsSource.find("version");
    if (iterVersion != jsSource.end()) {
        if (!readUint(*iterVersion, u64DeclaredVersion) || u64DeclaredVersion == 0) {
            strError = "转换报告 source 的 version 必须是正整数";
            return false;
        }
        bHasDeclaredVersion = true;
    }
    if (bHasDeclaredId != bHasDeclaredVersion) {
        strError = "转换报告 source 的 package_id/version 必须同时声明或同时缺省";
        return false;
    }
    if (bHasDeclaredId) {
        if (strDeclaredId != strAuthoritativeId ||
            u64DeclaredVersion != u64AuthoritativeVersion) {
            strError = "转换报告声明的来源与转换任务固定来源不一致";
            return false;
        }
        jsOut = jsReport;
        return true;
    }
    if (!bFillMissing) {
        strError = "转换报告缺少 source 固定包版本";
        return false;
    }
    jsOut = jsReport;
    Json &jsOutSource = jsOut["source"];
    jsOutSource["package_id"] = strAuthoritativeId;
    jsOutSource["version"] = u64AuthoritativeVersion;
    return true;
}

bool conversionReportMatchesOnlineFeedbackSource(const Json &jsReport,
                                                 const std::string &strRawPath,
                                                 const std::string &strRawSha256) {
    if (!jsReport.is_object() || strRawPath.empty() || !isSha256(strRawSha256)) {
        return false;
    }
    const Json *pProvenance = findField(jsReport, {"provenance"});
    if (pProvenance == nullptr || !pProvenance->is_object()) {
        return false;
    }
    if (stringField(*pProvenance, {"hdf5_digest"}) != strRawSha256) {
        return false;
    }
    const Json *pEpisodeMap = findField(*pProvenance, {"episode_map"});
    if (pEpisodeMap == nullptr) {
        // 兼容旧报告：episode_map 位于顶层。
        pEpisodeMap = findField(jsReport, {"episode_map"});
    }
    if (pEpisodeMap == nullptr || !pEpisodeMap->is_array() || pEpisodeMap->size() != 1) {
        return false;
    }
    const Json &jsEntry = (*pEpisodeMap)[0];
    if (!jsEntry.is_object() ||
        stringField(jsEntry, {"path", "file", "hdf5_path"}) != strRawPath) {
        return false;
    }
    uint64_t u64EpisodeIndex = 0;
    const Json *pEpisodeIndex = findField(jsEntry, {"episode_index"});
    return pEpisodeIndex != nullptr && readUint(*pEpisodeIndex, u64EpisodeIndex);
}

// ---------------------------------------------------------------------------
// platform_package
// ---------------------------------------------------------------------------

bool projectPlatformPackage(const Json &jsPackageMeta, const Json &jsVersionManifest,
                            const AdapterContext &ctx, Json &jsFact, std::string &strError) {
    PackageRef package;
    bool bPackageFound = false;
    if (!extractPackageRefObject(jsPackageMeta, package, bPackageFound, strError)) {
        return false;
    }
    if (!bPackageFound) {
        strError = "已发布版本缺少固定包版本身份";
        return false;
    }
    if (!jsVersionManifest.is_object()) {
        strError = "包版本 Manifest 必须是对象";
        return false;
    }
    const auto iterEntries = jsVersionManifest.find("entries");
    if (iterEntries == jsVersionManifest.end() || !iterEntries->is_array()) {
        strError = "包版本 Manifest 缺少 entries 数组";
        return false;
    }
    // §17.5：PACKAGE_MANIFEST 副本为原对象 JCS 字节 + LF，摘要覆盖该副本。
    const std::string strManifestSha = sha256Hex(canonicalJson(jsVersionManifest) + "\n");

    const Json jsSubject = packageEntityRef(package);
    const Json jsNativeRef = Json{{"kind", "PACKAGE_MANIFEST"},
                                  {"package_id", package.m_strId},
                                  {"version", package.m_u64Version},
                                  {"manifest_digest", package.m_strDigest},
                                  {"sha256", strManifestSha}};
    Json jsFactValue = baseFact("platform_package",
                                composeNativeId("platform_package",
                                                package.m_strId + "/v" +
                                                    std::to_string(package.m_u64Version) +
                                                    "/published",
                                                Json{{"package_id", package.m_strId},
                                                     {"version", package.m_u64Version},
                                                     {"status", "published"}}),
                                jsSubject, Json(), jsNativeRef,
                                sourceLocator("manifest.json", strManifestSha, "json_pointer",
                                              Json("")));

    const std::vector<IngestMapping> vMappings = parseEpisodeMap(ctx.m_jsEpisodeMap);
    Json jsLinks = Json::array();
    Json jsGaps = Json::array();
    for (size_t nIndex = 0; nIndex < iterEntries->size(); ++nIndex) {
        const Json &jsEntry = (*iterEntries)[nIndex];
        const std::string strIndex = "entries[" + std::to_string(nIndex) + "]";
        if (!jsEntry.is_object()) {
            addGap(jsGaps, strIndex, kGapInvalidPayload);
            continue;
        }
        const std::string strPath = stringField(jsEntry, {"path"});
        const std::string strSha = stringField(jsEntry, {"sha256"});
        if (strPath.empty()) {
            addGap(jsGaps, strIndex, kGapInvalidPayload);
            continue;
        }
        std::string strEpisodeId;
        const MappingStatus status = resolveEpisodeId(
            vMappings, strPath, isSha256(strSha) ? strSha : std::string(),
            stringField(jsEntry, {"role"}), &package, strEpisodeId);
        if (status == MappingStatus::kFound) {
            addLink(jsLinks, "stored_as", Json{{"kind", "episode"}, {"id", strEpisodeId}},
                    jsSubject);
        } else if (status == MappingStatus::kMissing) {
            addGap(jsGaps, strIndex + ".episode_id", kGapReferenceMissing);
        } else {
            addGap(jsGaps, strIndex + ".episode_id", kGapAmbiguousReference);
        }
    }
    jsFact = std::move(jsFactValue);
    return finishFact(jsFact, jsLinks, jsGaps, strError);
}

// ---------------------------------------------------------------------------
// platform_conversion
// ---------------------------------------------------------------------------

bool projectPlatformConversion(const Json &jsConversionReport,
                               const Json &jsResultVersionManifest, const AdapterContext &ctx,
                               Json &jsFact, std::string &strError) {
    if (!jsConversionReport.is_object()) {
        strError = "转换报告必须是对象";
        return false;
    }
    // 失败任务不建立 converted_to：state/status 明确非成功即拒绝。
    const std::string strReportState = stringField(jsConversionReport, {"state", "status"});
    const std::string strContextState = stringField(ctx.m_jsConversionSources, {"state"});
    const auto isSucceeded = [](const std::string &strState) {
        return strState.empty() || strState == "SUCCEEDED" || strState == "succeeded";
    };
    if (!isSucceeded(strReportState) || !isSucceeded(strContextState)) {
        strError = "转换任务未成功，拒绝投影 converted_to";
        return false;
    }

    const auto iterSource = jsConversionReport.find("source");
    if (iterSource == jsConversionReport.end() || !iterSource->is_object()) {
        strError = "转换报告缺少 source 固定包版本";
        return false;
    }
    const std::string strSourceId = stringField(*iterSource, {"package_id", "id"});
    const Json *pSourceVersion = findField(*iterSource, {"version"});
    uint64_t u64SourceVersion = 0;
    if (!isId32(strSourceId) || pSourceVersion == nullptr ||
        !readUint(*pSourceVersion, u64SourceVersion) || u64SourceVersion == 0) {
        strError = "转换报告 source 缺少合法 package_id/version";
        return false;
    }

    PackageRef resultRef;
    bool bResultFound = false;
    if (!resolvePackageRef(jsResultVersionManifest, {"result_ref", "package_ref", "result"},
                           resultRef, bResultFound, strError)) {
        return false;
    }
    PackageRef ctxResult;
    bool bCtxResultFound = false;
    if (!resolvePackageRef(ctx.m_jsConversionSources, {"result_ref"}, ctxResult, bCtxResultFound,
                           strError)) {
        return false;
    }
    if (bResultFound && bCtxResultFound && !samePackageRef(resultRef, ctxResult)) {
        strError = "转换结果包引用与上下文不一致";
        return false;
    }
    if (!bResultFound && bCtxResultFound) {
        resultRef = ctxResult;
        bResultFound = true;
    }
    if (!bResultFound) {
        strError = "缺少成功转换的结果包固定版本";
        return false;
    }

    const std::vector<IngestMapping> vMappings = parseEpisodeMap(ctx.m_jsEpisodeMap);

    // 报告中的摘要别名只能作为待核对声明；冻结 source_ref 才是 converted_to 的权威 pin。
    std::string strReportDigest;
    bool bHasReportDigest = false;
    for (const char *szKey : {"manifest_digest", "digest"}) {
        const auto iter = iterSource->find(szKey);
        if (iter == iterSource->end()) {
            continue;
        }
        if (!iter->is_string() || !isSha256(iter->get<std::string>())) {
            strError = "转换报告 source 的 manifest_digest/digest 必须是合法 SHA-256";
            return false;
        }
        const std::string strValue = iter->get<std::string>();
        if (bHasReportDigest && strValue != strReportDigest) {
            strError = "转换报告 source 同时声明了互相矛盾的摘要别名";
            return false;
        }
        strReportDigest = strValue;
        bHasReportDigest = true;
    }
    PackageRef ctxSource;
    bool bCtxSourceFound = false;
    if (!resolvePackageRef(ctx.m_jsConversionSources, {"source_ref"}, ctxSource, bCtxSourceFound,
                           strError)) {
        return false;
    }
    std::string strSourceDigest;
    if (bCtxSourceFound) {
        if (ctxSource.m_strId != strSourceId ||
            ctxSource.m_u64Version != u64SourceVersion) {
            strError = "转换报告 source 与上下文冻结来源不一致";
            return false;
        }
        if (bHasReportDigest && strReportDigest != ctxSource.m_strDigest) {
            strError = "转换报告声明的来源摘要与冻结来源不一致";
            return false;
        }
        strSourceDigest = ctxSource.m_strDigest;
    } else if (bHasReportDigest) {
        strSourceDigest = strReportDigest;
    }
    if (!isSha256(strSourceDigest)) {
        for (const IngestMapping &mapping : vMappings) {
            if (mapping.m_bHasPackage && mapping.m_package.m_strId == strSourceId &&
                mapping.m_package.m_u64Version == u64SourceVersion) {
                strSourceDigest = mapping.m_package.m_strDigest;
                break;
            }
        }
    }

    const Json jsSubject = packageEntityRef(resultRef);
    const Json jsSourceRef = Json{{"package_id", resultRef.m_strId},
                                  {"version", resultRef.m_u64Version},
                                  {"manifest_digest", resultRef.m_strDigest}};
    const std::string strReportSha = lookupSourceSha256(ctx, "conversion/report.json");
    if (strReportSha.empty()) {
        strError = "缺少转换报告源文件字节摘要：conversion/report.json";
        return false;
    }
    Json jsFactValue = baseFact("platform_conversion",
                                composeNativeId("platform_conversion",
                                                resultRef.m_strId + "/v" +
                                                    std::to_string(resultRef.m_u64Version) +
                                                    "/completed",
                                                Json{{"package_id", resultRef.m_strId},
                                                     {"version", resultRef.m_u64Version},
                                                     {"status", "completed"}}),
                                jsSubject, jsSourceRef, Json(),
                                sourceLocator("conversion/report.json", strReportSha,
                                              "json_pointer", Json("")));

    Json jsLinks = Json::array();
    Json jsGaps = Json::array();

    // converted_to：仅当源包摘要已知（已冻结固定版本）才建立。
    if (isSha256(strSourceDigest)) {
        const PackageRef sourceRef{strSourceId, u64SourceVersion, strSourceDigest};
        addLink(jsLinks, "converted_to", packageEntityRef(sourceRef), jsSubject);
    } else {
        addGap(jsGaps, "converted_to.source_digest", kGapReferenceMissing);
    }

    const Json *pProvenance = findField(jsConversionReport, {"provenance"});
    const Json *pEpisodeMap = nullptr;
    if (pProvenance != nullptr && pProvenance->is_object()) {
        pEpisodeMap = findField(*pProvenance, {"episode_map"});
    }
    if (pEpisodeMap == nullptr) {
        // 兼容旧报告：episode_map 位于顶层。
        pEpisodeMap = findField(jsConversionReport, {"episode_map"});
    }
    std::string strHdf5Digest;
    if (pProvenance != nullptr && pProvenance->is_object()) {
        strHdf5Digest = stringField(*pProvenance, {"hdf5_digest"});
    }
    if (!isSha256(strHdf5Digest)) {
        strHdf5Digest.clear();
    }

    if (pEpisodeMap == nullptr || !pEpisodeMap->is_array()) {
        addGap(jsGaps, "episode_map", kGapReferenceMissing);
    } else {
        for (size_t nIndex = 0; nIndex < pEpisodeMap->size(); ++nIndex) {
            const Json &jsEntry = (*pEpisodeMap)[nIndex];
            const std::string strIndex = "episode_map[" + std::to_string(nIndex) + "]";
            if (!jsEntry.is_object()) {
                addGap(jsGaps, strIndex, kGapInvalidPayload);
                continue;
            }
            const Json *pEpisodeIndex = findField(jsEntry, {"episode_index"});
            uint64_t u64EpisodeIndex = 0;
            const std::string strPath = stringField(jsEntry, {"path", "file", "hdf5_path"});
            if (pEpisodeIndex == nullptr || !readUint(*pEpisodeIndex, u64EpisodeIndex) ||
                strPath.empty()) {
                addGap(jsGaps, strIndex, kGapInvalidPayload);
                continue;
            }
            const PackageRef sourcePackage{strSourceId, u64SourceVersion, std::string()};
            std::string strEpisodeId;
            const MappingStatus status = resolveEpisodeId(
                vMappings, strPath, strHdf5Digest, "raw", &sourcePackage, strEpisodeId);
            if (status == MappingStatus::kAmbiguous) {
                addGap(jsGaps, strIndex + ".episode_id", kGapAmbiguousReference);
                continue;
            }
            if (status == MappingStatus::kMissing) {
                addGap(jsGaps, strIndex + ".episode_id", kGapReferenceMissing);
                continue;
            }
            const Json jsDerived = derivedEpisodeRef(resultRef.m_strId, resultRef.m_u64Version,
                                                     u64EpisodeIndex, resultRef.m_strDigest);
            addLink(jsLinks, "derived_from", jsDerived,
                    Json{{"kind", "episode"}, {"id", strEpisodeId}});
            addLink(jsLinks, "materialized_in", jsDerived, jsSubject);
        }
    }

    // 源帧/时间范围未随报告提供时明确记录口径，不推断。
    const Json *pFrameMap = nullptr;
    const Json *pTimeRange = nullptr;
    if (pProvenance != nullptr && pProvenance->is_object()) {
        pFrameMap = findField(*pProvenance, {"source_frame_map", "frame_map"});
        pTimeRange = findField(*pProvenance, {"source_time_range", "time_range"});
    }
    if (pFrameMap == nullptr) {
        pFrameMap = findField(jsConversionReport, {"source_frame_map", "frame_map"});
    }
    if (pTimeRange == nullptr) {
        pTimeRange = findField(jsConversionReport, {"source_time_range", "time_range"});
    }
    if (pFrameMap == nullptr) {
        addGap(jsGaps, "source_frame_map", kGapNotRecorded);
    }
    if (pTimeRange == nullptr) {
        addGap(jsGaps, "source_time_range", kGapNotRecorded);
    }

    jsFact = std::move(jsFactValue);
    return finishFact(jsFact, jsLinks, jsGaps, strError);
}

// ---------------------------------------------------------------------------
// platform_annotation
// ---------------------------------------------------------------------------

bool projectPlatformAnnotation(const Json &jsAnnotationVersion, const Json &jsEpisodeEntry,
                               const AdapterContext &ctx, Json &jsFact, std::string &strError) {
    if (!jsAnnotationVersion.is_object()) {
        strError = "标注固定身份必须是对象";
        return false;
    }
    const Json *pBase = &jsAnnotationVersion;
    const Json *pNested = findField(jsAnnotationVersion, {"annotation_submission", "submission"});
    if (pNested != nullptr && pNested->is_object()) {
        pBase = pNested;
    }
    const std::string strPackageId = stringField(*pBase, {"package_id", "id"});
    const Json *pVersion = findField(*pBase, {"version", "package_version"});
    const Json *pEpisodeIndex = findField(*pBase, {"episode_index"});
    uint64_t u64Version = 0;
    uint64_t u64EpisodeIndex = 0;
    if (!isId32(strPackageId) || pVersion == nullptr || !readUint(*pVersion, u64Version) ||
        u64Version == 0 || pEpisodeIndex == nullptr ||
        !readUint(*pEpisodeIndex, u64EpisodeIndex)) {
        strError = "标注固定身份缺少合法 package_id/version/episode_index";
        return false;
    }
    const std::string strAnnotationDigest = stringField(*pBase, {"annotation_digest", "digest"});
    if (!isSha256(strAnnotationDigest)) {
        strError = "标注固定身份缺少合法 annotation_digest";
        return false;
    }

    // 固定包版本摘要：先取显式固定包引用，再按同包同版本从转换结果补齐。
    std::string strManifestDigest = stringField(jsAnnotationVersion, {"manifest_digest"});
    if (!isSha256(strManifestDigest)) {
        strManifestDigest = stringField(*pBase, {"manifest_digest"});
    }
    if (!isSha256(strManifestDigest)) {
        for (const char *szKey : {"source_ref", "package_ref"}) {
            const Json *pRef = findField(jsAnnotationVersion, {szKey});
            if (pRef == nullptr || !pRef->is_object()) {
                continue;
            }
            PackageRef annotationPackage;
            bool bPackageFound = false;
            if (!extractPackageRefObject(*pRef, annotationPackage, bPackageFound, strError)) {
                return false;
            }
            if (!bPackageFound) {
                continue;
            }
            if (annotationPackage.m_strId != strPackageId ||
                annotationPackage.m_u64Version != u64Version) {
                strError = "标注固定包版本与来源引用不一致";
                return false;
            }
            strManifestDigest = annotationPackage.m_strDigest;
        }
    }
    if (!isSha256(strManifestDigest)) {
        PackageRef conversionResult;
        bool bResultFound = false;
        if (!resolvePackageRef(ctx.m_jsConversionSources, {"result_ref"}, conversionResult,
                               bResultFound, strError)) {
            return false;
        }
        if (bResultFound && conversionResult.m_strId == strPackageId &&
            conversionResult.m_u64Version == u64Version) {
            strManifestDigest = conversionResult.m_strDigest;
        }
    }
    if (!isSha256(strManifestDigest)) {
        strError = "标注提交缺少固定包版本 manifest_digest";
        return false;
    }

    if (!jsEpisodeEntry.is_object()) {
        strError = "正式 JSONL 选中行必须是对象";
        return false;
    }
    const Json *pEntrySchemaVersion = findField(jsEpisodeEntry, {"schema_version"});
    if (pEntrySchemaVersion != nullptr) {
        uint64_t u64SchemaVersion = 0;
        if (!readUint(*pEntrySchemaVersion, u64SchemaVersion) || u64SchemaVersion != 1) {
            strError = "正式 JSONL 选中行的 schema_version 不是 1";
            return false;
        }
    }
    const Json *pEntryIndex = findField(jsEpisodeEntry, {"episode_index"});
    uint64_t u64EntryIndex = 0;
    if (pEntryIndex == nullptr || !readUint(*pEntryIndex, u64EntryIndex)) {
        strError = "正式 JSONL 选中行缺少 episode_index";
        return false;
    }
    uint64_t u64Line = 1;
    if (const Json *pLine = findField(jsEpisodeEntry, {"line", "jsonl_line"})) {
        if (!readUint(*pLine, u64Line) || u64Line == 0) {
            strError = "正式 JSONL 行号必须是正整数";
            return false;
        }
    } else if (const Json *pVersionLine = findField(*pBase, {"line", "jsonl_line"})) {
        if (!readUint(*pVersionLine, u64Line) || u64Line == 0) {
            strError = "正式 JSONL 行号必须是正整数";
            return false;
        }
    }

    const std::string strSourceSha = lookupSourceSha256(ctx, "annotation/events.jsonl");
    const Json jsSubject =
        annotationEntityRef(strPackageId, u64Version, u64EpisodeIndex, strAnnotationDigest);
    const Json jsSourceRef = Json{{"package_id", strPackageId},
                                  {"version", u64Version},
                                  {"manifest_digest", strManifestDigest}};
    const std::string strUseSha = strSourceSha.empty() ? strAnnotationDigest : strSourceSha;
    const Json jsSource =
        sourceLocator("annotation/events.jsonl", strUseSha, "jsonl_line", u64Line);
    Json jsFactValue = baseFact("platform_annotation",
                                composeNativeId("platform_annotation",
                                                strPackageId + "/v" + std::to_string(u64Version) +
                                                    "/episode/" +
                                                    std::to_string(u64EpisodeIndex) + "/submitted",
                                                Json{{"package_id", strPackageId},
                                                     {"version", u64Version},
                                                     {"episode_index", u64EpisodeIndex},
                                                     {"annotation_digest", strAnnotationDigest},
                                                     {"status", "submitted"}}),
                                jsSubject, jsSourceRef, Json(), jsSource);

    Json jsLinks = Json::array();
    Json jsGaps = Json::array();
    if (!strSourceSha.empty() && strSourceSha != strAnnotationDigest) {
        addGap(jsGaps, "annotation_digest", kGapDigestMismatch);
    }
    if (u64EntryIndex != u64EpisodeIndex) {
        addGap(jsGaps, "episode_index", kGapValueMismatch);
    } else {
        const Json jsDerived =
            derivedEpisodeRef(strPackageId, u64Version, u64EpisodeIndex, strManifestDigest);
        addLink(jsLinks, "annotated_as", jsDerived, jsSubject);
    }

    jsFact = std::move(jsFactValue);
    return finishFact(jsFact, jsLinks, jsGaps, strError);
}

// ---------------------------------------------------------------------------
// platform_qc
// ---------------------------------------------------------------------------

bool readQcEpisodeIndex(const Json &jsQcEpisode, uint64_t &u64EpisodeIndex,
                        std::string &strError) {
    const Json *pTop = findField(jsQcEpisode, {"episode_index"});
    const Json *pIdentity = nullptr;
    const auto iterIdentity = jsQcEpisode.find("identity");
    if (iterIdentity != jsQcEpisode.end() && iterIdentity->is_object()) {
        pIdentity = findField(*iterIdentity, {"episode_index"});
    }
    uint64_t u64Top = 0;
    uint64_t u64Identity = 0;
    const bool bTopValid = pTop != nullptr && readUint(*pTop, u64Top);
    const bool bIdentityValid = pIdentity != nullptr && readUint(*pIdentity, u64Identity);
    if (pTop != nullptr && !bTopValid) {
        strError = "QC 单集对象顶层 episode_index 非法";
        return false;
    }
    if (pIdentity != nullptr && !bIdentityValid) {
        strError = "QC 单集对象 identity.episode_index 非法";
        return false;
    }
    uint64_t u64SchemaVersion = 0;
    const Json *pSchemaVersion = findField(jsQcEpisode, {"schema_version"});
    const bool bSchema2 = pSchemaVersion != nullptr
                          && readUint(*pSchemaVersion, u64SchemaVersion)
                          && u64SchemaVersion == 2;
    if (bSchema2) {
        if (!bIdentityValid) {
            strError = "QC schema2 单集对象缺少合法 identity.episode_index";
            return false;
        }
        if (bTopValid && u64Top != u64Identity) {
            strError = "QC schema2 episode_index 顶层与 identity 冲突";
            return false;
        }
        u64EpisodeIndex = u64Identity;
        return true;
    }
    // schema1 及旧调用仍以顶层字段为准；若同时存在 identity 且不一致，拒绝而不是猜测。
    if (!bTopValid) {
        strError = "QC 单集对象缺少合法 episode_index";
        return false;
    }
    if (bIdentityValid && u64Top != u64Identity) {
        strError = "QC episode_index 顶层与 identity 冲突";
        return false;
    }
    u64EpisodeIndex = u64Top;
    return true;
}

// 读取 QC 报告的“被检标注摘要”：schema2 以 inputs.annotation.digest 为准，
// schema1/旧报告以顶层 annotation_digest 为准。另一形态若同时出现且不一致，返回
// kConflict（由调用方按既有 annotation gap 策略 fail closed，不猜、不建链接）。
enum class QcAnnotationDigestStatus { kOk, kMissing, kConflict };

QcAnnotationDigestStatus readQcAnnotationDigest(const Json &jsQcEpisode, bool bSchema2,
                                                std::string &strDigest) {
    const Json *pNested = nullptr;
    const auto iterInputs = jsQcEpisode.find("inputs");
    if (iterInputs != jsQcEpisode.end() && iterInputs->is_object()) {
        const auto iterAnnotation = iterInputs->find("annotation");
        if (iterAnnotation != iterInputs->end() && iterAnnotation->is_object()) {
            pNested = findField(*iterAnnotation, {"digest"});
        }
    }
    const Json *pTop = findField(jsQcEpisode, {"annotation_digest"});
    const Json *pPrimary = bSchema2 ? pNested : pTop;
    const Json *pSecondary = bSchema2 ? pTop : pNested;
    if (pPrimary == nullptr || pPrimary->is_null() || !pPrimary->is_string()) {
        return QcAnnotationDigestStatus::kMissing;
    }
    strDigest = pPrimary->get<std::string>();
    if (!isSha256(strDigest)) {
        return QcAnnotationDigestStatus::kMissing;
    }
    if (pSecondary != nullptr && !pSecondary->is_null()) {
        if (!pSecondary->is_string() || pSecondary->get<std::string>() != strDigest) {
            return QcAnnotationDigestStatus::kConflict;
        }
    }
    return QcAnnotationDigestStatus::kOk;
}

bool projectPlatformQc(const Json &jsQcIndexEntry, const Json &jsQcEpisode,
                       const Json &jsAnnotationRef, const AdapterContext &ctx, Json &jsFact,
                       std::string &strError) {
    if (!jsQcEpisode.is_object()) {
        strError = "QC 单集对象必须是对象";
        return false;
    }
    uint64_t u64EpisodeIndex = 0;
    if (!readQcEpisodeIndex(jsQcEpisode, u64EpisodeIndex, strError)) {
        return false;
    }
    // source_ref 是 QC 结果包的固定版本，不是被检 source 包；索引须携带结果包引用。
    PackageRef qcPackage;
    bool bPackageFound = false;
    if (jsQcIndexEntry.is_object()) {
        if (!resolvePackageRef(jsQcIndexEntry,
                               {"result_ref", "qc_ref", "package_ref", "qc_package", "result"},
                               qcPackage, bPackageFound, strError)) {
            return false;
        }
    }
    if (!bPackageFound) {
        strError = "QC 索引缺少 QC 结果包固定版本";
        return false;
    }

    // §17.2：主体摘要取完整单集对象的 JCS，不取索引汇总行或 decision 子对象。
    const std::string strQcDigest = sha256Hex(canonicalJson(jsQcEpisode));
    const std::string strSourcePath = "qc/episodes/" + zeroPad(u64EpisodeIndex, 6) + ".json";
    std::string strSourceSha = lookupSourceSha256(ctx, strSourcePath);
    if (strSourceSha.empty()) {
        const std::string strReportSha = stringField(jsQcIndexEntry, {"report_sha256"});
        if (isSha256(strReportSha)) {
            strSourceSha = strReportSha;
        }
    }
    if (strSourceSha.empty()) {
        strError = "缺少 QC 单集文件字节摘要：" + strSourcePath;
        return false;
    }

    const Json jsSubject =
        qcEntityRef(qcPackage.m_strId, qcPackage.m_u64Version, u64EpisodeIndex, strQcDigest);
    const Json jsSourceRef = Json{{"package_id", qcPackage.m_strId},
                                  {"version", qcPackage.m_u64Version},
                                  {"manifest_digest", qcPackage.m_strDigest}};
    Json jsFactValue =
        baseFact("platform_qc",
                 composeNativeId("platform_qc",
                                 qcPackage.m_strId + "/v" +
                                     std::to_string(qcPackage.m_u64Version) + "/episode/" +
                                     std::to_string(u64EpisodeIndex) + "/completed",
                                 Json{{"package_id", qcPackage.m_strId},
                                      {"version", qcPackage.m_u64Version},
                                      {"episode_index", u64EpisodeIndex},
                                      {"digest", strQcDigest},
                                      {"status", "completed"}}),
                 jsSubject, jsSourceRef, Json(),
                 sourceLocator(strSourcePath, strSourceSha, "json_pointer", Json("")));

    Json jsLinks = Json::array();
    Json jsGaps = Json::array();
    Json jsResolvedAnnotation;
    const RefStatus annotationStatus =
        resolveAnnotationRef(jsAnnotationRef, u64EpisodeIndex, jsResolvedAnnotation);
    if (annotationStatus == RefStatus::kAbsent) {
        addGap(jsGaps, "annotation_ref", kGapReferenceMissing);
    } else if (annotationStatus == RefStatus::kInvalid) {
        addGap(jsGaps, "annotation_ref", kGapInvalidPayload);
    } else {
        uint64_t u64SchemaVersion = 0;
        const Json *pSchemaVersion = findField(jsQcEpisode, {"schema_version"});
        const bool bSchema2 = pSchemaVersion != nullptr &&
                              readUint(*pSchemaVersion, u64SchemaVersion) &&
                              u64SchemaVersion == 2;
        std::string strEpisodeAnnotation;
        const QcAnnotationDigestStatus digestStatus =
            readQcAnnotationDigest(jsQcEpisode, bSchema2, strEpisodeAnnotation);
        uint64_t u64AnnotationIndex = 0;
        const Json *pAnnotationIndex = findField(jsResolvedAnnotation, {"episode_index"});
        if (digestStatus == QcAnnotationDigestStatus::kMissing) {
            addGap(jsGaps, "annotation_ref", kGapReferenceMissing);
        } else if (digestStatus == QcAnnotationDigestStatus::kConflict ||
                   strEpisodeAnnotation != stringField(jsResolvedAnnotation, {"digest"})) {
            addGap(jsGaps, "annotation_ref.digest", kGapDigestMismatch);
        } else if (pAnnotationIndex == nullptr ||
                   !readUint(*pAnnotationIndex, u64AnnotationIndex) ||
                   u64AnnotationIndex != u64EpisodeIndex) {
            addGap(jsGaps, "annotation_ref.episode_index", kGapValueMismatch);
        } else {
            addLink(jsLinks, "checked_by", jsResolvedAnnotation, jsSubject);
        }
    }

    jsFact = std::move(jsFactValue);
    return finishFact(jsFact, jsLinks, jsGaps, strError);
}

// ---------------------------------------------------------------------------
// platform_review
// ---------------------------------------------------------------------------

bool projectPlatformReview(const Json &jsReviewBody, const AdapterContext &ctx, Json &jsFact,
                           std::string &strError) {
    if (!jsReviewBody.is_object()) {
        strError = "审核正文必须是对象";
        return false;
    }
    const std::string strReviewId = stringField(jsReviewBody, {"review_id"});
    if (strReviewId.empty() || strReviewId.size() > kMaxBusinessIdBytes ||
        !isValidUtf8Text(strReviewId)) {
        strError = "审核正文缺少合法 review_id";
        return false;
    }
    const std::string strPackageId = stringField(jsReviewBody, {"package_id"});
    if (!isId32(strPackageId)) {
        strError = "审核正文缺少合法 package_id";
        return false;
    }
    const Json *pReviewSeq = findField(jsReviewBody, {"review_seq"});
    const Json *pEpisodeIndex = findField(jsReviewBody, {"episode_index"});
    uint64_t u64ReviewSeq = 0;
    uint64_t u64EpisodeIndex = 0;
    if (pReviewSeq == nullptr || !readUint(*pReviewSeq, u64ReviewSeq) || u64ReviewSeq == 0 ||
        pEpisodeIndex == nullptr || !readUint(*pEpisodeIndex, u64EpisodeIndex)) {
        strError = "审核正文缺少合法 review_seq/episode_index";
        return false;
    }

    // §17.5：WORKFLOW_HISTORY 副本为原正文 JCS 字节 + LF。
    const std::string strBodySha = sha256Hex(canonicalJson(jsReviewBody) + "\n");
    const std::string strSourcePath = "workflow/reviews/" + strReviewId + ".json";
    const Json jsSubject = Json{{"kind", "review"}, {"id", strReviewId}};
    const Json jsNativeRef = Json{{"kind", "WORKFLOW_HISTORY"},
                                  {"package_id", strPackageId},
                                  {"episode_index", u64EpisodeIndex},
                                  {"review_id", strReviewId},
                                  {"review_seq", u64ReviewSeq},
                                  {"sha256", strBodySha}};
    Json jsFactValue =
        baseFact("platform_review",
                 composeNativeId("platform_review",
                                 strReviewId + "/seq" + std::to_string(u64ReviewSeq),
                                 Json{{"review_id", strReviewId},
                                      {"review_seq", u64ReviewSeq}}),
                 jsSubject, Json(), jsNativeRef,
                 sourceLocator(strSourcePath, strBodySha, "json_pointer", Json("")));

    Json jsLinks = Json::array();
    Json jsGaps = Json::array();
    const Json *pQcRef = findField(jsReviewBody, {"qc_ref"});
    if (pQcRef == nullptr || pQcRef->is_null() || !pQcRef->is_object()) {
        addGap(jsGaps, "qc_ref", kGapReferenceMissing);
    } else {
        const std::string strQcId = stringField(*pQcRef, {"package_id", "id"});
        const Json *pQcVersion = findField(*pQcRef, {"version"});
        const Json *pQcIndex = findField(*pQcRef, {"episode_index"});
        uint64_t u64QcVersion = 0;
        uint64_t u64QcIndex = u64EpisodeIndex;
        if (pQcIndex != nullptr && !readUint(*pQcIndex, u64QcIndex)) {
            u64QcIndex = u64EpisodeIndex;
        }
        std::string strQcDigest = stringField(*pQcRef, {"digest"});
        if (!isSha256(strQcDigest) && isId32(strQcId) && pQcVersion != nullptr &&
            readUint(*pQcVersion, u64QcVersion) && u64QcVersion != 0) {
            // QC 实体摘要无法从 qc_ref 重算，取已冻结的 QC 事实。
            strQcDigest = lookupQcDigest(ctx, strQcId, u64QcVersion, u64QcIndex);
        }
        if (!isId32(strQcId) || pQcVersion == nullptr || !readUint(*pQcVersion, u64QcVersion) ||
            u64QcVersion == 0) {
            addGap(jsGaps, "qc_ref", kGapReferenceMissing);
        } else if (u64QcIndex != u64EpisodeIndex) {
            addGap(jsGaps, "qc_ref.episode_index", kGapValueMismatch);
        } else if (!isSha256(strQcDigest)) {
            addGap(jsGaps, "qc_ref.digest", kGapReferenceMissing);
        } else {
            const Json jsQcRef = qcEntityRef(strQcId, u64QcVersion, u64QcIndex, strQcDigest);
            addLink(jsLinks, "reviewed_by", jsQcRef, jsSubject);
        }
    }

    jsFact = std::move(jsFactValue);
    return finishFact(jsFact, jsLinks, jsGaps, strError);
}

// ---------------------------------------------------------------------------
// platform_snapshot
// ---------------------------------------------------------------------------

bool projectPlatformSnapshot(const Json &jsSnapshot, const Json &jsSplits,
                             const AdapterContext &ctx, Json &jsFact, std::string &strError) {
    if (!jsSnapshot.is_object()) {
        strError = "冻结快照必须是对象";
        return false;
    }
    const std::string strSnapshotId = stringField(jsSnapshot, {"snapshot_id"});
    if (strSnapshotId.empty() || strSnapshotId.size() > kMaxBusinessIdBytes ||
        !isValidUtf8Text(strSnapshotId)) {
        strError = "冻结快照缺少合法 snapshot_id";
        return false;
    }
    std::string strExportSha = lookupSourceSha256(ctx, "snapshot.json");
    if (strExportSha.empty()) {
        const std::string strInlineSha = stringField(jsSnapshot, {"sha256", "export_sha256"});
        if (isSha256(strInlineSha)) {
            strExportSha = strInlineSha;
        }
    }
    if (strExportSha.empty()) {
        strError = "缺少冻结快照导出文件字节摘要：snapshot.json";
        return false;
    }
    const Json *pEpisodes = findField(jsSnapshot, {"episodes"});
    if (pEpisodes != nullptr && !pEpisodes->is_array()) {
        strError = "冻结快照 episodes 必须是数组";
        return false;
    }

    const Json jsSubject =
        Json{{"kind", "snapshot"}, {"id", strSnapshotId}, {"digest", strExportSha}};
    const Json jsNativeRef = Json{{"kind", "SNAPSHOT_EXPORT"},
                                  {"snapshot_id", strSnapshotId},
                                  {"sha256", strExportSha}};
    Json jsFactValue = baseFact("platform_snapshot",
                                composeNativeId("platform_snapshot", strSnapshotId + "/frozen",
                                                Json{{"snapshot_id", strSnapshotId},
                                                     {"digest", strExportSha},
                                                     {"status", "frozen"}}),
                                jsSubject, Json(), jsNativeRef,
                                sourceLocator("snapshot.json", strExportSha, "json_pointer",
                                              Json("")));

    Json jsLinks = Json::array();
    Json jsGaps = Json::array();
    std::vector<std::pair<size_t, std::string>> vMemberEpisodeIds;
    if (pEpisodes == nullptr) {
        addGap(jsGaps, "episodes", kGapReferenceMissing);
    } else {
        for (size_t nIndex = 0; nIndex < pEpisodes->size(); ++nIndex) {
            const Json &jsEpisode = (*pEpisodes)[nIndex];
            const std::string strIndex = "episodes[" + std::to_string(nIndex) + "]";
            if (!jsEpisode.is_object()) {
                addGap(jsGaps, strIndex, kGapInvalidPayload);
                continue;
            }
            const std::string strEvidenceFile = stringField(jsEpisode, {"evidence_file"});
            if (strEvidenceFile.empty()) {
                addGap(jsGaps, strIndex + ".evidence_file", kGapReferenceMissing);
                continue;
            }
            // 证据正文由引擎读取后经上下文提供；成员内嵌 evidence 仅用于离线投影。
            const Json *pEvidence = findField(jsEpisode, {"evidence"});
            if (pEvidence == nullptr || !pEvidence->is_object()) {
                if (ctx.m_jsSnapshotEvidence.is_object()) {
                    const auto iterEvidence = ctx.m_jsSnapshotEvidence.find(strEvidenceFile);
                    if (iterEvidence != ctx.m_jsSnapshotEvidence.end() &&
                        iterEvidence->is_object()) {
                        pEvidence = &*iterEvidence;
                    }
                }
            }
            if (pEvidence == nullptr || !pEvidence->is_object()) {
                addGap(jsGaps, strIndex + ".evidence_file", kGapReferenceMissing);
                continue;
            }
            const std::string strEvidenceSha = stringField(jsEpisode, {"evidence_sha256"});
            const std::string strActualEvidenceSha = lookupSourceSha256(ctx, strEvidenceFile);
            if (hasAnyField(jsEpisode, {"evidence_sha256"}) && !isSha256(strEvidenceSha)) {
                addGap(jsGaps, strIndex + ".evidence_sha256", kGapInvalidPayload);
                continue;
            }
            if (isSha256(strEvidenceSha) && !strActualEvidenceSha.empty() &&
                strEvidenceSha != strActualEvidenceSha) {
                addGap(jsGaps, strIndex + ".evidence_sha256", kGapDigestMismatch);
                continue;
            }
            const Json *pLerobot = findField(*pEvidence, {"lerobot"});
            Json jsMemberRef;
            uint64_t u64MemberIndex = 0;
            if (pLerobot == nullptr || !pLerobot->is_object() ||
                !buildSnapshotMember(*pLerobot, jsMemberRef, u64MemberIndex)) {
                addGap(jsGaps, strIndex + ".lerobot", kGapReferenceMissing);
                continue;
            }
            addLink(jsLinks, "snapshot_contains", jsSubject, jsMemberRef);

            const std::string strSnapshotEpisodeId = stringField(jsEpisode, {"episode_id"});
            const std::string strEvidenceEpisodeId = stringField(*pEvidence, {"episode_id"});
            if (!strSnapshotEpisodeId.empty() && !strEvidenceEpisodeId.empty() &&
                strSnapshotEpisodeId != strEvidenceEpisodeId) {
                addGap(jsGaps, strIndex + ".episode_id", kGapValueMismatch);
            }
            const std::string strMemberEpisodeId =
                !strSnapshotEpisodeId.empty() ? strSnapshotEpisodeId : strEvidenceEpisodeId;
            if (strMemberEpisodeId.empty()) {
                addGap(jsGaps, strIndex + ".episode_id", kGapReferenceMissing);
            } else {
                vMemberEpisodeIds.emplace_back(nIndex, strMemberEpisodeId);
            }

            Json jsBucket;
            if (ctx.m_jsEvidenceRefs.is_object()) {
                const auto iterBucket = ctx.m_jsEvidenceRefs.find(strEvidenceFile);
                if (iterBucket != ctx.m_jsEvidenceRefs.end() && iterBucket->is_object()) {
                    jsBucket = *iterBucket;
                }
            }
            const Json *pAnnotation = findField(*pEvidence, {"annotation"});
            if (pAnnotation != nullptr && pAnnotation->is_object()) {
                Json jsAnnotationRef;
                if (buildSnapshotAnnotationRef(*pAnnotation, u64MemberIndex, jsAnnotationRef)) {
                    addLink(jsLinks, "snapshot_uses_evidence", jsSubject, jsAnnotationRef,
                            {"ADMISSION"});
                } else {
                    uint64_t u64AnnotationIndex = 0;
                    const Json *pAnnotationIndex =
                        findField(*pAnnotation, {"episode_index"});
                    if (pAnnotationIndex != nullptr &&
                        readUint(*pAnnotationIndex, u64AnnotationIndex) &&
                        u64AnnotationIndex != u64MemberIndex) {
                        addGap(jsGaps, strIndex + ".annotation.episode_index",
                               kGapValueMismatch);
                    } else {
                        addGap(jsGaps, strIndex + ".annotation.digest", kGapReferenceMissing);
                    }
                }
            }
            const Json *pQc = findField(*pEvidence, {"qc"});
            if (pQc != nullptr && pQc->is_object()) {
                Json jsQcRef;
                if (buildSnapshotQcRef(*pQc, u64MemberIndex, ctx, jsBucket, jsQcRef)) {
                    addLink(jsLinks, "snapshot_uses_evidence", jsSubject, jsQcRef,
                            {"ADMISSION"});
                } else {
                    addGap(jsGaps, strIndex + ".qc.digest", kGapReferenceMissing);
                }
            }
            const Json *pReview = findField(*pEvidence, {"review"});
            if (pReview != nullptr && pReview->is_object()) {
                uint64_t u64ReviewIndex = 0;
                const Json *pReviewIndex = findField(*pReview, {"episode_index"});
                Json jsReviewRef;
                if (pReviewIndex != nullptr && readUint(*pReviewIndex, u64ReviewIndex) &&
                    u64ReviewIndex != u64MemberIndex) {
                    addGap(jsGaps, strIndex + ".review.episode_index", kGapValueMismatch);
                } else if (buildSnapshotReviewRef(*pReview, jsBucket, jsReviewRef)) {
                    addLink(jsLinks, "snapshot_uses_evidence", jsSubject, jsReviewRef,
                            {"ADMISSION"});
                } else {
                    addGap(jsGaps, strIndex + ".review.review_id", kGapReferenceMissing);
                }
            }
        }
    }

    // 固定 splits.json：成员只按 episode_id 映射，不重新划分。
    if (!jsSplits.is_object()) {
        addGap(jsGaps, "splits", kGapReferenceMissing);
    } else {
        const std::string strSplitsSnapshotId = stringField(jsSplits, {"snapshot_id"});
        if (!strSplitsSnapshotId.empty() && strSplitsSnapshotId != strSnapshotId) {
            addGap(jsGaps, "splits.snapshot_id", kGapValueMismatch);
        }
        const std::string strSplitsFile = stringField(jsSnapshot, {"splits_file"});
        const std::string strSplitsSha = stringField(jsSnapshot, {"splits_sha256"});
        if (!strSplitsFile.empty() && isSha256(strSplitsSha)) {
            const std::string strActualSplitsSha = lookupSourceSha256(ctx, strSplitsFile);
            if (!strActualSplitsSha.empty() && strActualSplitsSha != strSplitsSha) {
                addGap(jsGaps, "splits_sha256", kGapDigestMismatch);
            }
        }
        const std::vector<SplitEntry> vSplits = collectSplits(jsSplits);
        for (const auto &pairMember : vMemberEpisodeIds) {
            size_t nMatches = 0;
            for (const SplitEntry &entry : vSplits) {
                if (entry.m_strEpisodeId == pairMember.second) {
                    ++nMatches;
                }
            }
            const std::string strIndex = "episodes[" + std::to_string(pairMember.first) + "]";
            if (nMatches == 0) {
                addGap(jsGaps, strIndex + ".split", kGapReferenceMissing);
            } else if (nMatches > 1) {
                addGap(jsGaps, strIndex + ".split", kGapAmbiguousReference);
            }
        }
    }

    jsFact = std::move(jsFactValue);
    return finishFact(jsFact, jsLinks, jsGaps, strError);
}

}  // namespace sp::engine::lineage
