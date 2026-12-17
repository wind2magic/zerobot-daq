/**
 * @file recollection_evidence.cpp
 * @brief 复采预览只读证据归一化实现。
 *
 * 约束：
 *   - 只经调用方传入的两个只读访问器读取固定 artifact 与原生快照；不写库、不读时钟。
 *   - 顶层 `recollection-input.json` 严格有界；嵌套证据缺失/矛盾返回 200 诊断，不伪造
 *     `complete=true`。
 *   - 训练消费必须命中真实冻结快照成员，运行/恢复链必须根段在前且步区间连续；仅列入
 *     快照、部分 coverage、未知角色或迟到的使用记录都不构成完整覆盖。
 *   - 评估仅接受 `offline_validation` + `validation` + `val`；名单必须与权威冻结快照
 *     的 val 划分完全一致，案例按规范 source 聚合。
 */

#include "engine/recollection_evidence.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/crypto.h"
#include "common/pathcheck.h"

namespace sp {
namespace engine {
namespace {

using Json = nlohmann::json;

struct RecollectionError {
    int m_nStatus = 422;
    std::string m_strCode;
    std::string m_strMessage;
};

[[noreturn]] void failInput(const std::string &strCode, const std::string &strMessage) {
    throw RecollectionError{422, strCode, strMessage};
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

const Json *objectField(const Json &jsObject, const char *szKey) {
    if (!jsObject.is_object()) {
        return nullptr;
    }
    const auto iterField = jsObject.find(szKey);
    if (iterField == jsObject.end() || !iterField->is_object()) {
        return nullptr;
    }
    return &(*iterField);
}

const Json *arrayField(const Json &jsObject, const char *szKey) {
    if (!jsObject.is_object()) {
        return nullptr;
    }
    const auto iterField = jsObject.find(szKey);
    if (iterField == jsObject.end() || !iterField->is_array()) {
        return nullptr;
    }
    return &(*iterField);
}

bool hasBoundedString(const Json &jsObject, const char *szKey) {
    const std::string strValue = stringOf(jsObject, szKey);
    return !strValue.empty() && strValue.size() <= kRecollectionEvidenceMaxStringBytes;
}

struct IssueLog {
    std::vector<std::string> m_vecReasons;
    std::set<std::string> m_setReasons;
    std::vector<std::string> m_vecWarnings;
    std::set<std::string> m_setWarnings;

    void reason(const std::string &strCode) {
        if (m_setReasons.insert(strCode).second) {
            m_vecReasons.push_back(strCode);
        }
    }

    void warning(const std::string &strCode) {
        if (m_setWarnings.insert(strCode).second) {
            m_vecWarnings.push_back(strCode);
        }
    }

    bool empty() const { return m_vecReasons.empty(); }
};

// ---- 有界 JSON ----

void checkBoundedValue(const Json &jsValue, std::size_t nDepth, std::size_t &nNodes) {
    if (nDepth > 64 || ++nNodes > 65536) {
        throw RecollectionError{413, "recollection_input_too_large", "证据结构超过上限"};
    }
    if (jsValue.is_string()) {
        if (jsValue.get_ref<const std::string &>().size() >
            kRecollectionEvidenceMaxStringBytes) {
            throw RecollectionError{413, "recollection_input_too_large", "证据字符串超过上限"};
        }
        return;
    }
    if (jsValue.is_array()) {
        for (const Json &jsItem : jsValue) {
            checkBoundedValue(jsItem, nDepth + 1, nNodes);
        }
        return;
    }
    if (jsValue.is_object()) {
        for (auto iterItem = jsValue.begin(); iterItem != jsValue.end(); ++iterItem) {
            if (iterItem.key().size() > kRecollectionEvidenceMaxStringBytes) {
                throw RecollectionError{413, "recollection_input_too_large", "证据键超过上限"};
            }
            checkBoundedValue(iterItem.value(), nDepth + 1, nNodes);
        }
    }
}

Json parseBoundedBytes(std::string_view svBytes, const std::string &strWhat) {
    if (svBytes.size() > kRecollectionEvidenceMaxArtifactBytes) {
        throw RecollectionError{413, "recollection_input_too_large", strWhat + " 超过读取上限"};
    }
    if (svBytes.find('\0') != std::string_view::npos || !sp::isValidUtf8(svBytes)) {
        throw RecollectionError{422, "invalid_recollection_input", strWhat + " 不是合法 JSON"};
    }
    try {
        Json jsParsed = sp::parseJsonStrict(svBytes, strWhat);
        if (!jsParsed.is_object()) {
            throw RecollectionError{422, "invalid_recollection_input",
                                    strWhat + " 顶层必须是对象"};
        }
        std::size_t nNodes = 0;
        checkBoundedValue(jsParsed, 0, nNodes);
        return jsParsed;
    } catch (const RecollectionError &) {
        throw;
    } catch (const std::exception &) {
        throw RecollectionError{422, "invalid_recollection_input", strWhat + " 不是合法 JSON"};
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

bool validArtifactPath(const std::string &strPath) {
    if (strPath.empty() || strPath.size() > kRecollectionEvidenceMaxStringBytes) {
        return false;
    }
    try {
        sp::validateManifestPath(strPath);
        return true;
    } catch (const std::exception &) {
        return false;
    }
}

bool parseFixedRef(const Json &jsRef, FixedRef &refOut) {
    if (!jsRef.is_object()) {
        return false;
    }
    const std::string strPackageId = stringOf(jsRef, "package_id");
    const std::string strManifestDigest = stringOf(jsRef, "manifest_digest");
    const std::string strPath = stringOf(jsRef, "path");
    const std::string strSha256 = stringOf(jsRef, "sha256");
    if (!isPackageId(strPackageId) || !isSha256(strManifestDigest) ||
        !validArtifactPath(strPath) || !isSha256(strSha256) || !jsRef.contains("version") ||
        !isUint(jsRef["version"]) || asUint(jsRef["version"]) == 0) {
        return false;
    }
    refOut.m_strPackageId = strPackageId;
    refOut.m_u64Version = asUint(jsRef["version"]);
    refOut.m_strManifestDigest = strManifestDigest;
    refOut.m_strPath = strPath;
    refOut.m_strSha256 = strSha256;
    return true;
}

// 嵌套引用可写完整 pin，也可只写 path/sha256 并沿用宿主 artifact 的包版本。
bool parseResolvedRef(const Json &jsRef, const FixedRef &base, FixedRef &refOut) {
    if (!jsRef.is_object()) {
        return false;
    }
    const bool bHasPackage = jsRef.contains("package_id");
    const bool bHasVersion = jsRef.contains("version");
    const bool bHasManifest = jsRef.contains("manifest_digest");
    if (bHasPackage || bHasVersion || bHasManifest) {
        return (bHasPackage && bHasVersion && bHasManifest) &&
               parseFixedRef(jsRef, refOut);
    }
    const std::string strPath = stringOf(jsRef, "path");
    const std::string strSha256 = stringOf(jsRef, "sha256");
    if (base.m_strPackageId.empty() || base.m_u64Version == 0 ||
        base.m_strManifestDigest.empty() || !validArtifactPath(strPath) ||
        !isSha256(strSha256)) {
        return false;
    }
    refOut = base;
    refOut.m_strPath = strPath;
    refOut.m_strSha256 = strSha256;
    return true;
}

bool sameRef(const FixedRef &aRef, const FixedRef &bRef) {
    return aRef.m_strPath == bRef.m_strPath && aRef.m_strSha256 == bRef.m_strSha256 &&
           (aRef.m_strPackageId.empty() || bRef.m_strPackageId.empty() ||
            (aRef.m_strPackageId == bRef.m_strPackageId &&
             aRef.m_u64Version == bRef.m_u64Version &&
             aRef.m_strManifestDigest == bRef.m_strManifestDigest));
}

std::string refKey(const FixedRef &ref) {
    return ref.m_strPackageId + "/" + std::to_string(ref.m_u64Version) + "/" +
           ref.m_strManifestDigest + "/" + ref.m_strPath + "/" + ref.m_strSha256;
}

Json refWithKind(const FixedRef &ref, const std::string &strKind) {
    Json jsRef = refToJson(ref);
    jsRef["kind"] = strKind;
    jsRef["byte_validation"] = "passed";
    return jsRef;
}

struct ArtifactRead {
    bool m_bOk = false;
    int m_nStatus = 0;
    Json m_jsMeta = Json::object();
    std::string m_strBytes;
};

ArtifactRead readFixedArtifact(
    const std::function<EngineResult(const Json &, std::string &)> &fnReadArtifact,
    const FixedRef &ref, const std::string &strReason, IssueLog &log) {
    ArtifactRead read;
    try {
        EngineResult res = fnReadArtifact(refToJson(ref), read.m_strBytes);
        read.m_nStatus = res.m_nStatus;
        if (res.m_nStatus != 200) {
            log.reason(strReason + "_unavailable");
            return read;
        }
        if (!res.m_jsBody.is_object()) {
            log.reason(strReason + "_metadata_invalid");
            return read;
        }
        if (sp::sha256Hex(read.m_strBytes) != ref.m_strSha256) {
            log.reason(strReason + "_digest_mismatch");
            return read;
        }
        read.m_jsMeta = res.m_jsBody;
        read.m_bOk = true;
    } catch (const std::exception &) {
        log.reason(strReason + "_unavailable");
    }
    return read;
}

bool parseNestedArtifact(const ArtifactRead &read, const std::string &strReason, IssueLog &log,
                         Json &jsOut) {
    if (!read.m_bOk) {
        return false;
    }
    try {
        jsOut = parseBoundedBytes(read.m_strBytes, strReason);
        return true;
    } catch (const RecollectionError &) {
        log.reason(strReason + "_invalid");
        return false;
    }
}

// ---- 快照导出 ----

struct SnapshotEpisode {
    std::string m_strBatch;
    std::string m_strSource;
    std::string m_strEvidenceFile;
    std::string m_strEvidenceSha;
    std::string m_strTaskId;
    std::string m_strSceneId;
    std::string m_strDerivedPackageId;
    std::uint64_t m_u64DerivedVersion = 0;
    std::string m_strDerivedManifestDigest;
    std::uint64_t m_u64EpisodeIndex = 0;
    std::string m_strAnnotationPackageId;
    std::uint64_t m_u64AnnotationVersion = 0;
    std::string m_strAnnotationDigest;
};

struct SnapshotView {
    bool m_bOk = false;
    std::string m_strId;
    std::string m_strSnapshotSha;
    std::string m_strSplitsSha;
    Json m_jsSnapshot = Json::object();
    Json m_jsSplits = Json::object();
    std::map<std::string, std::string> m_mapFiles;
    std::map<std::string, SnapshotEpisode> m_mapEpisodes;
    std::map<std::string, std::string> m_mapSplitOf;
};

using SnapshotCache = std::map<std::string, SnapshotView>;

SnapshotView loadSnapshot(
    const std::string &strId,
    const std::function<EngineResult(const std::string &)> &fnReadSnapshot,
    SnapshotCache &cache, IssueLog &log) {
    const auto iterCached = cache.find(strId);
    if (iterCached != cache.end()) {
        return iterCached->second;
    }
    SnapshotView view;
    view.m_strId = strId;
    cache.emplace(strId, view);

    if (strId.empty() || strId.size() > kRecollectionEvidenceMaxStringBytes) {
        log.reason("snapshot_id_missing");
        return view;
    }
    EngineResult result;
    try {
        result = fnReadSnapshot(strId);
    } catch (const std::exception &) {
        log.reason("snapshot_unavailable");
        return view;
    }
    if (result.m_nStatus != 200 || !result.m_jsBody.is_object()) {
        log.reason("snapshot_unavailable");
        return view;
    }
    const Json &jsExport = result.m_jsBody;
    const std::string strExportedId = stringOf(jsExport, "snapshot_id");
    if (!strExportedId.empty() && strExportedId != strId) {
        log.reason("snapshot_id_mismatch");
        return view;
    }
    const Json *pFiles = objectField(jsExport, "files");
    if (pFiles == nullptr) {
        log.reason("snapshot_export_incomplete");
        return view;
    }
    for (auto iterFile = pFiles->begin(); iterFile != pFiles->end(); ++iterFile) {
        if (!iterFile.value().is_string()) {
            log.reason("snapshot_export_incomplete");
            return view;
        }
        view.m_mapFiles[iterFile.key()] = iterFile.value().get<std::string>();
    }
    const auto iterSnapshotBytes = view.m_mapFiles.find("snapshot.json");
    const auto iterSplitsBytes = view.m_mapFiles.find("splits.json");
    if (iterSnapshotBytes == view.m_mapFiles.end() || iterSplitsBytes == view.m_mapFiles.end()) {
        log.reason("snapshot_identity_files_missing");
        return view;
    }
    const std::string &strSnapshotBytes = iterSnapshotBytes->second;
    const std::string &strSplitsBytes = iterSplitsBytes->second;
    view.m_strSnapshotSha = sp::sha256Hex(strSnapshotBytes);
    view.m_strSplitsSha = sp::sha256Hex(strSplitsBytes);
    const std::string strManifestDigest = stringOf(jsExport, "manifest_digest");
    if (!strManifestDigest.empty() && strManifestDigest != view.m_strSnapshotSha) {
        log.reason("snapshot_manifest_digest_mismatch");
        return view;
    }

    try {
        view.m_jsSnapshot = parseBoundedBytes(strSnapshotBytes, "snapshot.json");
        view.m_jsSplits = parseBoundedBytes(strSplitsBytes, "splits.json");
    } catch (const RecollectionError &) {
        log.reason("snapshot_identity_files_invalid");
        return view;
    }
    const std::string strJsonId = stringOf(view.m_jsSnapshot, "snapshot_id");
    if (!strJsonId.empty() && strJsonId != strId) {
        log.reason("snapshot_json_id_mismatch");
        return view;
    }
    const std::string strSplitsId = stringOf(view.m_jsSplits, "snapshot_id");
    if (!strSplitsId.empty() && strSplitsId != strId) {
        log.reason("splits_json_id_mismatch");
        return view;
    }
    const std::string strSnapshotSplitsSha = stringOf(view.m_jsSnapshot, "splits_sha256");
    if (!strSnapshotSplitsSha.empty() && strSnapshotSplitsSha != view.m_strSplitsSha) {
        log.reason("splits_digest_mismatch");
        return view;
    }
    const Json *pEpisodes = arrayField(view.m_jsSnapshot, "episodes");
    if (pEpisodes == nullptr || pEpisodes->size() > kRecollectionEvidenceMaxMembers) {
        log.reason("snapshot_episodes_invalid");
        return view;
    }
    for (const Json &jsEpisode : *pEpisodes) {
        const std::string strEpisodeId = stringOf(jsEpisode, "episode_id");
        const std::string strBatch = stringOf(jsEpisode, "collection_batch_id");
        const std::string strSource = stringOf(jsEpisode, "source_group_id");
        if (!hasBoundedString(jsEpisode, "episode_id") || !hasBoundedString(jsEpisode, "collection_batch_id") ||
            !isSha256(strSource)) {
            log.reason("snapshot_episode_invalid");
            return view;
        }
        SnapshotEpisode episode;
        episode.m_strBatch = strBatch;
        episode.m_strSource = strSource;
        episode.m_strEvidenceFile = stringOf(jsEpisode, "evidence_file");
        episode.m_strEvidenceSha = stringOf(jsEpisode, "evidence_sha256");
        if (!episode.m_strEvidenceFile.empty()) {
            const auto iterEvidence = view.m_mapFiles.find(episode.m_strEvidenceFile);
            if (iterEvidence == view.m_mapFiles.end()) {
                log.reason("snapshot_evidence_missing");
                return view;
            }
            if (!isSha256(episode.m_strEvidenceSha) ||
                sp::sha256Hex(iterEvidence->second) != episode.m_strEvidenceSha) {
                log.reason("snapshot_evidence_digest_mismatch");
                return view;
            }
            // 冻结逐集证据是任务/场景的权威来源；解析失败只表示该集无法归组，
            // 不改变摘要已核验的事实。
            if (iterEvidence->second.size() <= kRecollectionEvidenceMaxArtifactBytes) {
                try {
                    const Json jsEvidence =
                        sp::parseJsonStrict(iterEvidence->second, "snapshot evidence");
                    const Json *pTraining = objectField(jsEvidence, "training_evidence");
                    const Json &jsIdentity =
                        pTraining != nullptr ? *pTraining : jsEvidence;
                    episode.m_strTaskId = stringOf(jsIdentity, "task_id");
                    episode.m_strSceneId = stringOf(jsIdentity, "scene_id");
                    if (const Json *pLerobot = objectField(jsEvidence, "lerobot")) {
                        episode.m_strDerivedPackageId = stringOf(*pLerobot, "package_id");
                        episode.m_strDerivedManifestDigest =
                            stringOf(*pLerobot, "manifest_digest");
                        if ((*pLerobot).contains("version") &&
                            isUint((*pLerobot)["version"])) {
                            episode.m_u64DerivedVersion = asUint((*pLerobot)["version"]);
                        }
                        if ((*pLerobot).contains("episode_index") &&
                            isUint((*pLerobot)["episode_index"])) {
                            episode.m_u64EpisodeIndex = asUint((*pLerobot)["episode_index"]);
                        }
                    }
                    if (const Json *pAnnotation = objectField(jsEvidence, "annotation")) {
                        episode.m_strAnnotationPackageId =
                            stringOf(*pAnnotation, "package_id");
                        if ((*pAnnotation).contains("package_version") &&
                            isUint((*pAnnotation)["package_version"])) {
                            episode.m_u64AnnotationVersion =
                                asUint((*pAnnotation)["package_version"]);
                        } else if ((*pAnnotation).contains("version") &&
                                   isUint((*pAnnotation)["version"])) {
                            episode.m_u64AnnotationVersion =
                                asUint((*pAnnotation)["version"]);
                        }
                        episode.m_strAnnotationDigest =
                            stringOf(*pAnnotation, "digest");
                    }
                } catch (const std::exception &) {
                    // 逐集证据不是可解析 JSON：保留 episode/batch/source 身份。
                }
            }
        }
        if (!view.m_mapEpisodes.emplace(strEpisodeId, std::move(episode)).second) {
            log.reason("snapshot_episode_duplicate");
            return view;
        }
    }
    const bool bFormal = view.m_jsSplits.value("formal_evaluation_allowed", true);
    if (!bFormal) {
        log.reason("snapshot_not_formal_evaluation");
        return view;
    }
    const std::array<const char *, 3> arrNames = {"train", "val", "test"};
    std::set<std::string> setSplitEpisodes;
    for (const char *szName : arrNames) {
        const Json *pSplit = arrayField(view.m_jsSplits, szName);
        if (pSplit == nullptr || pSplit->size() > kRecollectionEvidenceMaxMembers) {
            log.reason("splits_invalid");
            return view;
        }
        for (const Json &jsEpisodeId : *pSplit) {
            if (!jsEpisodeId.is_string()) {
                log.reason("splits_invalid");
                return view;
            }
            const std::string strEpisodeId = jsEpisodeId.get<std::string>();
            if (!view.m_mapEpisodes.contains(strEpisodeId)) {
                log.reason("splits_unknown_episode");
                return view;
            }
            if (!setSplitEpisodes.insert(strEpisodeId).second) {
                log.reason("splits_overlap");
                return view;
            }
            view.m_mapSplitOf[strEpisodeId] = szName;
        }
    }
    if (setSplitEpisodes.size() != view.m_mapEpisodes.size()) {
        log.reason("splits_incomplete");
        return view;
    }
    view.m_bOk = true;
    cache[strId] = view;
    return view;
}

bool checkSnapshotRef(const Json &jsRef, const SnapshotView &view, const std::string &strPrefix,
                      IssueLog &log) {
    if (!jsRef.is_object()) {
        log.reason(strPrefix + "_missing");
        return false;
    }
    const std::string strId = stringOf(jsRef, "snapshot_id");
    const std::string strSnapshotSha = stringOf(jsRef, "snapshot_sha256");
    const std::string strSplitsSha = stringOf(jsRef, "splits_sha256");
    if (strId.empty() || !isSha256(strSnapshotSha) || !isSha256(strSplitsSha)) {
        log.reason(strPrefix + "_incomplete");
        return false;
    }
    if (strId != view.m_strId || strSnapshotSha != view.m_strSnapshotSha ||
        strSplitsSha != view.m_strSplitsSha) {
        log.reason(strPrefix + "_mismatch");
        return false;
    }
    return true;
}

// ---- 检查点/运行链 ----

struct Checkpoint {
    bool m_bValid = false;
    std::string m_strRunId;
    std::string m_strAttemptId;
    std::uint64_t m_u64Step = 0;
    std::string m_strInventory;
};

bool parseCheckpoint(const Json &jsRef, Checkpoint &checkpoint) {
    if (!jsRef.is_object() || stringOf(jsRef, "kind") != "native_checkpoint") {
        return false;
    }
    const std::string strRunId = stringOf(jsRef, "run_id");
    const std::string strAttemptId = stringOf(jsRef, "attempt_id");
    const std::string strInventory = stringOf(jsRef, "checkpoint_inventory_sha256");
    if (!hasBoundedString(jsRef, "run_id") || !hasBoundedString(jsRef, "attempt_id") ||
        !jsRef.contains("step") || !isUint(jsRef["step"]) || asUint(jsRef["step"]) == 0 ||
        !isSha256(strInventory)) {
        return false;
    }
    checkpoint.m_bValid = true;
    checkpoint.m_strRunId = strRunId;
    checkpoint.m_strAttemptId = strAttemptId;
    checkpoint.m_u64Step = asUint(jsRef["step"]);
    checkpoint.m_strInventory = strInventory;
    return true;
}

Json checkpointJson(const Checkpoint &checkpoint) {
    if (!checkpoint.m_bValid) {
        return nullptr;
    }
    return Json{{"kind", "native_checkpoint"},
                {"run_id", checkpoint.m_strRunId},
                {"attempt_id", checkpoint.m_strAttemptId},
                {"step", checkpoint.m_u64Step},
                {"checkpoint_inventory_sha256", checkpoint.m_strInventory}};
}

bool sameCheckpoint(const Checkpoint &aCheckpoint, const Checkpoint &bCheckpoint) {
    return aCheckpoint.m_bValid && bCheckpoint.m_bValid &&
           aCheckpoint.m_strRunId == bCheckpoint.m_strRunId &&
           aCheckpoint.m_strAttemptId == bCheckpoint.m_strAttemptId &&
           aCheckpoint.m_u64Step == bCheckpoint.m_u64Step &&
           aCheckpoint.m_strInventory == bCheckpoint.m_strInventory;
}

bool checkRunArtifact(const Json &jsRun, const Checkpoint &checkpoint,
                      const Checkpoint *pParent, const Json &jsSnapshotRef,
                      std::uint64_t u64StepStart, std::uint64_t u64StepEnd, IssueLog &log) {
    if (!jsRun.is_object()) {
        log.reason("training_run_invalid");
        return false;
    }
    bool bOk = true;
    if (stringOf(jsRun, "run_id") != checkpoint.m_strRunId ||
        stringOf(jsRun, "attempt_id") != checkpoint.m_strAttemptId) {
        log.reason("training_run_identity_mismatch");
        bOk = false;
    }
    // 既有 training_run v1 使用 training_status=succeeded；当前预览夹具也用
    // status=completed 表示同一终止事实。两者同时出现时必须一致。
    const bool bHasCanonicalStatus = jsRun.contains("training_status");
    const bool bHasLegacyStatus = jsRun.contains("status");
    const auto isAffirmative = [](const std::string &strStatus) {
        return strStatus == "succeeded" || strStatus == "completed" ||
               strStatus == "success" || strStatus == "finished";
    };
    if (!bHasCanonicalStatus && !bHasLegacyStatus) {
        log.reason("training_run_status_missing");
        bOk = false;
    } else {
        const std::string strCanonical = stringOf(jsRun, "training_status");
        const std::string strLegacy = stringOf(jsRun, "status");
        if (bHasCanonicalStatus && !isAffirmative(strCanonical)) {
            log.reason("training_run_not_completed");
            bOk = false;
        }
        if (bHasLegacyStatus && !isAffirmative(strLegacy)) {
            log.reason("training_run_not_completed");
            bOk = false;
        }
        // succeeded/completed/success/finished 表示同一终止成功事实；两者同时出现
        // 只要求都为肯定状态，不因措辞不同判冲突。
    }
    if (jsRun.contains("step")) {
        if (!isUint(jsRun["step"]) || asUint(jsRun["step"]) != checkpoint.m_u64Step) {
            log.reason("training_run_step_mismatch");
            bOk = false;
        }
    }
    if (jsRun.contains("end_step")) {
        if (!isUint(jsRun["end_step"]) || asUint(jsRun["end_step"]) != u64StepEnd) {
            log.reason("training_run_end_step_mismatch");
            bOk = false;
        }
    }
    if (jsRun.contains("step_start_exclusive")) {
        if (!isUint(jsRun["step_start_exclusive"]) ||
            asUint(jsRun["step_start_exclusive"]) != u64StepStart) {
            log.reason("training_run_start_step_mismatch");
            bOk = false;
        }
    }
    // 运行必须显式固定同一快照身份；只声明名称不足以证明消费范围。
    const std::string strRunSnapshotId = stringOf(jsRun, "snapshot_id");
    const std::string strRunSnapshotSha = stringOf(jsRun, "snapshot_sha256");
    if (strRunSnapshotId.empty() || !isSha256(strRunSnapshotSha)) {
        log.reason("training_run_snapshot_missing");
        bOk = false;
    } else {
        if (strRunSnapshotId != stringOf(jsSnapshotRef, "snapshot_id")) {
            log.reason("training_run_snapshot_mismatch");
            bOk = false;
        }
        if (strRunSnapshotSha != stringOf(jsSnapshotRef, "snapshot_sha256")) {
            log.reason("training_run_snapshot_mismatch");
            bOk = false;
        }
    }
    if (jsRun.contains("splits_sha256") &&
        (!jsRun["splits_sha256"].is_string() ||
         jsRun["splits_sha256"].get<std::string>() !=
             stringOf(jsSnapshotRef, "splits_sha256"))) {
        log.reason("training_run_snapshot_mismatch");
        bOk = false;
    }

    const Json *pResume = nullptr;
    for (const char *szKey :
         {"resume_from", "resume_checkpoint_ref", "resume_from_checkpoint_ref"}) {
        if (jsRun.contains(szKey)) {
            pResume = &jsRun[szKey];
            break;
        }
    }
    if (pParent == nullptr) {
        if (pResume != nullptr && !pResume->is_null() &&
            !(pResume->is_object() && pResume->empty())) {
            log.reason("training_run_resume_from_unexpected");
            bOk = false;
        }
    } else if (pResume == nullptr || pResume->is_null()) {
        log.reason("training_run_resume_from_missing");
        bOk = false;
    } else {
        Checkpoint parent;
        if (!parseCheckpoint(*pResume, parent) || !sameCheckpoint(parent, *pParent)) {
            log.reason("training_run_resume_from_mismatch");
            bOk = false;
        }
    }
    return bOk;
}

// ---- 消费 ----

struct ConsumedItem {
    std::string m_strEpisodeId;
    std::string m_strBatch;
    std::string m_strSource;
    std::string m_strTaskId;
    std::string m_strSceneId;
    std::string m_strSplit;
    std::uint64_t m_u64Exposures = 0;
    std::string m_strDerivedPackageId;
    std::uint64_t m_u64DerivedVersion = 0;
    std::string m_strDerivedManifestDigest;
    std::uint64_t m_u64EpisodeIndex = 0;
    std::vector<std::string> m_vecRoles;
    std::vector<std::string> m_vecDeclaredRoles;
    Json m_jsAnnotationRef = nullptr;
    Json m_jsVerifiedAnnotationRef = nullptr;
    bool m_bAnnotationVerified = false;
    bool m_bAnnotationSupplied = false;
    bool m_bAnnotationTargetDeclared = false;
    Json m_jsWindows = nullptr;
    bool m_bSamplingIssue = false;
    bool m_bIdentityOk = true;
    bool m_bUsed = false;
};

struct UsageView {
    bool m_bOk = false;
    bool m_bCheckpointMatch = false;
    bool m_bCoverageComplete = false;
    bool m_bScopeOk = false;
    bool m_bThroughStepOk = false;
    std::vector<ConsumedItem> m_vecItems;
    std::vector<ConsumedItem> m_vecSamplingItems;
    std::set<std::string> m_setConsumedEpisodes;
    std::set<std::string> m_setConsumedSources;
    std::set<std::string> m_setActionTargetSources;
};

bool isKnownRole(const std::string &strRole) {
    return strRole == "OBSERVATION" || strRole == "ACTION_TARGET" ||
           strRole == "INSTRUCTION" || strRole == "ANNOTATION_TARGET";
}

std::string upperRole(const std::string &strRole) {
    std::string strUpper = strRole;
    std::transform(strUpper.begin(), strUpper.end(), strUpper.begin(),
                   [](unsigned char cChar) { return static_cast<char>(std::toupper(cChar)); });
    return strUpper;
}

enum class UsageEpisodeStatus {
    kOk,
    kMissing,
    kUnresolved,
    kMismatch,
};

UsageEpisodeStatus resolveUsageEpisode(const Json &jsItem, const SnapshotView &snapshot,
                                       std::string &strEpisodeId,
                                       SnapshotEpisode &episodeOut, bool &bResolvedOut) {
    bResolvedOut = false;
    const bool bHasEpisodeId = jsItem.contains("episode_id");
    const std::string strDeclaredEpisodeId = stringOf(jsItem, "episode_id");
    if (bHasEpisodeId && strDeclaredEpisodeId.empty()) {
        return UsageEpisodeStatus::kMissing;
    }
    strEpisodeId = strDeclaredEpisodeId;
    const Json *pEpisodeRef = objectField(jsItem, "episode_ref");
    std::string strRefEpisodeId;
    std::string strRefPackageId;
    std::uint64_t u64RefVersion = 0;
    std::uint64_t u64RefEpisodeIndex = 0;
    std::string strRefManifestDigest;
    std::string strRefKind;
    if (pEpisodeRef != nullptr) {
        strRefKind = stringOf(*pEpisodeRef, "kind");
        strRefEpisodeId = stringOf(*pEpisodeRef, "episode_id");
        strRefPackageId = stringOf(*pEpisodeRef, "id");
        if (strRefPackageId.empty()) {
            strRefPackageId = stringOf(*pEpisodeRef, "package_id");
        }
        strRefManifestDigest = stringOf(*pEpisodeRef, "manifest_digest");
        if ((*pEpisodeRef).contains("version") && isUint((*pEpisodeRef)["version"])) {
            u64RefVersion = asUint((*pEpisodeRef)["version"]);
        }
        if ((*pEpisodeRef).contains("episode_index") &&
            isUint((*pEpisodeRef)["episode_index"])) {
            u64RefEpisodeIndex = asUint((*pEpisodeRef)["episode_index"]);
        }
    }

    // episode_id 与 episode_ref 同时出现时，任一解析出的规范身份都必须一致。
    bool bHasIdentity = false;
    if (!strEpisodeId.empty()) {
        bHasIdentity = true;
        const auto iterEpisode = snapshot.m_mapEpisodes.find(strEpisodeId);
        if (iterEpisode != snapshot.m_mapEpisodes.end()) {
            episodeOut = iterEpisode->second;
            bResolvedOut = true;
        }
    }
    if (pEpisodeRef == nullptr) {
        return bHasIdentity ? UsageEpisodeStatus::kOk : UsageEpisodeStatus::kMissing;
    }
    if (!strRefEpisodeId.empty()) {
        if (bHasIdentity && strRefEpisodeId != strEpisodeId) {
            return UsageEpisodeStatus::kMismatch;
        }
        if (!bHasIdentity) {
            strEpisodeId = strRefEpisodeId;
            bHasIdentity = true;
        }
        const auto iterEpisode = snapshot.m_mapEpisodes.find(strRefEpisodeId);
        if (iterEpisode != snapshot.m_mapEpisodes.end()) {
            if (bResolvedOut && iterEpisode->second.m_strBatch != episodeOut.m_strBatch &&
                iterEpisode->second.m_strSource != episodeOut.m_strSource) {
                return UsageEpisodeStatus::kMismatch;
            }
            if (!strRefPackageId.empty() &&
                !iterEpisode->second.m_strDerivedPackageId.empty() &&
                strRefPackageId != iterEpisode->second.m_strDerivedPackageId) {
                return UsageEpisodeStatus::kMismatch;
            }
            if (u64RefVersion != 0 && iterEpisode->second.m_u64DerivedVersion != 0 &&
                u64RefVersion != iterEpisode->second.m_u64DerivedVersion) {
                return UsageEpisodeStatus::kMismatch;
            }
            if (!strRefManifestDigest.empty() &&
                !iterEpisode->second.m_strDerivedManifestDigest.empty() &&
                strRefManifestDigest != iterEpisode->second.m_strDerivedManifestDigest) {
                return UsageEpisodeStatus::kMismatch;
            }
            if ((*pEpisodeRef).contains("episode_index") &&
                (!isUint((*pEpisodeRef)["episode_index"]) ||
                 asUint((*pEpisodeRef)["episode_index"]) !=
                     iterEpisode->second.m_u64EpisodeIndex)) {
                return UsageEpisodeStatus::kMismatch;
            }
            episodeOut = iterEpisode->second;
            bResolvedOut = true;
        }
        return bHasIdentity ? UsageEpisodeStatus::kOk : UsageEpisodeStatus::kMissing;
    }
    if (strRefKind != "derived_episode" || strRefPackageId.empty() ||
        !(*pEpisodeRef).contains("episode_index")) {
        return bHasIdentity ? UsageEpisodeStatus::kUnresolved
                            : UsageEpisodeStatus::kMissing;
    }
    for (const auto &[strId, episode] : snapshot.m_mapEpisodes) {
        if (episode.m_strDerivedPackageId != strRefPackageId) {
            continue;
        }
        if ((*pEpisodeRef).contains("episode_index") &&
            episode.m_u64EpisodeIndex != u64RefEpisodeIndex) {
            continue;
        }
        if (u64RefVersion != 0 && episode.m_u64DerivedVersion != 0 &&
            episode.m_u64DerivedVersion != u64RefVersion) {
            return UsageEpisodeStatus::kMismatch;
        }
        if (!strRefManifestDigest.empty() &&
            !episode.m_strDerivedManifestDigest.empty() &&
            strRefManifestDigest != episode.m_strDerivedManifestDigest) {
            return UsageEpisodeStatus::kMismatch;
        }
        if (bHasIdentity && strId != strEpisodeId) {
            return UsageEpisodeStatus::kMismatch;
        }
        if (!bHasIdentity) {
            strEpisodeId = strId;
            bHasIdentity = true;
        }
        episodeOut = episode;
        bResolvedOut = true;
        return UsageEpisodeStatus::kOk;
    }
    return bHasIdentity ? UsageEpisodeStatus::kUnresolved : UsageEpisodeStatus::kMissing;
}

UsageView parseUsage(const Json &jsUsage, const Checkpoint &checkpoint,
                     const SnapshotView &snapshot, std::uint64_t u64StepEnd, IssueLog &log) {
    UsageView usage;
    if (!jsUsage.is_object()) {
        log.reason("training_usage_invalid");
        return usage;
    }
    usage.m_bOk = true;
    const Json *pCheckpoint = objectField(jsUsage, "checkpoint_ref");
    if (pCheckpoint == nullptr) {
        pCheckpoint = objectField(jsUsage, "reference_checkpoint_ref");
    }
    Checkpoint usageCheckpoint;
    bool bHasUsageCheckpoint = pCheckpoint != nullptr &&
                               parseCheckpoint(*pCheckpoint, usageCheckpoint);
    if (!bHasUsageCheckpoint) {
        // 既有 data_usage v1 也常把身份直接写在顶层：run_id/attempt_id/
        // checkpoint_inventory_sha256，并用 through_step 表示该检查点截止步。
        usageCheckpoint.m_bValid = true;
        usageCheckpoint.m_strRunId = stringOf(jsUsage, "run_id");
        usageCheckpoint.m_strAttemptId = stringOf(jsUsage, "attempt_id");
        usageCheckpoint.m_strInventory =
            stringOf(jsUsage, "checkpoint_inventory_sha256");
        if (jsUsage.contains("checkpoint_step") && isUint(jsUsage["checkpoint_step"])) {
            usageCheckpoint.m_u64Step = asUint(jsUsage["checkpoint_step"]);
        } else {
            usageCheckpoint.m_u64Step = u64StepEnd;
        }
        bHasUsageCheckpoint = !usageCheckpoint.m_strRunId.empty() &&
                              !usageCheckpoint.m_strAttemptId.empty() &&
                              isSha256(usageCheckpoint.m_strInventory);
    }
    if (!bHasUsageCheckpoint) {
        log.reason("training_usage_checkpoint_missing");
        usage.m_bOk = false;
    } else if (!sameCheckpoint(usageCheckpoint, checkpoint)) {
        log.reason("training_usage_checkpoint_mismatch");
        usage.m_bOk = false;
    } else {
        usage.m_bCheckpointMatch = true;
    }
    if (stringOf(jsUsage, "scope") != "CHECKPOINT") {
        log.reason("training_usage_scope_invalid");
        usage.m_bOk = false;
    } else {
        usage.m_bScopeOk = true;
    }
    if (!jsUsage.contains("through_step") || !isUint(jsUsage["through_step"])) {
        log.reason("training_usage_through_step_missing");
        usage.m_bOk = false;
    } else if (asUint(jsUsage["through_step"]) != u64StepEnd) {
        log.reason("training_usage_through_step_mismatch");
        usage.m_bOk = false;
    } else {
        usage.m_bThroughStepOk = true;
    }
    const std::string strUsageSnapshotId = stringOf(jsUsage, "snapshot_id");
    if (strUsageSnapshotId.empty()) {
        log.reason("training_usage_snapshot_missing");
        usage.m_bOk = false;
    } else if (strUsageSnapshotId != snapshot.m_strId) {
        log.reason("training_usage_snapshot_mismatch");
        usage.m_bOk = false;
    }
    if (jsUsage.contains("snapshot_sha256") &&
        (!jsUsage["snapshot_sha256"].is_string() ||
         jsUsage["snapshot_sha256"].get<std::string>() != snapshot.m_strSnapshotSha)) {
        log.reason("training_usage_snapshot_mismatch");
        usage.m_bOk = false;
    }
    const std::string strCoverage = stringOf(jsUsage, "coverage");
    if (strCoverage == "complete") {
        usage.m_bCoverageComplete = true;
    } else if (strCoverage.empty()) {
        log.reason("training_usage_coverage_missing");
        usage.m_bOk = false;
    } else {
        log.reason("training_usage_incomplete");
        usage.m_bOk = false;
    }

    const Json *pItems = arrayField(jsUsage, "items");
    if (pItems == nullptr) {
        log.reason("training_usage_items_invalid");
        usage.m_bOk = false;
        return usage;
    }
    if (pItems->size() > kRecollectionEvidenceMaxUsageItems) {
        log.reason("training_usage_items_too_many");
        usage.m_bOk = false;
        return usage;
    }
    std::map<std::string, std::size_t> mapEpisodeToItem;
    for (const Json &jsItem : *pItems) {
        if (!jsItem.is_object()) {
            log.reason("training_usage_item_invalid");
            usage.m_bOk = false;
            continue;
        }
        std::string strEpisodeId;
        SnapshotEpisode resolvedEpisode;
        bool bResolvedEpisode = false;
        const UsageEpisodeStatus eEpisodeStatus =
            resolveUsageEpisode(jsItem, snapshot, strEpisodeId, resolvedEpisode,
                                bResolvedEpisode);
        const std::string strSplit = stringOf(jsItem, "split");
        if (eEpisodeStatus != UsageEpisodeStatus::kOk) {
            if (eEpisodeStatus == UsageEpisodeStatus::kMismatch) {
                log.reason("training_usage_episode_identity_mismatch");
            } else if (eEpisodeStatus == UsageEpisodeStatus::kUnresolved) {
                log.reason("training_usage_episode_ref_unresolved");
            } else {
                log.reason("training_usage_item_invalid");
            }
            usage.m_bOk = false;
            continue;
        }
        if (strEpisodeId.empty() ||
            strEpisodeId.size() > kRecollectionEvidenceMaxStringBytes ||
            (strSplit != "train" && strSplit != "val" && strSplit != "test")) {
            log.reason("training_usage_item_invalid");
            usage.m_bOk = false;
            continue;
        }
        const bool bInSnapshot = bResolvedEpisode;
        bool bSplitMatchesSnapshot = false;
        if (bInSnapshot) {
            const auto iterSplit = snapshot.m_mapSplitOf.find(strEpisodeId);
            bSplitMatchesSnapshot = iterSplit != snapshot.m_mapSplitOf.end() &&
                                    iterSplit->second == strSplit;
        }
        if (!jsItem.contains("sampling_exposures") ||
            !isUint(jsItem["sampling_exposures"])) {
            log.reason("sampling_exposures_missing");
            usage.m_bOk = false;
            continue;
        }
        const std::uint64_t u64Exposures = asUint(jsItem["sampling_exposures"]);
        std::vector<std::string> vecRoles;
        std::vector<std::string> vecDeclaredRoles;
        const Json *pRoles = arrayField(jsItem, "input_roles");
        if (pRoles == nullptr) {
            log.reason("training_usage_roles_missing");
            usage.m_bOk = false;
        } else {
            for (const Json &jsRole : *pRoles) {
                if (!jsRole.is_string()) {
                    log.reason("training_usage_roles_invalid");
                    usage.m_bOk = false;
                    continue;
                }
                const std::string strRole = upperRole(jsRole.get<std::string>());
                vecDeclaredRoles.push_back(strRole);
                if (!isKnownRole(strRole)) {
                    log.reason("training_usage_role_unknown");
                    usage.m_bOk = false;
                    continue;
                }
                vecRoles.push_back(strRole);
            }
            std::sort(vecDeclaredRoles.begin(), vecDeclaredRoles.end());
            vecDeclaredRoles.erase(
                std::unique(vecDeclaredRoles.begin(), vecDeclaredRoles.end()),
                vecDeclaredRoles.end());
            std::sort(vecRoles.begin(), vecRoles.end());
            vecRoles.erase(std::unique(vecRoles.begin(), vecRoles.end()), vecRoles.end());
        }
        if (jsItem.contains("exclusions") && !jsItem["exclusions"].is_array()) {
            log.reason("training_usage_exclusions_invalid");
            usage.m_bOk = false;
        }
        if (jsItem.contains("scope")) {
            const std::string strItemScope = stringOf(jsItem, "scope");
            if (strItemScope != "CHECKPOINT" && strItemScope != "train" &&
                strItemScope != "CHECKPOINT/train") {
                log.reason("training_usage_item_scope_mismatch");
                usage.m_bOk = false;
            }
        }
        const bool bHasExclusions =
            jsItem.contains("exclusions") && jsItem["exclusions"].is_array() &&
            !jsItem["exclusions"].empty();
        const std::string strDeclaredBatch = stringOf(jsItem, "collection_batch_id");
        const std::string strDeclaredSource = stringOf(jsItem, "source_group_id");
        const bool bIdentityOk =
            bInSnapshot && bSplitMatchesSnapshot &&
            (strDeclaredBatch.empty() || strDeclaredBatch == resolvedEpisode.m_strBatch) &&
            (strDeclaredSource.empty() || strDeclaredSource == resolvedEpisode.m_strSource);
        if (!bInSnapshot && strSplit == "train") {
            log.reason("consumed_episode_not_in_snapshot");
            usage.m_bOk = false;
        }
        if (bInSnapshot && !bSplitMatchesSnapshot) {
            log.reason("training_usage_split_mismatch");
            usage.m_bOk = false;
        }
        if (!strDeclaredBatch.empty() && strDeclaredBatch != resolvedEpisode.m_strBatch) {
            log.reason("consumed_identity_mismatch");
            usage.m_bOk = false;
        }
        if (!strDeclaredSource.empty() && strDeclaredSource != resolvedEpisode.m_strSource) {
            log.reason("consumed_identity_mismatch");
            usage.m_bOk = false;
        }

        // 同段内重复 episode 行无法安全合并角色/暴露量，保守判为歧义并撤销该行 used。
        const auto iterExisting = mapEpisodeToItem.find(strEpisodeId);
        if (iterExisting != mapEpisodeToItem.end()) {
            log.reason("training_usage_duplicate_episode");
            usage.m_bOk = false;
            ConsumedItem &existing = usage.m_vecItems[iterExisting->second];
            existing.m_bIdentityOk = false;
            existing.m_bUsed = false;
            existing.m_bSamplingIssue = true;
            usage.m_vecSamplingItems.push_back(existing);
            continue;
        }

        const bool bAnnotationTargetDeclared =
            std::find(vecRoles.begin(), vecRoles.end(), "ANNOTATION_TARGET") !=
            vecRoles.end();
        const Json jsAnnotationRef = jsItem.contains("annotation_ref")
                                         ? jsItem["annotation_ref"]
                                         : Json(nullptr);
        const bool bAnnotationSupplied = jsAnnotationRef.is_object();
        bool bAnnotationVerified = false;
        Json jsVerifiedAnnotationRef = nullptr;
        if (bAnnotationSupplied) {
            const std::string strAnnotationId =
                !stringOf(jsAnnotationRef, "id").empty()
                    ? stringOf(jsAnnotationRef, "id")
                    : stringOf(jsAnnotationRef, "package_id");
            std::uint64_t u64AnnotationVersion = 0;
            if (jsAnnotationRef.contains("version") && isUint(jsAnnotationRef["version"])) {
                u64AnnotationVersion = asUint(jsAnnotationRef["version"]);
            } else if (jsAnnotationRef.contains("package_version") &&
                       isUint(jsAnnotationRef["package_version"])) {
                u64AnnotationVersion = asUint(jsAnnotationRef["package_version"]);
            }
            const std::string strAnnotationDigest =
                stringOf(jsAnnotationRef, "digest");
            bool bAnnotationEpisodeOk = true;
            if (jsAnnotationRef.contains("episode_index")) {
                bAnnotationEpisodeOk =
                    isUint(jsAnnotationRef["episode_index"]) &&
                    asUint(jsAnnotationRef["episode_index"]) ==
                        resolvedEpisode.m_u64EpisodeIndex;
            }
            bAnnotationVerified =
                !resolvedEpisode.m_strAnnotationDigest.empty() &&
                !strAnnotationDigest.empty() &&
                strAnnotationDigest == resolvedEpisode.m_strAnnotationDigest &&
                bAnnotationEpisodeOk &&
                (resolvedEpisode.m_strAnnotationPackageId.empty() ||
                 strAnnotationId == resolvedEpisode.m_strAnnotationPackageId) &&
                (resolvedEpisode.m_u64AnnotationVersion == 0 ||
                 u64AnnotationVersion == resolvedEpisode.m_u64AnnotationVersion);
            if (bAnnotationVerified) {
                jsVerifiedAnnotationRef = {
                    {"kind", "annotation"},
                    {"package_id", resolvedEpisode.m_strAnnotationPackageId},
                    {"version", resolvedEpisode.m_u64AnnotationVersion},
                    {"episode_index", resolvedEpisode.m_u64EpisodeIndex},
                    {"digest", resolvedEpisode.m_strAnnotationDigest}};
            }
        }
        const bool bPositiveExposure = u64Exposures > 0;
        if (bAnnotationTargetDeclared && bPositiveExposure) {
            if (!bAnnotationSupplied) {
                log.reason("annotation_target_annotation_ref_missing");
            } else if (!bAnnotationVerified) {
                log.reason("annotation_target_unverified");
            }
        } else if (bAnnotationSupplied && !bAnnotationVerified) {
            // 不作为权威目标声明，仅提示生产者自填标注引用未被冻结证据证实。
            log.warning("annotation_ref_unverified");
        }
        if (bAnnotationTargetDeclared && (!bAnnotationVerified || !bPositiveExposure)) {
            vecRoles.erase(std::remove(vecRoles.begin(), vecRoles.end(), "ANNOTATION_TARGET"),
                           vecRoles.end());
        }

        ConsumedItem item;
        item.m_strEpisodeId = strEpisodeId;
        item.m_strSplit = strSplit;
        item.m_u64Exposures = u64Exposures;
        item.m_vecRoles = std::move(vecRoles);
        item.m_vecDeclaredRoles = std::move(vecDeclaredRoles);
        item.m_bSamplingIssue = bHasExclusions || !bIdentityOk ||
                                (bAnnotationTargetDeclared && !bAnnotationVerified);
        item.m_bIdentityOk = bIdentityOk;
        item.m_strBatch = resolvedEpisode.m_strBatch;
        item.m_strSource = resolvedEpisode.m_strSource;
        item.m_strTaskId = resolvedEpisode.m_strTaskId;
        item.m_strSceneId = resolvedEpisode.m_strSceneId;
        item.m_strDerivedPackageId = resolvedEpisode.m_strDerivedPackageId;
        item.m_u64DerivedVersion = resolvedEpisode.m_u64DerivedVersion;
        item.m_strDerivedManifestDigest = resolvedEpisode.m_strDerivedManifestDigest;
        item.m_u64EpisodeIndex = resolvedEpisode.m_u64EpisodeIndex;
        item.m_jsAnnotationRef = jsAnnotationRef;
        item.m_jsVerifiedAnnotationRef = jsVerifiedAnnotationRef;
        item.m_bAnnotationVerified = bAnnotationVerified;
        item.m_bAnnotationSupplied = bAnnotationSupplied;
        item.m_bAnnotationTargetDeclared = bAnnotationTargetDeclared;
        item.m_bUsed = strSplit == "train" && bIdentityOk && u64Exposures > 0;
        if (jsItem.contains("effective_windows")) {
            item.m_jsWindows = jsItem["effective_windows"];
        } else if (jsItem.contains("windows")) {
            item.m_jsWindows = jsItem["windows"];
        }
        if (strSplit == "train" && u64Exposures == 0) {
            log.warning("zero_exposure_train_item");
            item.m_bSamplingIssue = true;
        }
        if (strSplit != "train") {
            log.warning("training_usage_non_train_item");
        }
        mapEpisodeToItem[strEpisodeId] = usage.m_vecItems.size();
        usage.m_vecItems.push_back(item);
        if (strSplit == "train" &&
            (u64Exposures == 0 || bHasExclusions || !item.m_bIdentityOk ||
             (bAnnotationTargetDeclared && !bAnnotationVerified))) {
            usage.m_vecSamplingItems.push_back(item);
        }
    }

    for (const ConsumedItem &item : usage.m_vecItems) {
        if (!item.m_bUsed) {
            continue;
        }
        usage.m_setConsumedEpisodes.insert(item.m_strEpisodeId);
        if (!item.m_strSource.empty()) {
            usage.m_setConsumedSources.insert(item.m_strSource);
            if (std::find(item.m_vecRoles.begin(), item.m_vecRoles.end(), "ACTION_TARGET") !=
                item.m_vecRoles.end()) {
                usage.m_setActionTargetSources.insert(item.m_strSource);
            }
        }
    }
    if (!usage.m_bCheckpointMatch || !usage.m_bScopeOk || !usage.m_bThroughStepOk) {
        usage.m_bOk = false;
    }
    return usage;
}

// ---- 评估名单/案例 ----

struct MemberRecord {
    std::string m_strEpisodeId;
    std::string m_strBatch;
    std::string m_strSource;
};

std::vector<MemberRecord> parseMembers(const Json &jsMembers, IssueLog &log) {
    std::vector<MemberRecord> vecMembers;
    const Json *pMembers = nullptr;
    for (const char *szKey : {"protected_episodes", "members", "episodes", "val"}) {
        pMembers = arrayField(jsMembers, szKey);
        if (pMembers != nullptr) {
            break;
        }
    }
    if (pMembers == nullptr && jsMembers.is_array()) {
        pMembers = &jsMembers;
    }
    if (pMembers == nullptr || pMembers->size() > kRecollectionEvidenceMaxMembers) {
        log.reason("evaluation_members_invalid");
        return vecMembers;
    }
    std::set<std::string> setSeen;
    for (const Json &jsMember : *pMembers) {
        MemberRecord member;
        if (jsMember.is_string()) {
            member.m_strEpisodeId = jsMember.get<std::string>();
        } else if (jsMember.is_object()) {
            member.m_strEpisodeId = stringOf(jsMember, "episode_id");
            member.m_strBatch = stringOf(jsMember, "collection_batch_id");
            member.m_strSource = stringOf(jsMember, "source_group_id");
        } else {
            log.reason("evaluation_members_invalid");
            return {};
        }
        if (member.m_strEpisodeId.empty() ||
            !setSeen.insert(member.m_strEpisodeId).second) {
            log.reason("evaluation_members_invalid");
            return {};
        }
        vecMembers.push_back(std::move(member));
    }
    return vecMembers;
}

// 固定分类映射中的任务/场景规范化。只接受唯一、无冲突的映射；未映射或映射歧义
// 保留原值并写稳定原因码，不猜测等价关系。
struct TaskSceneMapper {
    std::map<std::string, std::string> m_mapTask;
    std::map<std::string, std::string> m_mapScene;
    std::set<std::string> m_setAmbiguousTask;
    std::set<std::string> m_setAmbiguousScene;

    void addMapping(const std::string &strDimension, const std::string &strSource,
                    const std::string &strTarget) {
        std::map<std::string, std::string> *pMap = nullptr;
        std::set<std::string> *pAmbiguous = nullptr;
        if (strDimension == "task_id" || strDimension == "task") {
            pMap = &m_mapTask;
            pAmbiguous = &m_setAmbiguousTask;
        } else if (strDimension == "scene_id" || strDimension == "scene") {
            pMap = &m_mapScene;
            pAmbiguous = &m_setAmbiguousScene;
        } else {
            return;
        }
        const auto iterExisting = pMap->find(strSource);
        if (iterExisting == pMap->end()) {
            (*pMap)[strSource] = strTarget;
        } else if (iterExisting->second != strTarget) {
            pAmbiguous->insert(strSource);
        }
    }

    void load(const Json &jsClassification) {
        if (!jsClassification.is_object()) {
            return;
        }
        if (const Json *pMappings = arrayField(jsClassification, "mappings")) {
            for (const Json &jsMapping : *pMappings) {
                if (!jsMapping.is_object()) {
                    continue;
                }
                const std::string strDimension = stringOf(jsMapping, "dimension");
                std::string strSource = stringOf(jsMapping, "source_id");
                std::string strTarget = stringOf(jsMapping, "target_id");
                if (strSource.empty()) {
                    strSource = stringOf(jsMapping, "source");
                }
                if (strTarget.empty()) {
                    strTarget = stringOf(jsMapping, "target");
                }
                if (!strSource.empty() && !strTarget.empty()) {
                    addMapping(strDimension, strSource, strTarget);
                }
            }
        }
        for (const char *szKey : {"task_mapping", "task_map", "scene_mapping", "scene_map"}) {
            const Json *pMap = objectField(jsClassification, szKey);
            if (pMap == nullptr) {
                continue;
            }
            const std::string strDimension =
                std::string(szKey).starts_with("task") ? "task_id" : "scene_id";
            for (auto iterMap = pMap->begin(); iterMap != pMap->end(); ++iterMap) {
                if (iterMap.value().is_string()) {
                    addMapping(strDimension, iterMap.key(),
                               iterMap.value().get<std::string>());
                }
            }
        }
    }

    std::string task(const std::string &strRaw) const {
        if (m_setAmbiguousTask.contains(strRaw)) {
            return strRaw;
        }
        const auto iter = m_mapTask.find(strRaw);
        return iter == m_mapTask.end() ? strRaw : iter->second;
    }

    std::string scene(const std::string &strRaw) const {
        if (m_setAmbiguousScene.contains(strRaw)) {
            return strRaw;
        }
        const auto iter = m_mapScene.find(strRaw);
        return iter == m_mapScene.end() ? strRaw : iter->second;
    }

    bool ambiguous(const std::string &strRaw) const {
        return m_setAmbiguousTask.contains(strRaw) || m_setAmbiguousScene.contains(strRaw);
    }
};

struct CaseView {
    std::string m_strCaseId;
    std::string m_strEpisodeId;
    std::string m_strBatch;
    std::string m_strSource;
    std::string m_strTaskId;
    std::string m_strSceneId;
    std::string m_strResult;
    std::string m_strReason;
    std::vector<std::string> m_vecFailureCodes;
    Json m_jsMetrics = Json::array();
    Json m_jsLocator = Json::object();
    Json m_jsEvidenceRefs = Json::array();
    Json m_jsOriginal = Json::object();
};

bool parseCase(
    const Json &jsCase, const SnapshotView &snapshot, const FixedRef &casesBase,
    const std::set<std::string> &setClassificationCodes, const TaskSceneMapper &mapper,
    const std::function<EngineResult(const Json &, std::string &)> &fnReadArtifact,
    IssueLog &log, std::vector<FixedRef> &vecEvidenceRefs, CaseView &caseOut) {
    if (!jsCase.is_object()) {
        log.reason("evaluation_case_invalid");
        return false;
    }
    caseOut.m_strCaseId = stringOf(jsCase, "case_id");
    caseOut.m_strEpisodeId = stringOf(jsCase, "episode_id");
    caseOut.m_strTaskId = stringOf(jsCase, "task_id");
    caseOut.m_strSceneId = stringOf(jsCase, "scene_id");
    caseOut.m_strResult = stringOf(jsCase, "result");
    caseOut.m_strReason = stringOf(jsCase, "reason");
    if (caseOut.m_strReason.empty()) {
        caseOut.m_strReason = stringOf(jsCase, "unknown_reason");
    }
    if (caseOut.m_strReason.empty()) {
        caseOut.m_strReason = stringOf(jsCase, "exclusion_reason");
    }
    bool bOk = true;
    if (!hasBoundedString(jsCase, "case_id") || !hasBoundedString(jsCase, "episode_id") ||
        !hasBoundedString(jsCase, "task_id") || !hasBoundedString(jsCase, "scene_id")) {
        log.reason("evaluation_case_identity_missing");
        bOk = false;
    }
    if (caseOut.m_strResult != "pass" && caseOut.m_strResult != "fail" &&
        caseOut.m_strResult != "unknown" && caseOut.m_strResult != "excluded") {
        log.reason("evaluation_case_result_invalid");
        bOk = false;
    }
    if ((caseOut.m_strResult == "unknown" || caseOut.m_strResult == "excluded") &&
        caseOut.m_strReason.empty()) {
        log.reason("evaluation_case_reason_missing");
        bOk = false;
    }
    const Json *pFailureCodes = arrayField(jsCase, "failure_codes");
    if (pFailureCodes == nullptr) {
        log.reason("evaluation_case_failure_codes_missing");
        bOk = false;
    } else {
        for (const Json &jsCode : *pFailureCodes) {
            if (!jsCode.is_string() || jsCode.get<std::string>().empty()) {
                log.reason("evaluation_case_failure_codes_invalid");
                bOk = false;
                continue;
            }
            const std::string strCode = jsCode.get<std::string>();
            caseOut.m_vecFailureCodes.push_back(strCode);
            if (!setClassificationCodes.empty() &&
                !setClassificationCodes.contains(strCode)) {
                log.reason("evaluation_failure_code_unclassified");
                bOk = false;
            }
        }
    }
    if (caseOut.m_strResult == "fail") {
        if (caseOut.m_vecFailureCodes.empty()) {
            log.reason("evaluation_case_failure_code_missing");
            bOk = false;
        }
        // 分类表为空时无法证明失败码属于固定分类，不能作为决定性失败证据。
        if (setClassificationCodes.empty()) {
            log.reason("evaluation_failure_code_unclassified");
            bOk = false;
        }
    }
    if (jsCase.contains("metrics")) {
        if (!jsCase["metrics"].is_array() && !jsCase["metrics"].is_object()) {
            log.reason("evaluation_case_metrics_invalid");
            bOk = false;
        } else {
            caseOut.m_jsMetrics = jsCase["metrics"];
        }
    }
    const Json *pLocator = objectField(jsCase, "locator");
    if (pLocator == nullptr) {
        log.reason("evaluation_case_locator_missing");
        bOk = false;
    } else {
        caseOut.m_jsLocator = *pLocator;
    }
    const Json *pEvidenceRefs = arrayField(jsCase, "evidence_refs");
    if (pEvidenceRefs == nullptr || pEvidenceRefs->size() > kRecollectionEvidenceMaxRefsPerField) {
        log.reason("evaluation_case_evidence_refs_invalid");
        bOk = false;
    } else {
        if (caseOut.m_strResult == "fail" && pEvidenceRefs->empty()) {
            log.reason("evaluation_case_evidence_refs_missing");
            bOk = false;
        }
        caseOut.m_jsEvidenceRefs = *pEvidenceRefs;
        for (const Json &jsRef : *pEvidenceRefs) {
            FixedRef evidenceRef;
            if (!parseResolvedRef(jsRef, casesBase, evidenceRef)) {
                log.reason("evaluation_case_evidence_ref_invalid");
                bOk = false;
                continue;
            }
            // 逐案例证据必须实际读取并核对字节，不能只钉路径。
            const ArtifactRead evidenceRead =
                readFixedArtifact(fnReadArtifact, evidenceRef, "evaluation_case_evidence", log);
            if (evidenceRead.m_bOk) {
                vecEvidenceRefs.push_back(evidenceRef);
            }
        }
    }
    const auto iterEpisode = snapshot.m_mapEpisodes.find(caseOut.m_strEpisodeId);
    if (iterEpisode == snapshot.m_mapEpisodes.end()) {
        log.reason("evaluation_case_not_in_val_members");
        bOk = false;
    } else {
        caseOut.m_strBatch = iterEpisode->second.m_strBatch;
        caseOut.m_strSource = iterEpisode->second.m_strSource;
        const std::string strDeclaredBatch = stringOf(jsCase, "collection_batch_id");
        const std::string strDeclaredSource = stringOf(jsCase, "source_group_id");
        if ((!strDeclaredBatch.empty() && strDeclaredBatch != caseOut.m_strBatch) ||
            (!strDeclaredSource.empty() && strDeclaredSource != caseOut.m_strSource)) {
            log.reason("evaluation_case_identity_mismatch");
            bOk = false;
        }
        // 权威任务/场景来自冻结快照逐集证据，案例自填值只能核对，不能覆盖。
        const std::string strAuthoritativeTask =
            mapper.task(iterEpisode->second.m_strTaskId);
        const std::string strAuthoritativeScene =
            mapper.scene(iterEpisode->second.m_strSceneId);
        if (mapper.ambiguous(iterEpisode->second.m_strTaskId) ||
            mapper.ambiguous(iterEpisode->second.m_strSceneId)) {
            log.reason("classification_mapping_ambiguous");
            bOk = false;
        }
        if (strAuthoritativeTask.empty() || strAuthoritativeScene.empty()) {
            log.reason("evaluation_member_task_scene_missing");
            bOk = false;
        } else if (strAuthoritativeTask != caseOut.m_strTaskId ||
                   strAuthoritativeScene != caseOut.m_strSceneId) {
            log.reason("evaluation_case_task_scene_mismatch");
            bOk = false;
            // 分组仍使用权威值，避免自填字段改变统计口径。
            caseOut.m_strTaskId = strAuthoritativeTask;
            caseOut.m_strSceneId = strAuthoritativeScene;
        }
    }
    if (snapshot.m_mapSplitOf.contains(caseOut.m_strEpisodeId) &&
        snapshot.m_mapSplitOf.at(caseOut.m_strEpisodeId) != "val") {
        log.reason("evaluation_case_not_in_val_split");
        bOk = false;
    }
    caseOut.m_jsOriginal = jsCase;
    return bOk;
}

std::set<std::string> classificationCodes(const Json &jsClassification) {
    std::set<std::string> setCodes;
    const Json *pCodes = nullptr;
    for (const char *szKey : {"failure_codes", "codes", "failure_code"}) {
        pCodes = arrayField(jsClassification, szKey);
        if (pCodes != nullptr) {
            break;
        }
    }
    if (pCodes == nullptr) {
        return setCodes;
    }
    for (const Json &jsCode : *pCodes) {
        if (jsCode.is_string()) {
            setCodes.insert(jsCode.get<std::string>());
        } else if (jsCode.is_object()) {
            const std::string strId = stringOf(jsCode, "id");
            const std::string strCode = stringOf(jsCode, "code");
            if (!strId.empty()) {
                setCodes.insert(strId);
            }
            if (!strCode.empty()) {
                setCodes.insert(strCode);
            }
        }
    }
    return setCodes;
}

// ---- 输出分组 ----

struct GroupView {
    std::string m_strTaskId;
    std::string m_strSceneId;
    std::set<std::string> m_setExpectedSources;
    std::set<std::string> m_setValidSources;
    std::set<std::string> m_setFailedSources;
    std::set<std::string> m_setValidBatches;
    std::set<std::string> m_setCaseIds;
    std::set<std::string> m_setFailureCodes;
    std::vector<Json> m_vecCases;
    std::vector<Json> m_vecConsumed;
    std::vector<Json> m_vecSamplingItems;
    bool m_bSamplingIssues = false;
};

std::string sourceConclusion(const std::vector<CaseView> &vecCases) {
    bool bAnyFail = false;
    bool bAnyUnknown = false;
    bool bAllPass = true;
    if (vecCases.empty()) {
        return "unknown";
    }
    for (const CaseView &caseView : vecCases) {
        if (caseView.m_strResult == "fail") {
            bAnyFail = true;
            bAllPass = false;
        } else if (caseView.m_strResult == "unknown" || caseView.m_strResult == "excluded") {
            bAnyUnknown = true;
            bAllPass = false;
        } else if (caseView.m_strResult != "pass") {
            bAnyUnknown = true;
            bAllPass = false;
        }
    }
    if (bAnyFail) {
        return "fail";
    }
    if (bAnyUnknown) {
        return "unknown";
    }
    return bAllPass ? "pass" : "unknown";
}

Json consumedToJson(const ConsumedItem &item, const char *szSource) {
    const std::string strSource = item.m_strSource.empty() ? szSource : item.m_strSource;
    const Json jsEpisodeRef = {
        {"kind", "derived_episode"},
        {"episode_id", item.m_strEpisodeId},
        {"package_id", item.m_strDerivedPackageId},
        {"version", item.m_u64DerivedVersion},
        {"manifest_digest", item.m_strDerivedManifestDigest},
        {"episode_index", item.m_u64EpisodeIndex},
        {"source_group_id", strSource},
        {"collection_batch_id", item.m_strBatch}};
    const std::string strAnnotationStatus =
        item.m_bAnnotationTargetDeclared && !item.m_bAnnotationVerified
            ? "unverified"
            : (item.m_bAnnotationSupplied ? (item.m_bAnnotationVerified ? "verified"
                                                                        : "unverified")
                                          : "not_supplied");
    return Json{{"episode_id", item.m_strEpisodeId},
                {"source_group_id", strSource},
                {"collection_batch_id", item.m_strBatch},
                {"derived_package_id", item.m_strDerivedPackageId},
                {"derived_version", item.m_u64DerivedVersion},
                {"derived_manifest_digest", item.m_strDerivedManifestDigest},
                {"episode_index", item.m_u64EpisodeIndex},
                {"episode_ref", jsEpisodeRef},
                {"input_roles", item.m_vecRoles},
                {"declared_input_roles", item.m_vecDeclaredRoles},
                {"sampling_exposures", item.m_u64Exposures},
                {"annotation_ref",
                 item.m_bAnnotationVerified ? item.m_jsVerifiedAnnotationRef : Json(nullptr)},
                {"declared_annotation_ref", item.m_jsAnnotationRef},
                {"annotation_basis", {{"status", strAnnotationStatus}}},
                {"windows", item.m_jsWindows}};
}

EngineResult errorResult(int nStatus, const std::string &strCode,
                         const std::string &strMessage) {
    return EngineResult(nStatus, {{"error", {{"code", strCode}, {"message", strMessage}}}});
}

// 若评估配置/反馈声明了比例指标，必须用分子/分母精确对账。
bool checkDeclaredRatio(const Json &jsConfig, const Json &jsFeedback, const std::string &strTaskId,
                        const std::string &strSceneId, std::uint64_t u64Failed,
                        std::uint64_t u64Valid, IssueLog &log) {
    std::vector<Json> vecDeclarations;
    for (const char *szKey : {"matching_ratio", "ratio_metric", "metric", "ratio"}) {
        const Json *pDecl = objectField(jsConfig, szKey);
        if (pDecl != nullptr) {
            vecDeclarations.push_back(*pDecl);
        }
    }
    if (const Json *pMetrics = arrayField(jsConfig, "metrics")) {
        for (const Json &jsMetric : *pMetrics) {
            if (jsMetric.is_object() && jsMetric.contains("numerator") &&
                jsMetric.contains("denominator")) {
                vecDeclarations.push_back(jsMetric);
            }
        }
    }
    const Json *pGroups = arrayField(jsFeedback, "groups");
    if (pGroups != nullptr) {
        for (const Json &jsGroup : *pGroups) {
            if (stringOf(jsGroup, "task_id") != strTaskId ||
                stringOf(jsGroup, "scene_id") != strSceneId) {
                continue;
            }
            const Json *pMetrics = arrayField(jsGroup, "metrics");
            if (pMetrics == nullptr) {
                continue;
            }
            for (const Json &jsMetric : *pMetrics) {
                if (jsMetric.is_object() && jsMetric.contains("numerator") &&
                    jsMetric.contains("denominator")) {
                    vecDeclarations.push_back(jsMetric);
                }
            }
        }
    }
    bool bChecked = false;
    for (const Json &jsDecl : vecDeclarations) {
        if (!jsDecl.is_object() || !jsDecl.contains("numerator") ||
            !jsDecl.contains("denominator")) {
            continue;
        }
        const std::string strDeclTask = stringOf(jsDecl, "task_id");
        const std::string strDeclScene = stringOf(jsDecl, "scene_id");
        if ((!strDeclTask.empty() && strDeclTask != strTaskId) ||
            (!strDeclScene.empty() && strDeclScene != strSceneId)) {
            continue;
        }
        if (!isUint(jsDecl["numerator"]) || !isUint(jsDecl["denominator"])) {
            log.reason("evaluation_ratio_declaration_invalid");
            bChecked = true;
            continue;
        }
        bChecked = true;
        std::string strMetric = stringOf(jsDecl, "name");
        if (strMetric.empty()) {
            strMetric = stringOf(jsDecl, "metric");
        }
        if (strMetric.empty()) {
            strMetric = stringOf(jsDecl, "metric_id");
        }
        std::transform(strMetric.begin(), strMetric.end(), strMetric.begin(),
                       [](unsigned char cChar) {
                           return static_cast<char>(std::tolower(cChar));
                       });
        const bool bPassMetric = strMetric.find("pass") != std::string::npos ||
                                 strMetric.find("success") != std::string::npos ||
                                 strMetric.find("accuracy") != std::string::npos;
        const std::uint64_t u64Numerator = asUint(jsDecl["numerator"]);
        const std::uint64_t u64Denominator = asUint(jsDecl["denominator"]);
        const std::uint64_t u64ExpectedNumerator =
            bPassMetric ? (u64Valid >= u64Failed ? u64Valid - u64Failed : 0) : u64Failed;
        if (u64Denominator != u64Valid || u64Numerator != u64ExpectedNumerator) {
            log.reason("evaluation_ratio_mismatch");
        }
    }
    if (!bChecked && u64Valid > 0) {
        // 没有声明的分子/分母时保留诊断，但首版固定策略允许只按案例聚合；
        // 一旦声明了比例，就必须精确对账。
        log.warning("evaluation_ratio_declaration_missing");
    }
    return bChecked;
}

}  // namespace

EngineResult normalizeRecollectionEvidence(
    const Json &jsRegisteredFeedback, const Json &jsInputArtifact,
    const std::function<EngineResult(const Json &, std::string &)> &fnReadArtifact,
    const std::function<EngineResult(const std::string &)> &fnReadSnapshot) {
    try {
        if (!fnReadArtifact || !fnReadSnapshot) {
            failInput("invalid_recollection_reader", "缺少只读证据访问器");
        }

        // ---- 登记反馈 ----
        if (!jsRegisteredFeedback.is_object()) {
            failInput("invalid_registered_feedback", "已登记反馈必须是对象");
        }
        Json jsRegisteredArtifact = Json::object();
        if (objectField(jsRegisteredFeedback, "artifact") != nullptr) {
            jsRegisteredArtifact = jsRegisteredFeedback["artifact"];
        }
        Json jsFeedback = jsRegisteredFeedback;
        if (objectField(jsRegisteredFeedback, "feedback") != nullptr) {
            jsFeedback = jsRegisteredFeedback["feedback"];
        }

        // ---- 顶层输入 ----
        const bool bInlineInput = jsInputArtifact.is_object() &&
                                  !jsInputArtifact.contains("package_id") &&
                                  jsInputArtifact.contains("schema_version");
        Json jsInput;
        FixedRef inputRef;
        ArtifactRead inputRead;
        IssueLog log;
        if (bInlineInput) {
            jsInput = jsInputArtifact;
        } else {
            if (!parseFixedRef(jsInputArtifact, inputRef)) {
                failInput("invalid_recollection_input_ref", "输入固定引用不完整");
            }
            inputRead = readFixedArtifact(fnReadArtifact, inputRef, "recollection_input", log);
            if (!inputRead.m_bOk) {
                // 顶层输入不可读按项目隔离语义返回安全 404；超限保留 413，
                // 后端暂时不可用保留 503。嵌套证据缺失仍走 200 诊断正文。
                if (inputRead.m_nStatus == 413) {
                    return errorResult(413, "recollection_input_too_large",
                                       "输入证据超过读取上限");
                }
                if (inputRead.m_nStatus == 503) {
                    return errorResult(503, "service_unavailable", "输入证据暂时不可读");
                }
                return errorResult(404, "not_found", "输入证据不存在");
            }
            try {
                jsInput = parseBoundedBytes(inputRead.m_strBytes, "recollection-input.json");
            } catch (const RecollectionError &errorThrown) {
                return errorResult(errorThrown.m_nStatus, errorThrown.m_strCode,
                                   errorThrown.m_strMessage);
            }
        }

        // 严格 v1 顶层字段：未知字段/类型错误直接拒绝，不用猜测补齐。
        const std::set<std::string> setAllowedTop = {
            "schema_version", "checkpoint_ref", "evaluation_id", "evaluation_feedback_ref",
            "evaluation_cases_ref", "classification_ref", "training_segments", "declared_gaps"};
        for (auto iterField = jsInput.begin(); iterField != jsInput.end(); ++iterField) {
            if (!setAllowedTop.contains(iterField.key())) {
                failInput("invalid_recollection_input",
                          "未知顶层字段: " + iterField.key());
            }
        }
        if (!jsInput.contains("schema_version") || !isUint(jsInput["schema_version"]) ||
            asUint(jsInput["schema_version"]) != 1) {
            failInput("unsupported_recollection_schema", "仅支持 schema_version=1");
        }
        for (const char *szKey : {"checkpoint_ref", "evaluation_id", "evaluation_feedback_ref",
                                  "evaluation_cases_ref", "classification_ref",
                                  "training_segments", "declared_gaps"}) {
            if (!jsInput.contains(szKey)) {
                failInput("invalid_recollection_input", std::string("缺少顶层字段: ") + szKey);
            }
        }
        if (!jsInput["checkpoint_ref"].is_object() || !jsInput["evaluation_id"].is_string() ||
            !jsInput["evaluation_feedback_ref"].is_object() ||
            !jsInput["evaluation_cases_ref"].is_object() ||
            !jsInput["classification_ref"].is_object() ||
            !jsInput["training_segments"].is_array() || !jsInput["declared_gaps"].is_array()) {
            failInput("invalid_recollection_input", "顶层字段类型不正确");
        }
        if (jsInput["training_segments"].size() > kRecollectionEvidenceMaxSegments) {
            failInput("recollection_input_too_large", "训练段超过上限");
        }
        if (jsInput["declared_gaps"].size() > kRecollectionEvidenceMaxRefsPerField) {
            failInput("recollection_input_too_large", "declared_gaps 超过上限");
        }
        const std::string strEvaluationId = jsInput["evaluation_id"].get<std::string>();
        if (strEvaluationId.empty() ||
            strEvaluationId.size() > kRecollectionEvidenceMaxStringBytes) {
            failInput("invalid_recollection_input", "evaluation_id 不能为空");
        }
        Checkpoint topCheckpoint;
        if (!parseCheckpoint(jsInput["checkpoint_ref"], topCheckpoint)) {
            failInput("invalid_recollection_input", "checkpoint_ref 不是完整 native_checkpoint");
        }
        FixedRef feedbackRef;
        FixedRef casesRef;
        FixedRef classificationRef;
        if (!parseFixedRef(jsInput["evaluation_feedback_ref"], feedbackRef) ||
            !parseFixedRef(jsInput["evaluation_cases_ref"], casesRef) ||
            !parseFixedRef(jsInput["classification_ref"], classificationRef)) {
            failInput("invalid_recollection_input", "固定引用不完整");
        }

        // ---- 已登记报告与实际文件对账 ----
        IssueLog reportLog;
        ArtifactRead feedbackRead =
            readFixedArtifact(fnReadArtifact, feedbackRef, "evaluation_feedback", log);
        Json jsFeedbackFile = Json::object();
        if (feedbackRead.m_bOk) {
            if (!parseNestedArtifact(feedbackRead, "evaluation_feedback", log, jsFeedbackFile)) {
                jsFeedbackFile = Json::object();
            }
            if (!jsFeedbackFile.empty()) {
                const std::string strFileEvaluationId = stringOf(jsFeedbackFile, "evaluation_id");
                if (!strFileEvaluationId.empty() && strFileEvaluationId != strEvaluationId) {
                    log.reason("evaluation_feedback_id_mismatch");
                }
                if (jsFeedback.is_object() && !jsFeedback.empty()) {
                    for (const char *szKey : {"feedback_id", "revision", "source_kind",
                                              "dataset_role", "evaluation_id"}) {
                        if (jsFeedback.contains(szKey) && jsFeedbackFile.contains(szKey) &&
                            jsFeedback[szKey] != jsFeedbackFile[szKey]) {
                            log.reason("evaluation_feedback_content_mismatch");
                            break;
                        }
                    }
                    // 归一化记录可能给 model_ref 增加 resolution/comparison_digest，
                    // 只比较规范检查点身份，不比较展示字段。
                    if (jsFeedback.contains("model_ref") && jsFeedbackFile.contains("model_ref")) {
                        Checkpoint registeredCheckpoint;
                        Checkpoint fileCheckpoint;
                        if (!parseCheckpoint(jsFeedback["model_ref"], registeredCheckpoint) ||
                            !parseCheckpoint(jsFeedbackFile["model_ref"], fileCheckpoint) ||
                            !sameCheckpoint(registeredCheckpoint, fileCheckpoint)) {
                            log.reason("evaluation_feedback_content_mismatch");
                        }
                    }
                    if (jsFeedback.contains("data_ref") && jsFeedbackFile.contains("data_ref")) {
                        const Json &registeredData = jsFeedback["data_ref"];
                        const Json &fileData = jsFeedbackFile["data_ref"];
                        const bool bSameData =
                            stringOf(registeredData, "snapshot_id") ==
                                stringOf(fileData, "snapshot_id") &&
                            stringOf(registeredData, "snapshot_sha256") ==
                                stringOf(fileData, "snapshot_sha256") &&
                            stringOf(registeredData, "splits_sha256") ==
                                stringOf(fileData, "splits_sha256") &&
                            stringOf(registeredData, "split") == stringOf(fileData, "split");
                        if (!bSameData) {
                            log.reason("evaluation_feedback_content_mismatch");
                        }
                    }
                    if (jsFeedback.contains("evaluation_config_ref") &&
                        jsFeedbackFile.contains("evaluation_config_ref")) {
                        const Json &registeredConfigJson = jsFeedback["evaluation_config_ref"];
                        const Json &fileConfigJson = jsFeedbackFile["evaluation_config_ref"];
                        if (stringOf(registeredConfigJson, "path") !=
                                stringOf(fileConfigJson, "path") ||
                            stringOf(registeredConfigJson, "sha256") !=
                                stringOf(fileConfigJson, "sha256")) {
                            log.reason("evaluation_feedback_content_mismatch");
                        }
                    }
                }
            }
        }
        if (jsFeedback.is_object() && jsFeedback.empty() && !jsFeedbackFile.empty()) {
            jsFeedback = jsFeedbackFile;
        }
        if (!jsFeedback.is_object()) {
            return errorResult(422, "invalid_registered_feedback", "已登记反馈必须包含 feedback 对象");
        }
        if (!jsRegisteredArtifact.is_object() || jsRegisteredArtifact.empty()) {
            log.warning("registered_feedback_artifact_missing");
        } else {
            FixedRef registeredRef;
            if (!parseFixedRef(jsRegisteredArtifact, registeredRef) ||
                !sameRef(registeredRef, feedbackRef)) {
                log.reason("evaluation_feedback_ref_mismatch");
            }
        }
        if (stringOf(jsFeedback, "source_kind") != "offline_validation") {
            log.reason("evaluation_source_kind_not_offline_validation");
        }
        if (stringOf(jsFeedback, "dataset_role") != "validation") {
            log.reason("evaluation_dataset_role_not_validation");
        }
        if (!jsFeedback.contains("evaluation_id") ||
            stringOf(jsFeedback, "evaluation_id") != strEvaluationId) {
            log.reason("evaluation_feedback_id_mismatch");
        }
        Checkpoint feedbackCheckpoint;
        if (!jsFeedback.contains("model_ref") ||
            !parseCheckpoint(jsFeedback["model_ref"], feedbackCheckpoint)) {
            log.reason("evaluation_model_ref_incomplete");
        } else if (!sameCheckpoint(feedbackCheckpoint, topCheckpoint)) {
            log.reason("evaluation_model_ref_mismatch");
        }
        const Json *pDataRef = objectField(jsFeedback, "data_ref");
        if (pDataRef == nullptr) {
            log.reason("evaluation_data_ref_missing");
        }
        FixedRef feedbackMembersRef;
        FixedRef feedbackConfigRef;
        std::string strEvalSnapshotId;
        std::string strEvalSnapshotSha;
        std::string strEvalSplitsSha;
        if (pDataRef != nullptr) {
            strEvalSnapshotId = stringOf(*pDataRef, "snapshot_id");
            strEvalSnapshotSha = stringOf(*pDataRef, "snapshot_sha256");
            strEvalSplitsSha = stringOf(*pDataRef, "splits_sha256");
            if (!isSha256(strEvalSnapshotSha) || !isSha256(strEvalSplitsSha)) {
                log.reason("evaluation_snapshot_digest_missing");
            }
            if (stringOf(*pDataRef, "split") != "val") {
                log.reason("evaluation_split_not_val");
            }
            const Json *pMembersRef = objectField(*pDataRef, "members_ref");
            if (pMembersRef == nullptr ||
                !parseResolvedRef(*pMembersRef, feedbackRef, feedbackMembersRef)) {
                log.reason("evaluation_members_ref_missing");
            }
        }
        const Json *pConfigRef = objectField(jsFeedback, "evaluation_config_ref");
        if (pConfigRef == nullptr ||
            !parseResolvedRef(*pConfigRef, feedbackRef, feedbackConfigRef)) {
            log.reason("evaluation_config_ref_missing");
        }

        // ---- 权威快照与评估名单 ----
        SnapshotCache snapshotCache;
        SnapshotView evalSnapshot;
        if (!strEvalSnapshotId.empty()) {
            evalSnapshot = loadSnapshot(strEvalSnapshotId, fnReadSnapshot, snapshotCache, log);
            Json jsEvalSnapshotRef = {{"snapshot_id", strEvalSnapshotId},
                                      {"snapshot_sha256", strEvalSnapshotSha},
                                      {"splits_sha256", strEvalSplitsSha}};
            if (!checkSnapshotRef(jsEvalSnapshotRef, evalSnapshot, "evaluation_snapshot", log)) {
                // 已记录的精确原因足够；继续使用可解析部分做诊断。
            }
        } else {
            log.reason("evaluation_snapshot_missing");
        }
        std::vector<MemberRecord> vecValMembers;
        bool bMembersReadOk = false;
        if (!feedbackMembersRef.m_strPath.empty()) {
            ArtifactRead membersRead =
                readFixedArtifact(fnReadArtifact, feedbackMembersRef, "evaluation_members", log);
            bMembersReadOk = membersRead.m_bOk;
            Json jsMembers;
            if (parseNestedArtifact(membersRead, "evaluation_members", log, jsMembers)) {
                vecValMembers = parseMembers(jsMembers, log);
            }
        }
        std::set<std::string> setValEpisodeIds;
        for (const Json &jsEpisodeId : evalSnapshot.m_jsSplits.value("val", Json::array())) {
            if (jsEpisodeId.is_string()) {
                setValEpisodeIds.insert(jsEpisodeId.get<std::string>());
            }
        }
        std::set<std::string> setMemberEpisodeIds;
        for (const MemberRecord &member : vecValMembers) {
            setMemberEpisodeIds.insert(member.m_strEpisodeId);
            const auto iterEpisode = evalSnapshot.m_mapEpisodes.find(member.m_strEpisodeId);
            if (iterEpisode == evalSnapshot.m_mapEpisodes.end()) {
                log.reason("evaluation_members_not_in_snapshot");
            } else if ((!member.m_strBatch.empty() &&
                        member.m_strBatch != iterEpisode->second.m_strBatch) ||
                       (!member.m_strSource.empty() &&
                        member.m_strSource != iterEpisode->second.m_strSource)) {
                log.reason("evaluation_members_identity_mismatch");
            }
        }
        if (vecValMembers.empty() || setMemberEpisodeIds != setValEpisodeIds) {
            log.reason("evaluation_members_mismatch");
        }

        // ---- 评估配置 ----
        Json jsEvalConfig = Json::object();
        bool bConfigReadOk = false;
        if (!feedbackConfigRef.m_strPath.empty()) {
            ArtifactRead configRead =
                readFixedArtifact(fnReadArtifact, feedbackConfigRef, "evaluation_config", log);
            bConfigReadOk = configRead.m_bOk;
            parseNestedArtifact(configRead, "evaluation_config", log, jsEvalConfig);
        }
        if (jsEvalConfig.is_object() && !jsEvalConfig.empty()) {
            if (stringOf(jsEvalConfig, "case_aggregation") !=
                kRecollectionCaseAggregationAnyFailAllPassV1) {
                log.reason("evaluation_case_aggregation_unsupported");
            }
        }

        // ---- 分类表 ----
        Json jsClassification = Json::object();
        ArtifactRead classificationRead =
            readFixedArtifact(fnReadArtifact, classificationRef, "classification", log);
        parseNestedArtifact(classificationRead, "classification", log, jsClassification);
        const std::set<std::string> setClassificationCodes =
            jsClassification.is_object() ? classificationCodes(jsClassification)
                                         : std::set<std::string>();
        TaskSceneMapper mapper;
        mapper.load(jsClassification);

        // ---- 训练段/恢复链 ----
        struct SegmentView {
            Checkpoint m_checkpoint;
            Checkpoint m_parent;
            bool m_bHasParent = false;
            Json m_jsSnapshotRef = Json::object();
            std::uint64_t m_u64Start = 0;
            std::uint64_t m_u64End = 0;
            std::uint64_t m_u64RunStart = 0;
            SnapshotView m_snapshot;
            UsageView m_usage;
            FixedRef m_runRef;
            FixedRef m_usageRef;
            FixedRef m_windowRef;
            bool m_bRunRead = false;
            bool m_bUsageRead = false;
            bool m_bWindowRead = false;
            bool m_bHasWindow = false;
            Json m_jsWindow = Json::object();
        };
        std::vector<SegmentView> vecSegments;
        const Json &jsSegments = jsInput["training_segments"];
        for (std::size_t nIndex = 0; nIndex < jsSegments.size(); ++nIndex) {
            const Json &jsSegment = jsSegments[nIndex];
            SegmentView segment;
            if (!jsSegment.is_object()) {
                log.reason("training_segment_invalid");
                continue;
            }
            if (!jsSegment.contains("checkpoint_ref") ||
                !parseCheckpoint(jsSegment["checkpoint_ref"], segment.m_checkpoint)) {
                log.reason("training_segment_checkpoint_invalid");
                continue;
            }
            if (!jsSegment.contains("step_start_exclusive") ||
                !isUint(jsSegment["step_start_exclusive"]) ||
                !jsSegment.contains("step_end_inclusive") ||
                !isUint(jsSegment["step_end_inclusive"])) {
                log.reason("training_segment_steps_missing");
                continue;
            }
            segment.m_u64Start = asUint(jsSegment["step_start_exclusive"]);
            segment.m_u64End = asUint(jsSegment["step_end_inclusive"]);
            if (segment.m_u64Start >= segment.m_u64End) {
                log.reason("training_segment_steps_invalid");
                continue;
            }
            if (segment.m_checkpoint.m_u64Step != segment.m_u64End) {
                log.reason("training_segment_checkpoint_step_mismatch");
            }
            if (jsSegment.contains("parent_checkpoint_ref") &&
                !jsSegment["parent_checkpoint_ref"].is_null()) {
                if (!parseCheckpoint(jsSegment["parent_checkpoint_ref"], segment.m_parent)) {
                    log.reason("training_segment_parent_invalid");
                } else {
                    segment.m_bHasParent = true;
                }
            }
            if (!objectField(jsSegment, "snapshot_ref")) {
                log.reason("training_segment_snapshot_missing");
            } else {
                segment.m_jsSnapshotRef = jsSegment["snapshot_ref"];
            }
            FixedRef runRef;
            FixedRef usageRef;
            FixedRef windowRef;
            bool bHasRun = false;
            bool bHasUsage = false;
            bool bHasWindow = false;
            const Json *pRunRef = objectField(jsSegment, "training_run_ref");
            if (pRunRef != nullptr &&
                parseResolvedRef(*pRunRef, inputRef, runRef)) {
                bHasRun = true;
            } else {
                log.reason("training_segment_run_ref_invalid");
            }
            const Json *pUsageRef = objectField(jsSegment, "data_usage_ref");
            if (pUsageRef != nullptr &&
                parseResolvedRef(*pUsageRef, inputRef, usageRef)) {
                bHasUsage = true;
            } else {
                log.reason("training_segment_usage_ref_invalid");
            }
            const auto iterWindow = jsSegment.find("window_usage_ref");
            if (iterWindow != jsSegment.end() && !iterWindow->is_null()) {
                if (iterWindow->is_object() &&
                    parseResolvedRef(*iterWindow, inputRef, windowRef)) {
                    bHasWindow = true;
                } else {
                    log.reason("training_segment_window_ref_invalid");
                }
            }
            segment.m_runRef = runRef;
            segment.m_usageRef = usageRef;
            segment.m_windowRef = windowRef;
            segment.m_bHasWindow = bHasWindow;

            // 链：根段无父，后续父必须是上一段检查点；步区间连续。
            if (nIndex == 0) {
                if (segment.m_bHasParent) {
                    log.reason("training_chain_root_has_parent");
                }
                if (segment.m_u64Start != 0) {
                    log.reason("training_chain_root_start_not_zero");
                }
            } else {
                if (!vecSegments.empty() && segment.m_bHasParent) {
                    if (!sameCheckpoint(segment.m_parent,
                                        vecSegments.back().m_checkpoint)) {
                        log.reason("training_chain_parent_mismatch");
                    }
                    if (segment.m_u64Start != vecSegments.back().m_u64End) {
                        log.reason("training_chain_steps_not_contiguous");
                    }
                } else if (vecSegments.empty()) {
                    log.reason("training_chain_root_invalid");
                }
            }

            // 快照：段内声明必须匹配权威导出。
            if (!segment.m_jsSnapshotRef.is_null() && segment.m_jsSnapshotRef.is_object()) {
                const std::string strSnapshotId =
                    stringOf(segment.m_jsSnapshotRef, "snapshot_id");
                if (strSnapshotId.empty()) {
                    log.reason("training_segment_snapshot_incomplete");
                } else {
                    segment.m_snapshot = loadSnapshot(strSnapshotId, fnReadSnapshot,
                                                      snapshotCache, log);
                    checkSnapshotRef(segment.m_jsSnapshotRef, segment.m_snapshot,
                                     "training_segment_snapshot", log);
                }
            }
            if (bHasRun) {
                ArtifactRead runRead =
                    readFixedArtifact(fnReadArtifact, runRef, "training_run", log);
                segment.m_bRunRead = runRead.m_bOk;
                Json jsRun;
                if (parseNestedArtifact(runRead, "training_run", log, jsRun)) {
                    checkRunArtifact(jsRun, segment.m_checkpoint,
                                     segment.m_bHasParent ? &segment.m_parent : nullptr,
                                     segment.m_jsSnapshotRef, segment.m_u64Start,
                                     segment.m_u64End, log);
                    if (jsRun.contains("step_start_exclusive") &&
                        isUint(jsRun["step_start_exclusive"])) {
                        segment.m_u64RunStart = asUint(jsRun["step_start_exclusive"]);
                    }
                }
            }
            if (bHasUsage) {
                ArtifactRead usageRead =
                    readFixedArtifact(fnReadArtifact, usageRef, "training_usage", log);
                segment.m_bUsageRead = usageRead.m_bOk;
                Json jsUsage;
                if (parseNestedArtifact(usageRead, "training_usage", log, jsUsage)) {
                    segment.m_usage = parseUsage(jsUsage, segment.m_checkpoint,
                                                 segment.m_snapshot, segment.m_u64End, log);
                }
            }
            if (bHasWindow) {
                ArtifactRead windowRead =
                    readFixedArtifact(fnReadArtifact, windowRef, "window_usage", log);
                segment.m_bWindowRead = windowRead.m_bOk;
                if (parseNestedArtifact(windowRead, "window_usage", log, segment.m_jsWindow)) {
                    if (segment.m_jsWindow.contains("checkpoint_ref")) {
                        Checkpoint windowCheckpoint;
                        if (!parseCheckpoint(segment.m_jsWindow["checkpoint_ref"],
                                             windowCheckpoint) ||
                            !sameCheckpoint(windowCheckpoint, segment.m_checkpoint)) {
                            log.reason("window_usage_checkpoint_mismatch");
                        }
                    }
                }
            } else {
                log.warning("window_usage_missing");
            }
            vecSegments.push_back(std::move(segment));
        }
        if (vecSegments.empty()) {
            log.reason("training_segments_missing");
        }
        if (!vecSegments.empty()) {
            const Checkpoint &finalCheckpoint = vecSegments.back().m_checkpoint;
            if (!sameCheckpoint(finalCheckpoint, topCheckpoint)) {
                log.reason("training_final_checkpoint_mismatch");
            }
            if (evalSnapshot.m_bOk && vecSegments.back().m_snapshot.m_bOk &&
                (vecSegments.back().m_snapshot.m_strId != evalSnapshot.m_strId ||
                 vecSegments.back().m_snapshot.m_strSnapshotSha !=
                     evalSnapshot.m_strSnapshotSha ||
                 vecSegments.back().m_snapshot.m_strSplitsSha != evalSnapshot.m_strSplitsSha)) {
                log.reason("training_evaluation_snapshot_mismatch");
            }
        }

        // ---- 评估案例 ----
        Json jsCasesDoc = Json::object();
        ArtifactRead casesRead =
            readFixedArtifact(fnReadArtifact, casesRef, "evaluation_cases", log);
        parseNestedArtifact(casesRead, "evaluation_cases", log, jsCasesDoc);
        if (!jsCasesDoc.is_object() || jsCasesDoc.empty()) {
            log.reason("evaluation_cases_unavailable");
        } else {
            if (jsCasesDoc.contains("schema_version") &&
                (!isUint(jsCasesDoc["schema_version"]) ||
                 asUint(jsCasesDoc["schema_version"]) != 1)) {
                log.reason("evaluation_cases_schema_unsupported");
            }
            if (stringOf(jsCasesDoc, "evaluation_id") != strEvaluationId) {
                log.reason("evaluation_cases_id_mismatch");
            }
            Checkpoint casesCheckpoint;
            if (!jsCasesDoc.contains("checkpoint_ref") ||
                !parseCheckpoint(jsCasesDoc["checkpoint_ref"], casesCheckpoint) ||
                !sameCheckpoint(casesCheckpoint, topCheckpoint)) {
                log.reason("evaluation_cases_checkpoint_mismatch");
                casesCheckpoint = Checkpoint{};
            }
            FixedRef casesMembersRef;
            if (const Json *pCasesMembers = objectField(jsCasesDoc, "members_ref")) {
                if (!parseResolvedRef(*pCasesMembers, casesRef, casesMembersRef)) {
                    log.reason("evaluation_cases_members_ref_invalid");
                } else if (!feedbackMembersRef.m_strPath.empty() &&
                           !sameRef(casesMembersRef, feedbackMembersRef)) {
                    log.reason("evaluation_cases_members_ref_mismatch");
                }
            } else {
                log.reason("evaluation_cases_members_ref_missing");
            }
            FixedRef casesConfigRef;
            if (const Json *pCasesConfig = objectField(jsCasesDoc, "evaluation_config_ref")) {
                if (!parseResolvedRef(*pCasesConfig, casesRef, casesConfigRef)) {
                    log.reason("evaluation_cases_config_ref_invalid");
                } else if (!feedbackConfigRef.m_strPath.empty() &&
                           !sameRef(casesConfigRef, feedbackConfigRef)) {
                    log.reason("evaluation_cases_config_ref_mismatch");
                }
            } else {
                log.reason("evaluation_cases_config_ref_missing");
            }
            const Json *pCases = arrayField(jsCasesDoc, "cases");
            if (pCases == nullptr || pCases->size() > kRecollectionEvidenceMaxCases) {
                log.reason("evaluation_cases_invalid");
            } else {
                std::set<std::string> setCaseIds;
                std::vector<CaseView> vecCases;
                std::vector<FixedRef> vecCaseEvidenceRefs;
                for (const Json &jsCase : *pCases) {
                    CaseView caseView;
                    parseCase(jsCase, evalSnapshot, casesRef, setClassificationCodes, mapper,
                              fnReadArtifact, log, vecCaseEvidenceRefs, caseView);
                    if (!setCaseIds.insert(caseView.m_strCaseId).second) {
                        log.reason("evaluation_case_id_duplicate");
                    }
                    vecCases.push_back(std::move(caseView));
                }

                // 按规范 source 聚合：any_fail_all_pass_v1。
                std::map<std::string, std::vector<CaseView>> mapSourceCases;
                std::map<std::string, std::vector<Json>> mapSourceCaseJson;
                for (const CaseView &caseView : vecCases) {
                    if (caseView.m_strSource.empty()) {
                        continue;
                    }
                    mapSourceCases[caseView.m_strSource].push_back(caseView);
                    mapSourceCaseJson[caseView.m_strSource].push_back(
                        Json{{"case_id", caseView.m_strCaseId},
                             {"episode_id", caseView.m_strEpisodeId},
                             {"source_group_id", caseView.m_strSource},
                             {"collection_batch_id", caseView.m_strBatch},
                             {"result", caseView.m_strResult},
                             {"reason", caseView.m_strReason},
                             {"failure_codes", caseView.m_vecFailureCodes},
                             {"metrics", caseView.m_jsMetrics},
                             {"locator", caseView.m_jsLocator},
                             {"evidence_refs", caseView.m_jsEvidenceRefs}});
                }

                std::map<std::pair<std::string, std::string>, GroupView> mapGroups;
                std::uint64_t u64TotalFailed = 0;
                std::uint64_t u64TotalValid = 0;
                for (const CaseView &caseView : vecCases) {
                    if (caseView.m_strTaskId.empty() || caseView.m_strSceneId.empty()) {
                        continue;
                    }
                    if (caseView.m_strSource.empty()) {
                        continue;
                    }
                    GroupView &group = mapGroups[{caseView.m_strTaskId, caseView.m_strSceneId}];
                    group.m_strTaskId = caseView.m_strTaskId;
                    group.m_strSceneId = caseView.m_strSceneId;
                    group.m_setExpectedSources.insert(caseView.m_strSource);
                    group.m_setCaseIds.insert(caseView.m_strCaseId);
                    group.m_vecCases.push_back(
                        Json{{"case_id", caseView.m_strCaseId},
                             {"episode_id", caseView.m_strEpisodeId},
                             {"source_group_id", caseView.m_strSource},
                             {"collection_batch_id", caseView.m_strBatch},
                             {"result", caseView.m_strResult},
                             {"reason", caseView.m_strReason},
                             {"failure_codes", caseView.m_vecFailureCodes},
                             {"metrics", caseView.m_jsMetrics},
                             {"locator", caseView.m_jsLocator},
                             {"evidence_refs", caseView.m_jsEvidenceRefs}});
                }
                for (const auto &[strSource, vecSourceCases] : mapSourceCases) {
                    const std::string strConclusion = sourceConclusion(vecSourceCases);
                    for (auto &[key, group] : mapGroups) {
                        if (group.m_setExpectedSources.contains(strSource)) {
                            if (strConclusion == "pass" || strConclusion == "fail") {
                                group.m_setValidSources.insert(strSource);
                                const std::string strBatch = vecSourceCases.front().m_strBatch;
                                if (!strBatch.empty()) {
                                    group.m_setValidBatches.insert(strBatch);
                                }
                            }
                            if (strConclusion == "fail") {
                                group.m_setFailedSources.insert(strSource);
                                for (const CaseView &caseView : vecSourceCases) {
                                    for (const std::string &strCode : caseView.m_vecFailureCodes) {
                                        group.m_setFailureCodes.insert(strCode);
                                    }
                                }
                            }
                        }
                    }
                }

                // 覆盖分母：固定 val 名单中的独立 source 数。
                std::set<std::string> setValSources;
                for (const std::string &strEpisodeId : setValEpisodeIds) {
                    const auto iterEpisode = evalSnapshot.m_mapEpisodes.find(strEpisodeId);
                    if (iterEpisode != evalSnapshot.m_mapEpisodes.end()) {
                        setValSources.insert(iterEpisode->second.m_strSource);
                    }
                }
                for (const auto &[key, group] : mapGroups) {
                    u64TotalFailed += group.m_setFailedSources.size();
                    u64TotalValid += group.m_setValidSources.size();
                    checkDeclaredRatio(jsEvalConfig, jsFeedback, group.m_strTaskId,
                                       group.m_strSceneId,
                                       static_cast<std::uint64_t>(group.m_setFailedSources.size()),
                                       static_cast<std::uint64_t>(group.m_setValidSources.size()),
                                       log);
                }
                (void)u64TotalFailed;
                (void)u64TotalValid;

                // 固定 val 成员必须每项有案例；非 val 成员不得进入分母。
                for (const std::string &strEpisodeId : setValEpisodeIds) {
                    bool bFound = false;
                    for (const CaseView &caseView : vecCases) {
                        if (caseView.m_strEpisodeId == strEpisodeId) {
                            bFound = true;
                            break;
                        }
                    }
                    if (!bFound) {
                        log.reason("evaluation_val_member_missing_case");
                    }
                }

                // 泄漏：protected val/test 的批次/同源组不得出现在实际训练消费或 train 划分。
                std::set<std::string> setProtectedBatches;
                std::set<std::string> setProtectedSources;
                std::set<std::string> setProtectedEpisodes;
                for (const char *szSplit : {"val", "test"}) {
                    for (const Json &jsEpisodeId : evalSnapshot.m_jsSplits.value(szSplit, Json::array())) {
                        if (!jsEpisodeId.is_string()) {
                            continue;
                        }
                        const std::string strEpisodeId = jsEpisodeId.get<std::string>();
                        setProtectedEpisodes.insert(strEpisodeId);
                        const auto iterEpisode = evalSnapshot.m_mapEpisodes.find(strEpisodeId);
                        if (iterEpisode != evalSnapshot.m_mapEpisodes.end()) {
                            setProtectedBatches.insert(iterEpisode->second.m_strBatch);
                            setProtectedSources.insert(iterEpisode->second.m_strSource);
                        }
                    }
                }
                std::set<std::string> setTrainBatches;
                std::set<std::string> setTrainSources;
                for (const SegmentView &segment : vecSegments) {
                    if (!segment.m_snapshot.m_bOk) {
                        continue;
                    }
                    for (const Json &jsEpisodeId :
                         segment.m_snapshot.m_jsSplits.value("train", Json::array())) {
                        if (!jsEpisodeId.is_string()) {
                            continue;
                        }
                        const auto iterEpisode = segment.m_snapshot.m_mapEpisodes.find(
                            jsEpisodeId.get<std::string>());
                        if (iterEpisode != segment.m_snapshot.m_mapEpisodes.end()) {
                            setTrainBatches.insert(iterEpisode->second.m_strBatch);
                            setTrainSources.insert(iterEpisode->second.m_strSource);
                        }
                    }
                    for (const ConsumedItem &item : segment.m_usage.m_vecItems) {
                        if (!item.m_bUsed) {
                            continue;
                        }
                        if (!item.m_strBatch.empty()) {
                            setTrainBatches.insert(item.m_strBatch);
                        }
                        if (!item.m_strSource.empty()) {
                            setTrainSources.insert(item.m_strSource);
                        }
                    }
                }
                for (const std::string &strBatch : setProtectedBatches) {
                    if (setTrainBatches.contains(strBatch)) {
                        log.reason("protected_batch_leak");
                        break;
                    }
                }
                for (const std::string &strSource : setProtectedSources) {
                    if (setTrainSources.contains(strSource)) {
                        log.reason("protected_source_leak");
                        break;
                    }
                }

                // 把实际消费按冻结逐集证据的权威任务×场景挂到分组；不能只用评估
                // 来源列表匹配（那会把训练消费误当验证同源并放大泄漏）。没有任务/
                // 场景映射的消费仍保留在 unassigned_consumed，不能从输出中消失。
                std::set<std::string> setConsumedEpisodesAll;
                std::set<std::string> setConsumedSourcesAll;
                Json jsUnassignedConsumed = Json::array();
                for (const SegmentView &segment : vecSegments) {
                    for (const ConsumedItem &item : segment.m_usage.m_vecItems) {
                        if (!item.m_bUsed) {
                            continue;
                        }
                        setConsumedEpisodesAll.insert(item.m_strEpisodeId);
                        setConsumedSourcesAll.insert(item.m_strSource);
                        const std::string strTaskId = mapper.task(item.m_strTaskId);
                        const std::string strSceneId = mapper.scene(item.m_strSceneId);
                        if (mapper.ambiguous(item.m_strTaskId) ||
                            mapper.ambiguous(item.m_strSceneId)) {
                            log.reason("classification_mapping_ambiguous");
                        }
                        Json jsConsumed = consumedToJson(item, "");
                        if (!strTaskId.empty() && !strSceneId.empty()) {
                            GroupView &group = mapGroups[{strTaskId, strSceneId}];
                            if (group.m_strTaskId.empty()) {
                                group.m_strTaskId = strTaskId;
                                group.m_strSceneId = strSceneId;
                            }
                            group.m_vecConsumed.push_back(jsConsumed);
                            group.m_bSamplingIssues =
                                group.m_bSamplingIssues || item.m_bSamplingIssue ||
                                !segment.m_usage.m_bCoverageComplete;
                        } else {
                            jsUnassignedConsumed.push_back(jsConsumed);
                            log.warning("consumed_source_without_task_scene_mapping");
                        }
                    }
                    // 零暴露/排除行不能因为“未 used”而从分组诊断中消失。
                    std::set<std::string> setSamplingSeen;
                    for (const ConsumedItem &item : segment.m_usage.m_vecSamplingItems) {
                        if (!setSamplingSeen.insert(item.m_strEpisodeId).second) {
                            continue;
                        }
                        const std::string strTaskId = mapper.task(item.m_strTaskId);
                        const std::string strSceneId = mapper.scene(item.m_strSceneId);
                        if (strTaskId.empty() || strSceneId.empty()) {
                            continue;
                        }
                        GroupView &group = mapGroups[{strTaskId, strSceneId}];
                        if (group.m_strTaskId.empty()) {
                            group.m_strTaskId = strTaskId;
                            group.m_strSceneId = strSceneId;
                        }
                        group.m_bSamplingIssues = true;
                        group.m_vecSamplingItems.push_back(consumedToJson(item, ""));
                    }
                }

                // 输出分组。
                Json jsGroups = Json::array();
                for (auto &[key, group] : mapGroups) {
                    std::sort(group.m_vecCases.begin(), group.m_vecCases.end(),
                              [](const Json &aCase, const Json &bCase) {
                                  return stringOf(aCase, "case_id") < stringOf(bCase, "case_id");
                              });
                    std::sort(group.m_vecConsumed.begin(), group.m_vecConsumed.end(),
                              [](const Json &aItem, const Json &bItem) {
                                  return stringOf(aItem, "episode_id") <
                                         stringOf(bItem, "episode_id");
                              });
                    std::sort(group.m_vecSamplingItems.begin(),
                              group.m_vecSamplingItems.end(),
                              [](const Json &aItem, const Json &bItem) {
                                  return stringOf(aItem, "episode_id") <
                                         stringOf(bItem, "episode_id");
                              });
                    const auto toArray = [](const std::set<std::string> &setValues) {
                        Json jsArray = Json::array();
                        for (const std::string &strValue : setValues) {
                            jsArray.push_back(strValue);
                        }
                        return jsArray;
                    };
                    jsGroups.push_back(
                        {{"task_id", group.m_strTaskId},
                         {"scene_id", group.m_strSceneId},
                         {"expected_sources", toArray(group.m_setExpectedSources)},
                         {"valid_sources", toArray(group.m_setValidSources)},
                         {"failed_sources", toArray(group.m_setFailedSources)},
                         {"valid_batches", toArray(group.m_setValidBatches)},
                         {"case_ids", toArray(group.m_setCaseIds)},
                         {"failure_codes", toArray(group.m_setFailureCodes)},
                         {"consumed", group.m_vecConsumed},
                         {"sampling_items", group.m_vecSamplingItems},
                         {"sampling_issues", group.m_bSamplingIssues},
                         {"evaluation_labeled", !group.m_setExpectedSources.empty()},
                         {"cases", group.m_vecCases}});
                }
                std::sort(jsGroups.begin(), jsGroups.end(),
                          [](const Json &aGroup, const Json &bGroup) {
                              if (stringOf(aGroup, "task_id") != stringOf(bGroup, "task_id")) {
                                  return stringOf(aGroup, "task_id") <
                                         stringOf(bGroup, "task_id");
                              }
                              return stringOf(aGroup, "scene_id") <
                                     stringOf(bGroup, "scene_id");
                          });

                // 新采覆盖 C：完整消费、精确 train 成员、正 ACTION_TARGET。
                Json jsConsumedEpisodes = Json::array();
                for (const std::string &strId : setConsumedEpisodesAll) {
                    jsConsumedEpisodes.push_back(strId);
                }
                Json jsConsumedSources = Json::array();
                for (const std::string &strId : setConsumedSourcesAll) {
                    jsConsumedSources.push_back(strId);
                }
                Json jsProtectedBatches = Json::array();
                for (const std::string &strId : setProtectedBatches) {
                    jsProtectedBatches.push_back(strId);
                }
                Json jsProtectedSources = Json::array();
                for (const std::string &strId : setProtectedSources) {
                    jsProtectedSources.push_back(strId);
                }
                Json jsProtectedEpisodes = Json::array();
                for (const std::string &strId : setProtectedEpisodes) {
                    jsProtectedEpisodes.push_back(strId);
                }

                // 所有实际读取并校验的固定引用。
                Json jsEvidenceRefs = Json::array();
                std::set<std::string> setEvidenceKeys;
                const auto addEvidence = [&jsEvidenceRefs, &setEvidenceKeys](
                                             const FixedRef &ref, const std::string &strKind) {
                    if (ref.m_strPath.empty() || ref.m_strSha256.empty()) {
                        return;
                    }
                    if (!setEvidenceKeys.insert(strKind + "/" + refKey(ref)).second) {
                        return;
                    }
                    jsEvidenceRefs.push_back(refWithKind(ref, strKind));
                };
                if (!bInlineInput && inputRead.m_bOk) {
                    addEvidence(inputRef, "recollection_input");
                }
                if (feedbackRead.m_bOk) {
                    addEvidence(feedbackRef, "evaluation_feedback");
                }
                if (casesRead.m_bOk) {
                    addEvidence(casesRef, "evaluation_cases");
                }
                if (classificationRead.m_bOk) {
                    addEvidence(classificationRef, "classification");
                }
                if (bMembersReadOk) {
                    addEvidence(feedbackMembersRef, "evaluation_members");
                }
                if (bConfigReadOk) {
                    addEvidence(feedbackConfigRef, "evaluation_config");
                }
                if (jsRegisteredArtifact.is_object() && !jsRegisteredArtifact.empty()) {
                    FixedRef registeredRef;
                    if (parseFixedRef(jsRegisteredArtifact, registeredRef) &&
                        sameRef(registeredRef, feedbackRef) && feedbackRead.m_bOk) {
                        addEvidence(registeredRef, "registered_feedback");
                    }
                }
                for (const SegmentView &segment : vecSegments) {
                    if (segment.m_bRunRead) {
                        addEvidence(segment.m_runRef, "training_run");
                    }
                    if (segment.m_bUsageRead) {
                        addEvidence(segment.m_usageRef, "training_usage");
                    }
                    if (segment.m_bWindowRead) {
                        addEvidence(segment.m_windowRef, "window_usage");
                    }
                }
                for (const FixedRef &resolved : vecCaseEvidenceRefs) {
                    addEvidence(resolved, "evaluation_case_evidence");
                }

                Json jsOut = {
                    {"complete", log.empty()},
                    {"reasons", log.m_vecReasons},
                    {"checkpoint_ref", checkpointJson(topCheckpoint)},
                    {"groups", jsGroups},
                    {"consumed_episode_ids", jsConsumedEpisodes},
                    {"consumed_source_group_ids", jsConsumedSources},
                    {"protected_batches", jsProtectedBatches},
                    {"protected_sources", jsProtectedSources},
                    {"evidence_refs", jsEvidenceRefs},
                    {"evaluation_config_ref",
                     feedbackConfigRef.m_strPath.empty() ? Json(nullptr)
                                                         : refToJson(feedbackConfigRef)},
                    {"warnings", log.m_vecWarnings},
                    {"evaluation_id", strEvaluationId},
                    {"evaluation", {{"source_kind", stringOf(jsFeedback, "source_kind")},
                                    {"dataset_role", stringOf(jsFeedback, "dataset_role")},
                                    {"snapshot_id", evalSnapshot.m_strId},
                                    {"snapshot_sha256", evalSnapshot.m_strSnapshotSha},
                                    {"splits_sha256", evalSnapshot.m_strSplitsSha},
                                    {"val_member_count", setValEpisodeIds.size()},
                                    {"val_source_count", setValSources.size()},
                                    {"case_aggregation",
                                     stringOf(jsEvalConfig, "case_aggregation")}}},
                    {"training",
                     {{"segment_count", vecSegments.size()},
                      {"consumed_source_group_count", setConsumedSourcesAll.size()},
                      {"action_target_source_group_count",
                       [&vecSegments]() {
                           std::set<std::string> setSources;
                           for (const SegmentView &segment : vecSegments) {
                               setSources.insert(segment.m_usage.m_setActionTargetSources.begin(),
                                                 segment.m_usage.m_setActionTargetSources.end());
                           }
                           return setSources.size();
                       }()}}},
                    {"protected_episode_ids", jsProtectedEpisodes},
                    {"unassigned_consumed", jsUnassignedConsumed},
                    {"input_schema_version", 1},
                    {"capability", "preview_read_only"}};
                return EngineResult(200, jsOut);
            }
        }

        // 没有可用案例时仍返回普通诊断正文，不伪造分组。
        Json jsOut = {
            {"complete", false},
            {"reasons", log.m_vecReasons},
            {"checkpoint_ref", checkpointJson(topCheckpoint)},
            {"groups", Json::array()},
            {"consumed_episode_ids", Json::array()},
            {"consumed_source_group_ids", Json::array()},
            {"protected_batches", Json::array()},
            {"protected_sources", Json::array()},
            {"evidence_refs", Json::array()},
            {"evaluation_config_ref",
             feedbackConfigRef.m_strPath.empty() ? Json(nullptr) : refToJson(feedbackConfigRef)},
            {"warnings", log.m_vecWarnings},
            {"evaluation_id", strEvaluationId},
            {"input_schema_version", 1},
            {"capability", "preview_read_only"}};
        return EngineResult(200, jsOut);
    } catch (const RecollectionError &errorThrown) {
        return errorResult(errorThrown.m_nStatus, errorThrown.m_strCode,
                           errorThrown.m_strMessage);
    } catch (const std::exception &errorThrown) {
        return errorResult(422, "invalid_recollection_input", errorThrown.what());
    }
}

}  // namespace engine
}  // namespace sp
