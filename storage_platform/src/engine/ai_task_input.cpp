/**
 * @file ai_task_input.cpp
 * @brief 本地固定输入读取器与预览索引证据复核实现。
 */

#include "engine/ai_task_input.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "common/annotation.h"
#include "common/crypto.h"
#include "common/jsonutil.h"
#include "engine/ai_project_activation.h"
#include "engine/annotationrec.h"
#include "engine/distributed_engine.h"
#include "engine/engine_internal.h"
#include "engine/keycodec.h"
#include "engine/types.h"
#include "engine/workflow.h"

namespace sp::engine::ai {

namespace {

AiTaskInputResult fail(AiTaskInputStatus eStatus, std::string strCode, std::string strMessage) {
    AiTaskInputResult result;
    result.m_eStatus = eStatus;
    result.m_strCode = std::move(strCode);
    result.m_strMessage = std::move(strMessage);
    return result;
}

bool hasControlChar(const std::string &strValue) {
    for (const unsigned char u8Char : strValue) {
        if (u8Char < 0x20U || u8Char == 0x7FU) return true;
    }
    return false;
}

bool validBoundedText(const std::string &strValue) {
    return !strValue.empty() && strValue.size() <= kAiTaskInputMaxEvidenceBytes &&
           !hasControlChar(strValue);
}

std::optional<std::uint64_t> unsignedField(const Json &jsObject, const char *szKey) {
    if (!jsObject.is_object() || !jsObject.contains(szKey)) return std::nullopt;
    const Json &jsValue = jsObject.at(szKey);
    if (jsValue.is_number_unsigned()) return jsValue.get<std::uint64_t>();
    if (jsValue.is_number_integer()) {
        const std::int64_t i64Value = jsValue.get<std::int64_t>();
        if (i64Value < 0) return std::nullopt;
        return static_cast<std::uint64_t>(i64Value);
    }
    return std::nullopt;
}

bool hasDeletionMark(const Json &jsVersion) {
    if (!jsVersion.is_object() || !jsVersion.contains("deleted_at")) return false;
    return !jsVersion.at("deleted_at").is_null();
}

bool manifestHasEntries(const VersionStore &version) {
    if (!version.m_optManifest.has_value() || !version.m_optManifest->is_object()) return false;
    const auto iterEntries = version.m_optManifest->find("entries");
    return iterEntries != version.m_optManifest->end() && iterEntries->is_array() &&
           !iterEntries->empty();
}

std::string previewIndexBlobIdFromVersion(const VersionStore &version) {
    if (!version.m_optManifest.has_value() || !version.m_optManifest->is_object()) return {};
    const auto iterEntries = version.m_optManifest->find("entries");
    if (iterEntries == version.m_optManifest->end() || !iterEntries->is_array()) return {};
    for (const Json &jsEntry : *iterEntries) {
        if (stringOrEmpty(jsEntry, "path") == "previews/index.json") {
            return stringOrEmpty(jsEntry, "blob_id");
        }
    }
    return {};
}

/**
 * @brief 读取并校验 package/<包>/version/<版本> 的 PUBLISHED/摘要/Manifest 形状。
 */
bool readPublishedVersion(MetaState &meta, const std::string &strPackageId,
                          std::uint64_t u64Version, VersionStore &version, Json &jsVersion,
                          AiTaskInputResult &result) {
    std::optional<std::string> optRaw;
    try {
        optRaw = meta.getPackageVersion(strPackageId, u64Version);
    } catch (...) {
        result = fail(AiTaskInputStatus::kUnavailable, "version_read_failed",
                      "包版本读取失败");
        return false;
    }
    if (!optRaw.has_value()) {
        result = fail(AiTaskInputStatus::kNotFound, "version_not_found", "包版本不存在");
        return false;
    }
    try {
        jsVersion = parseJsonStrict(*optRaw, "package version");
    } catch (const std::exception &) {
        result = fail(AiTaskInputStatus::kUnavailable, "version_corrupt",
                      "包版本记录不可解析");
        return false;
    }
    try {
        version = versionFromJson(*optRaw);
    } catch (const std::exception &) {
        result = fail(AiTaskInputStatus::kUnavailable, "version_corrupt",
                      "包版本记录字段不可解析");
        return false;
    }
    if (version.m_strPackageId != strPackageId || version.m_u64Version != u64Version) {
        result = fail(AiTaskInputStatus::kUnavailable, "version_identity_mismatch",
                      "包版本记录的包/版本与键不一致");
        return false;
    }
    if (version.m_strState != "PUBLISHED" || hasDeletionMark(jsVersion)) {
        result = fail(AiTaskInputStatus::kStale, "version_not_published",
                      "源版本不是已发布未删除版本");
        return false;
    }
    if (!manifestHasEntries(version) || version.m_strManifestDigest.empty()) {
        result = fail(AiTaskInputStatus::kStale, "version_manifest_missing",
                      "源版本缺少可用 Manifest");
        return false;
    }
    return true;
}

/**
 * @brief 核验正式标注提交版本的 annotation Manifest 条目与 COMMITTED Blob 摘要。
 */
bool verifyAnnotationBaseDigest(MetaState &meta, const std::string &strProjectId,
                                const Json &jsFlow, std::uint64_t u64AnnotationVersion,
                                const std::string &strAnnotationDigest,
                                AiTaskInputResult &result, std::string *pBlobId = nullptr,
                                std::string *pPath = nullptr) {
    VersionStore version;
    Json jsVersion;
    if (!readPublishedVersion(meta, stringOrEmpty(jsFlow, "package_id"), u64AnnotationVersion,
                              version, jsVersion, result)) {
        if (result.m_eStatus == AiTaskInputStatus::kStale ||
            result.m_eStatus == AiTaskInputStatus::kNotFound) {
            result.m_eStatus = AiTaskInputStatus::kStale;
            result.m_strCode = "annotation_base_stale";
            result.m_strMessage = "正式标注基准版本已不是已发布版本";
        }
        return false;
    }
    const std::string strPath = stringOrEmpty(jsFlow, "annotation_path");
    std::string strBlobId;
    std::size_t nMatches = 0;
    for (const Json &jsEntry : (*version.m_optManifest)["entries"]) {
        if (stringOrEmpty(jsEntry, "role") != kAnnotationRole) continue;
        if (!strPath.empty() && stringOrEmpty(jsEntry, "path") != strPath) continue;
        strBlobId = stringOrEmpty(jsEntry, "blob_id");
        ++nMatches;
    }
    if (nMatches != 1 || strBlobId.empty()) {
        result = fail(AiTaskInputStatus::kUnavailable, "annotation_blob_missing",
                      "正式标注版本缺少唯一 annotation 条目");
        return false;
    }
    std::optional<ObjectRecord> optObject;
    try {
        optObject = meta.getObject(strBlobId);
    } catch (...) {
        result = fail(AiTaskInputStatus::kUnavailable, "annotation_blob_read_failed",
                      "正式标注 Blob 读取失败");
        return false;
    }
    if (!optObject.has_value()) {
        result = fail(AiTaskInputStatus::kUnavailable, "annotation_blob_not_found",
                      "正式标注 Blob 不存在");
        return false;
    }
    if (optObject->m_strTenant != strProjectId) {
        result = fail(AiTaskInputStatus::kUnauthorized, "annotation_blob_cross_project",
                      "正式标注 Blob 不属于请求项目");
        return false;
    }
    if (optObject->m_eState != ObjectState::kCommitted) {
        result = fail(AiTaskInputStatus::kStale, "annotation_blob_not_committed",
                      "正式标注 Blob 未提交");
        return false;
    }
    if (optObject->m_strSha256 != strAnnotationDigest) {
        result = fail(AiTaskInputStatus::kStale, "annotation_digest_stale",
                      "正式标注摘要与提交 Blob 不一致");
        return false;
    }
    if (pBlobId != nullptr) *pBlobId = strBlobId;
    if (pPath != nullptr) *pPath = strPath;
    return true;
}

/**
 * @brief 复核工作区 READY、源 raw 指纹与预览身份/Manifest/索引 Blob 证据。
 *
 * 只用 MetaState：对象记录提供 COMMITTED 与 sha256，不读副本本地正文。
 */
bool readWorkspaceReadiness(MetaState &meta, const AiTaskInputRequest &request,
                            const VersionStore &sourceVersion,
                            const AiPreviewIndexEvidence &evidence, AiTaskInput &input,
                            AiTaskInputResult &result) {
    std::optional<std::string> optWorkspaceRaw;
    try {
        optWorkspaceRaw = meta.getGeneric(
            MetaState::cfMeta(),
            keyAnnotationWorkspace(request.m_strProjectId, request.m_strPackageId));
    } catch (...) {
        result = fail(AiTaskInputStatus::kUnavailable, "workspace_read_failed",
                      "标注工作区读取失败");
        return false;
    }
    if (!optWorkspaceRaw.has_value()) {
        result = fail(AiTaskInputStatus::kNotFound, "workspace_not_found",
                      "标注工作区不存在");
        return false;
    }
    std::optional<AnnotationWorkspaceRecord> optWorkspace;
    try {
        optWorkspace = decodeAnnotationWorkspace(*optWorkspaceRaw);
    } catch (const std::exception &) {
        optWorkspace = std::nullopt;
    }
    if (!optWorkspace.has_value()) {
        result = fail(AiTaskInputStatus::kUnavailable, "workspace_corrupt",
                      "标注工作区记录不可解析");
        return false;
    }
    if (optWorkspace->m_strProjectId != request.m_strProjectId) {
        result = fail(AiTaskInputStatus::kUnauthorized, "workspace_cross_project",
                      "标注工作区不属于请求项目");
        return false;
    }
    if (optWorkspace->m_strPackageId != request.m_strPackageId) {
        result = fail(AiTaskInputStatus::kUnavailable, "workspace_package_mismatch",
                      "标注工作区的包与请求不一致");
        return false;
    }
    if (optWorkspace->m_strPrepState != "READY") {
        result = fail(AiTaskInputStatus::kStale, "workspace_not_ready",
                      "标注工作区尚未 READY");
        return false;
    }
    if (optWorkspace->m_strRawDigest.empty()) {
        result = fail(AiTaskInputStatus::kIncomplete, "workspace_raw_digest_missing",
                      "标注工作区缺少原始映射指纹");
        return false;
    }
    const std::string strSourceRawDigest =
        rawMappingDigest((*sourceVersion.m_optManifest)["entries"]);
    if (strSourceRawDigest != optWorkspace->m_strRawDigest) {
        result = fail(AiTaskInputStatus::kStale, "workspace_raw_digest_stale",
                      "源版本原始映射与工作区冻结值不一致");
        return false;
    }
    if (optWorkspace->m_strPreviewPackageId.empty() ||
        optWorkspace->m_u64PreviewVersion == 0) {
        result = fail(AiTaskInputStatus::kIncomplete, "preview_not_ready",
                      "标注工作区缺少预览包/版本");
        return false;
    }
    if (optWorkspace->m_strPreviewPackageId != evidence.m_strPreviewPackageId ||
        optWorkspace->m_u64PreviewVersion != evidence.m_u64PreviewVersion) {
        result = fail(AiTaskInputStatus::kStale, "preview_identity_changed",
                      "工作区预览包/版本已变化");
        return false;
    }
    std::optional<std::string> optPreviewPackage;
    try {
        optPreviewPackage = meta.getPackageMeta(evidence.m_strPreviewPackageId);
    } catch (...) {
        result = fail(AiTaskInputStatus::kUnavailable, "preview_package_read_failed",
                      "预览包读取失败");
        return false;
    }
    if (!optPreviewPackage.has_value()) {
        result = fail(AiTaskInputStatus::kNotFound, "preview_package_not_found",
                      "预览包不存在");
        return false;
    }
    try {
        const PackageStore previewPackage = packageFromJson(*optPreviewPackage);
        if (previewPackage.m_strPackageId != evidence.m_strPreviewPackageId) {
            result = fail(AiTaskInputStatus::kUnavailable,
                          "preview_package_identity_mismatch", "预览包记录身份不一致");
            return false;
        }
        if (previewPackage.m_strProjectId != request.m_strProjectId) {
            result = fail(AiTaskInputStatus::kUnauthorized, "preview_package_cross_project",
                          "预览包不属于请求项目");
            return false;
        }
    } catch (const std::exception &) {
        result = fail(AiTaskInputStatus::kUnavailable, "preview_package_corrupt",
                      "预览包记录不可解析");
        return false;
    }
    VersionStore previewVersion;
    Json jsPreviewVersion;
    if (!readPublishedVersion(meta, evidence.m_strPreviewPackageId,
                              evidence.m_u64PreviewVersion, previewVersion, jsPreviewVersion,
                              result)) {
        if (result.m_eStatus == AiTaskInputStatus::kStale ||
            result.m_eStatus == AiTaskInputStatus::kNotFound) {
            result.m_eStatus = AiTaskInputStatus::kStale;
            result.m_strCode = "preview_not_ready";
            result.m_strMessage = "预览版本不是已发布未删除版本";
        }
        return false;
    }
    if (previewVersion.m_strManifestDigest != evidence.m_strPreviewManifestDigest) {
        result = fail(AiTaskInputStatus::kStale, "preview_manifest_changed",
                      "预览版本 Manifest 摘要与入口证据不一致");
        return false;
    }
    const std::string strManifestIndexBlobId =
        previewIndexBlobIdFromVersion(previewVersion);
    if (strManifestIndexBlobId.empty()) {
        result = fail(AiTaskInputStatus::kStale, "preview_index_missing",
                      "预览版本 Manifest 缺少 previews/index.json");
        return false;
    }
    if (strManifestIndexBlobId != evidence.m_strIndexBlobId) {
        result = fail(AiTaskInputStatus::kStale, "preview_index_changed",
                      "预览索引 Blob 与入口证据不一致");
        return false;
    }
    if (!optWorkspace->m_strIndexBlobId.empty() &&
        optWorkspace->m_strIndexBlobId != evidence.m_strIndexBlobId) {
        result = fail(AiTaskInputStatus::kStale, "preview_index_changed",
                      "工作区记录的预览索引 Blob 已变化");
        return false;
    }
    std::optional<ObjectRecord> optIndexObject;
    try {
        optIndexObject = meta.getObject(evidence.m_strIndexBlobId);
    } catch (...) {
        result = fail(AiTaskInputStatus::kUnavailable, "preview_index_read_failed",
                      "预览索引对象记录读取失败");
        return false;
    }
    if (!optIndexObject.has_value()) {
        result = fail(AiTaskInputStatus::kStale, "preview_index_blob_missing",
                      "预览索引对象不存在");
        return false;
    }
    if (optIndexObject->m_strTenant != request.m_strProjectId) {
        result = fail(AiTaskInputStatus::kUnauthorized, "preview_index_cross_project",
                      "预览索引对象不属于请求项目");
        return false;
    }
    if (optIndexObject->m_eState != ObjectState::kCommitted) {
        result = fail(AiTaskInputStatus::kStale, "preview_index_not_committed",
                      "预览索引对象未提交");
        return false;
    }
    if (optIndexObject->m_u64Size == 0) {
        result = fail(AiTaskInputStatus::kStale, "preview_index_empty",
                      "预览索引对象为空");
        return false;
    }
    if (optIndexObject->m_strSha256 != evidence.m_strIndexSha256) {
        result = fail(AiTaskInputStatus::kStale, "preview_index_digest_changed",
                      "预览索引对象摘要与入口证据不一致");
        return false;
    }
    input.m_strWorkspaceRawDigest = optWorkspace->m_strRawDigest;
    input.m_strPreviewPackageId = evidence.m_strPreviewPackageId;
    input.m_u64PreviewVersion = evidence.m_u64PreviewVersion;
    input.m_strPreviewManifestDigest = previewVersion.m_strManifestDigest;
    input.m_strPreviewIndexBlobId = evidence.m_strIndexBlobId;
    input.m_strPreviewIndexSha256 = evidence.m_strIndexSha256;
    return true;
}

bool readFlowRecord(MetaState &meta, const AiTaskInputRequest &request, Json &jsFlow,
                    bool &bHasFlow, AiTaskInputResult &result) {
    try {
        jsFlow = workflow::read(meta, workflow::key(request.m_strProjectId,
                                                    request.m_strPackageId,
                                                    request.m_u64EpisodeIndex));
    } catch (const std::exception &) {
        result = fail(AiTaskInputStatus::kUnavailable, "workflow_corrupt",
                      "质检流转记录不可解析");
        return false;
    }
    bHasFlow = !jsFlow.empty();
    if (!bHasFlow) return true;
    if (stringOrEmpty(jsFlow, "project_id") != request.m_strProjectId) {
        result = fail(AiTaskInputStatus::kUnauthorized, "workflow_cross_project",
                      "质检流转不属于请求项目");
        return false;
    }
    const auto optEpisodeIndex = unsignedField(jsFlow, "episode_index");
    if (stringOrEmpty(jsFlow, "package_id") != request.m_strPackageId ||
        !optEpisodeIndex.has_value() || *optEpisodeIndex != request.m_u64EpisodeIndex) {
        result = fail(AiTaskInputStatus::kUnavailable, "workflow_identity_mismatch",
                      "质检流转的包/集与请求不一致");
        return false;
    }
    return true;
}

AiTaskInputResult readAnnotationInput(MetaState &meta, const AiTaskInputRequest &request,
                                      AiTaskInput &input, Json &jsFlow, bool &bHasFlow) {
    std::optional<std::string> optLabelsRaw;
    try {
        optLabelsRaw = meta.getGeneric(MetaState::cfMeta(),
                                       keyAnnotationLabels(request.m_strProjectId));
    } catch (...) {
        return fail(AiTaskInputStatus::kUnavailable, "labels_read_failed",
                    "项目标签集读取失败");
    }
    if (!optLabelsRaw.has_value()) {
        return fail(AiTaskInputStatus::kNotFound, "labels_not_found",
                    "项目标签集不存在");
    }
    std::optional<AnnotationLabelSetRecord> optLabels;
    try {
        optLabels = decodeAnnotationLabels(*optLabelsRaw);
    } catch (const std::exception &) {
        optLabels = std::nullopt;
    }
    if (!optLabels.has_value()) {
        return fail(AiTaskInputStatus::kUnavailable, "labels_corrupt",
                    "项目标签集记录不可解析");
    }
    if (optLabels->m_strProjectId != request.m_strProjectId) {
        return fail(AiTaskInputStatus::kUnauthorized, "labels_cross_project",
                    "项目标签集不属于请求项目");
    }
    if (optLabels->m_u64Revision == 0) {
        return fail(AiTaskInputStatus::kIncomplete, "labels_revision_missing",
                    "项目标签集 revision 未建立");
    }
    input.m_u64LabelRevision = optLabels->m_u64Revision;

    std::optional<std::string> optEpisodeRaw;
    try {
        optEpisodeRaw = meta.getGeneric(
            MetaState::cfMeta(),
            keyAnnotationEpisode(request.m_strProjectId, request.m_strPackageId,
                                 request.m_u64EpisodeIndex));
    } catch (...) {
        return fail(AiTaskInputStatus::kUnavailable, "episode_read_failed",
                    "标注集记录读取失败");
    }
    std::optional<AnnotationEpisodeRecord> optEpisode;
    if (optEpisodeRaw.has_value()) {
        try {
            optEpisode = decodeAnnotationEpisode(*optEpisodeRaw);
        } catch (const std::exception &) {
            optEpisode = std::nullopt;
        }
        if (!optEpisode.has_value()) {
            return fail(AiTaskInputStatus::kUnavailable, "episode_corrupt",
                        "标注集记录不可解析");
        }
        if (optEpisode->m_strProjectId != request.m_strProjectId ||
            optEpisode->m_strPackageId != request.m_strPackageId ||
            optEpisode->m_u64EpisodeIndex != request.m_u64EpisodeIndex) {
            return fail(AiTaskInputStatus::kUnauthorized, "episode_cross_project",
                        "标注集记录不属于请求项目/包/集");
        }
    }

    const std::uint64_t u64EpisodePublished =
        optEpisode.has_value() ? optEpisode->m_u64PublishedVersion : 0;
    if (bHasFlow) {
        const auto optVersion = unsignedField(jsFlow, "annotation_version");
        if (!optVersion.has_value() || *optVersion == 0) {
            return fail(AiTaskInputStatus::kUnavailable, "annotation_base_unresolved",
                        "正式基准缺少标注版本");
        }
        if (u64EpisodePublished == 0 || u64EpisodePublished != *optVersion) {
            return fail(AiTaskInputStatus::kStale, "annotation_base_stale",
                        "正式基准与当前集发布版本不一致");
        }
        const std::string strSubmissionId = stringOrEmpty(jsFlow, "submission_id");
        const std::string strDigest = stringOrEmpty(jsFlow, "annotation_digest");
        if (!isAiStoreId(strSubmissionId) || !isAiStoreDigest(strDigest)) {
            return fail(AiTaskInputStatus::kUnavailable, "annotation_base_unresolved",
                        "正式基准的 submission/摘要不可解析");
        }
        AiTaskInputResult verifyResult;
        if (!verifyAnnotationBaseDigest(meta, request.m_strProjectId, jsFlow, *optVersion,
                                        strDigest, verifyResult)) {
            return verifyResult;
        }
        input.m_optBaseSubmissionId = strSubmissionId;
        input.m_optBaseAnnotationDigest = strDigest;
    } else if (u64EpisodePublished != 0) {
        return fail(AiTaskInputStatus::kUnavailable, "annotation_base_missing",
                    "集已发布标注但流转缺失，无法冻结真实基准");
    }
    return {AiTaskInputStatus::kOk, "", "", input};
}

AiTaskInputResult readQcInput(MetaState &meta, const AiTaskInputRequest &request,
                              AiTaskInput &input, Json &jsFlow, bool bHasFlow) {
    if (!bHasFlow) {
        return fail(AiTaskInputStatus::kNotFound, "quality_flow_not_found",
                    "当前集没有质检流转");
    }
    const std::string strState = stringOrEmpty(jsFlow, "state");
    if (strState != "AWAITING_REVIEW" && strState != "NEEDS_CONFIRMATION") {
        return fail(AiTaskInputStatus::kIncomplete, "quality_flow_unfinished",
                    "规则质检尚未完成到可审核状态");
    }
    const auto optAnnotationVersion = unsignedField(jsFlow, "annotation_version");
    if (!optAnnotationVersion.has_value() || *optAnnotationVersion == 0) {
        return fail(AiTaskInputStatus::kUnavailable, "quality_source_unresolved",
                    "质检流转缺少标注版本");
    }
    if (*optAnnotationVersion != request.m_u64SourceVersion) {
        return fail(AiTaskInputStatus::kStale, "quality_source_version_stale",
                    "规则质检依据的标注版本不是请求的固定版本");
    }
    const std::string strSubmissionId = stringOrEmpty(jsFlow, "submission_id");
    const std::string strAnnotationDigest = stringOrEmpty(jsFlow, "annotation_digest");
    if (!isAiStoreId(strSubmissionId) || !isAiStoreDigest(strAnnotationDigest)) {
        return fail(AiTaskInputStatus::kUnavailable, "quality_flow_unresolved",
                    "质检流转的 submission/标注摘要不可解析");
    }
    const auto optRound = unsignedField(jsFlow, "round");
    if (!optRound.has_value() || *optRound == 0) {
        return fail(AiTaskInputStatus::kUnavailable, "quality_round_unresolved",
                    "质检流转缺少有效轮次");
    }

    std::optional<std::string> optEpisodeRaw;
    try {
        optEpisodeRaw = meta.getGeneric(
            MetaState::cfMeta(),
            keyAnnotationEpisode(request.m_strProjectId, request.m_strPackageId,
                                 request.m_u64EpisodeIndex));
    } catch (...) {
        return fail(AiTaskInputStatus::kUnavailable, "episode_read_failed",
                    "标注集记录读取失败");
    }
    if (!optEpisodeRaw.has_value()) {
        return fail(AiTaskInputStatus::kUnavailable, "quality_episode_missing",
                    "质检流转缺少对应集记录");
    }
    std::optional<AnnotationEpisodeRecord> optEpisode;
    try {
        optEpisode = decodeAnnotationEpisode(*optEpisodeRaw);
    } catch (const std::exception &) {
        optEpisode = std::nullopt;
    }
    if (!optEpisode.has_value()) {
        return fail(AiTaskInputStatus::kUnavailable, "episode_corrupt",
                    "标注集记录不可解析");
    }
    if (optEpisode->m_strProjectId != request.m_strProjectId ||
        optEpisode->m_strPackageId != request.m_strPackageId ||
        optEpisode->m_u64EpisodeIndex != request.m_u64EpisodeIndex) {
        return fail(AiTaskInputStatus::kUnauthorized, "episode_cross_project",
                    "标注集记录不属于请求项目/包/集");
    }
    if (optEpisode->m_u64PublishedVersion != *optAnnotationVersion) {
        return fail(AiTaskInputStatus::kStale, "quality_source_version_stale",
                    "集当前发布版本已不是请求的质检依据");
    }
    AiTaskInputResult verifyResult;
    std::string strAnnotationBlobId;
    std::string strAnnotationPath;
    if (!verifyAnnotationBaseDigest(meta, request.m_strProjectId, jsFlow,
                                    *optAnnotationVersion, strAnnotationDigest,
                                    verifyResult, &strAnnotationBlobId,
                                    &strAnnotationPath)) {
        return verifyResult;
    }
    input.m_strAnnotationPath = strAnnotationPath;
    input.m_strQcAnnotationBlobId = strAnnotationBlobId;
    input.m_strQcAnnotationSha256 = strAnnotationDigest;

    const auto iterQcRef = jsFlow.find("qc_ref");
    if (iterQcRef == jsFlow.end() || !iterQcRef->is_object() || iterQcRef->empty()) {
        return fail(AiTaskInputStatus::kIncomplete, "quality_qc_ref_missing",
                    "规则质检缺少 qc_ref");
    }
    const Json &jsQcRef = *iterQcRef;
    const std::string strQcPackage = stringOrEmpty(jsQcRef, "package_id");
    const auto optQcVersion = unsignedField(jsQcRef, "version");
    const std::string strQcAnnotationDigest = stringOrEmpty(jsQcRef, "annotation_digest");
    if (strQcPackage.empty() || !optQcVersion.has_value() || *optQcVersion == 0 ||
        !isAiStoreDigest(strQcAnnotationDigest)) {
        return fail(AiTaskInputStatus::kIncomplete, "quality_qc_ref_unresolved",
                    "qc_ref 的包/版本/标注摘要不完整");
    }
    if (stringOrEmpty(jsQcRef, "source_package_id") != request.m_strPackageId ||
        unsignedField(jsQcRef, "source_version").value_or(0) != request.m_u64SourceVersion) {
        return fail(AiTaskInputStatus::kStale, "quality_qc_ref_source_stale",
                    "qc_ref 的来源包/版本不是当前固定输入");
    }
    if (strQcAnnotationDigest != strAnnotationDigest) {
        return fail(AiTaskInputStatus::kStale, "quality_qc_ref_annotation_stale",
                    "qc_ref 的标注摘要与当前提交不一致");
    }
    const std::string strReportSha = stringOrEmpty(jsQcRef, "report_sha256");
    const std::string strReportBlobId = stringOrEmpty(jsQcRef, "report_blob_id");
    if (!isAiStoreDigest(strReportSha) || strReportBlobId.empty()) {
        return fail(AiTaskInputStatus::kIncomplete, "quality_report_unresolved",
                    "qc_ref 缺少报告摘要/Blob");
    }
    Json jsVersions = Json::object();
    const auto iterVersions = jsQcRef.find("versions");
    if (iterVersions != jsQcRef.end() && iterVersions->is_object()) {
        jsVersions = *iterVersions;
    }
    const std::string strRulesVersion = stringOrEmpty(jsVersions, "qc_rule_version");
    if (strRulesVersion.empty()) {
        return fail(AiTaskInputStatus::kIncomplete, "quality_rules_version_missing",
                    "qc_ref 缺少规则版本");
    }

    std::optional<std::string> optQcPackageRaw;
    try {
        optQcPackageRaw = meta.getPackageMeta(strQcPackage);
    } catch (...) {
        return fail(AiTaskInputStatus::kUnavailable, "quality_ref_package_read_failed",
                    "规则质检包读取失败");
    }
    if (!optQcPackageRaw.has_value()) {
        return fail(AiTaskInputStatus::kNotFound, "quality_ref_package_not_found",
                    "规则质检包不存在");
    }
    try {
        const PackageStore qcPackage = packageFromJson(*optQcPackageRaw);
        if (qcPackage.m_strPackageId != strQcPackage) {
            return fail(AiTaskInputStatus::kUnavailable,
                        "quality_ref_package_identity_mismatch",
                        "规则质检包记录身份不一致");
        }
        if (qcPackage.m_strProjectId != request.m_strProjectId) {
            return fail(AiTaskInputStatus::kUnauthorized, "quality_ref_cross_project",
                        "规则质检包不属于请求项目");
        }
    } catch (const std::exception &) {
        return fail(AiTaskInputStatus::kUnavailable, "quality_ref_package_corrupt",
                    "规则质检包记录不可解析");
    }
    VersionStore qcVersion;
    Json jsQcVersion;
    if (!readPublishedVersion(meta, strQcPackage, *optQcVersion, qcVersion, jsQcVersion,
                              verifyResult)) {
        if (verifyResult.m_eStatus == AiTaskInputStatus::kStale ||
            verifyResult.m_eStatus == AiTaskInputStatus::kNotFound) {
            verifyResult.m_eStatus = AiTaskInputStatus::kStale;
            verifyResult.m_strCode = "quality_ref_not_published";
            verifyResult.m_strMessage = "规则质检结果版本不是已发布未删除版本";
        }
        return verifyResult;
    }

    std::optional<ObjectRecord> optReport;
    try {
        optReport = meta.getObject(strReportBlobId);
    } catch (...) {
        return fail(AiTaskInputStatus::kUnavailable, "quality_report_read_failed",
                    "规则质检报告 Blob 读取失败");
    }
    if (!optReport.has_value()) {
        return fail(AiTaskInputStatus::kUnavailable, "quality_report_not_found",
                    "规则质检报告 Blob 不存在");
    }
    if (optReport->m_strTenant != request.m_strProjectId) {
        return fail(AiTaskInputStatus::kUnauthorized, "quality_report_cross_project",
                    "规则质检报告 Blob 不属于请求项目");
    }
    if (optReport->m_eState != ObjectState::kCommitted) {
        return fail(AiTaskInputStatus::kStale, "quality_report_not_committed",
                    "规则质检报告 Blob 未提交");
    }
    if (optReport->m_strSha256 != strReportSha) {
        return fail(AiTaskInputStatus::kStale, "quality_report_stale",
                    "规则质检报告摘要与 qc_ref 不一致");
    }

    input.m_strSubmissionId = strSubmissionId;
    input.m_strAnnotationDigest = strAnnotationDigest;
    input.m_u64Round = *optRound;
    input.m_qcRef = AiQcRef{strQcPackage, *optQcVersion, qcVersion.m_strManifestDigest,
                            strQcAnnotationDigest, strRulesVersion};
    input.m_strQcReportSha256 = strReportSha;
    return {AiTaskInputStatus::kOk, "", "", input};
}

}  // namespace

AiTaskInputResult verifyAiQcAnnotationRef(MetaState &meta, const std::string &strProjectId,
                                          const AiSourceRef &source,
                                          const std::string &strAnnotationPath,
                                          const std::string &strBlobId,
                                          const std::string &strSha256) {
    if (strProjectId.empty() || !validBoundedText(source.m_strPackageId) ||
        source.m_u64Version == 0 || !isAiStoreDigest(source.m_strManifestDigest) ||
        strAnnotationPath.empty() || strAnnotationPath.size() > 1024 ||
        !isAiStoreId(strBlobId) || !isAiStoreDigest(strSha256)) {
        return fail(AiTaskInputStatus::kInvalidRequest, "qc_annotation_shape",
                    "QC 标注工件引用形状非法");
    }
    std::optional<VersionStore> optVersion;
    try {
        const auto optRaw =
            meta.getPackageVersion(source.m_strPackageId, source.m_u64Version);
        if (!optRaw.has_value()) {
            return fail(AiTaskInputStatus::kStale, "qc_annotation_version_missing",
                        "QC 标注工件源版本不存在");
        }
        optVersion = versionFromJson(*optRaw);
    } catch (const std::exception &) {
        return fail(AiTaskInputStatus::kUnavailable, "qc_annotation_version_corrupt",
                    "QC 标注工件源版本不可解析");
    }
    if (optVersion->m_strPackageId != source.m_strPackageId ||
        optVersion->m_u64Version != source.m_u64Version ||
        optVersion->m_strState != "PUBLISHED" ||
        optVersion->m_strDeletedAt.has_value() ||
        optVersion->m_strManifestDigest != source.m_strManifestDigest ||
        !optVersion->m_optManifest.has_value()) {
        return fail(AiTaskInputStatus::kStale, "qc_annotation_version_stale",
                    "QC 标注工件源版本已变化");
    }
    const auto iterEntries = optVersion->m_optManifest->find("entries");
    if (iterEntries == optVersion->m_optManifest->end() || !iterEntries->is_array()) {
        return fail(AiTaskInputStatus::kUnavailable, "qc_annotation_manifest_corrupt",
                    "QC 标注工件 Manifest 缺少 entries");
    }
    std::string strFoundBlobId;
    std::size_t nMatches = 0;
    for (const Json &jsEntry : *iterEntries) {
        if (stringOrEmpty(jsEntry, "role") != kAnnotationRole) continue;
        if (stringOrEmpty(jsEntry, "path") != strAnnotationPath) continue;
        strFoundBlobId = stringOrEmpty(jsEntry, "blob_id");
        ++nMatches;
    }
    if (nMatches != 1 || strFoundBlobId != strBlobId) {
        return fail(AiTaskInputStatus::kStale, "qc_annotation_entry_stale",
                    "QC 标注 Manifest 条目已变化");
    }
    std::optional<ObjectRecord> optObject;
    try {
        optObject = meta.getObject(strBlobId);
    } catch (const std::exception &) {
        return fail(AiTaskInputStatus::kUnavailable, "qc_annotation_blob_read_failed",
                    "QC 标注 Blob 记录读取失败");
    }
    if (!optObject.has_value()) {
        return fail(AiTaskInputStatus::kStale, "qc_annotation_blob_missing",
                    "QC 标注 Blob 不存在");
    }
    if (optObject->m_strTenant != strProjectId) {
        return fail(AiTaskInputStatus::kUnauthorized, "qc_annotation_blob_cross_project",
                    "QC 标注 Blob 不属于请求项目");
    }
    if (optObject->m_eState != ObjectState::kCommitted) {
        return fail(AiTaskInputStatus::kStale, "qc_annotation_blob_not_committed",
                    "QC 标注 Blob 未提交");
    }
    if (optObject->m_strSha256 != strSha256) {
        return fail(AiTaskInputStatus::kStale, "qc_annotation_blob_stale",
                    "QC 标注 Blob 摘要已变化");
    }
    return {AiTaskInputStatus::kOk, "", "", AiTaskInput{}};
}

AiTaskInputResult readAiQcSegmentsForWindow(MetaState &meta, const AiTaskInput &input,
                                            std::uint64_t u64StartUs,
                                            std::uint64_t u64EndUs,
                                            const AiTaskInputBlobReader &fnReadBlob,
                                            std::vector<AiQcSegment> &vSegments,
                                            bool bRequireAllEvents,
                                            bool bQcSyncEpisode) {
    vSegments.clear();
    if (input.m_eKind != AiTaskKind::kQcAdvisory || u64StartUs >= u64EndUs ||
        input.m_strQcAnnotationBlobId.empty() ||
        input.m_strQcAnnotationSha256.empty() || !fnReadBlob) {
        return fail(AiTaskInputStatus::kInvalidRequest, "qc_segment_request_invalid",
                    "QC segment 提取请求非法");
    }
    const AiTaskInputResult verified =
        verifyAiQcAnnotationRef(meta, input.m_strProjectId, input.m_source,
                                input.m_strAnnotationPath, input.m_strQcAnnotationBlobId,
                                input.m_strQcAnnotationSha256);
    if (verified.m_eStatus != AiTaskInputStatus::kOk) return verified;

    std::string strBytes;
    bool bTooLarge = false;
    if (!fnReadBlob(input.m_strQcAnnotationBlobId, strBytes, 16ULL << 20, &bTooLarge)) {
        if (bTooLarge) {
            return fail(AiTaskInputStatus::kStale, "qc_annotation_too_large",
                        "QC 标注 Blob 超过读取上限");
        }
        return fail(AiTaskInputStatus::kTransient, "qc_annotation_read_failed",
                    "QC 标注 Blob 正文暂时不可读");
    }
    if (sha256Hex(strBytes) != input.m_strQcAnnotationSha256) {
        return fail(AiTaskInputStatus::kTransient, "qc_annotation_local_digest_mismatch",
                    "本节点读取的 QC 标注正文与冻结摘要不一致");
    }
    AnnotationJsonlDoc doc;
    try {
        doc = parseAnnotationJsonl(strBytes);
    } catch (const std::exception &) {
        return fail(AiTaskInputStatus::kUnavailable, "qc_annotation_corrupt",
                    "QC 标注 JSONL 损坏");
    }
    std::set<std::string> setIds;
    for (const Json &jsEvent : doc.m_jsEvents) {
        if (!jsEvent.is_object()) {
            return fail(AiTaskInputStatus::kUnavailable, "qc_annotation_event_corrupt",
                        "QC 标注事件不是对象");
        }
        const std::string strRecord = stringOrEmpty(jsEvent, "record");
        if (!strRecord.empty() && strRecord != kAnnotationRecordEvent) {
            return fail(AiTaskInputStatus::kUnavailable, "qc_annotation_event_corrupt",
                        "QC 标注事件 record 非法");
        }
        const std::string strEventId = stringOrEmpty(jsEvent, "event_id");
        const std::string strKind = stringOrEmpty(jsEvent, "kind");
        const std::string strLabelId = stringOrEmpty(jsEvent, "label_id");
        const std::string strLabelName = stringOrEmpty(jsEvent, "label_name");
        const auto optStart = unsignedField(jsEvent, "start_us");
        const auto optEnd = unsignedField(jsEvent, "end_us");
        const auto optEpisode = unsignedField(jsEvent, "episode_index");
        if (!isAiStoreId(strEventId) || (strKind != "interval" && strKind != "point") ||
            !isAiStoreId(strLabelId) || strLabelName.empty() || !optStart.has_value() ||
            !optEnd.has_value() ||
            (optEpisode.has_value() && *optEpisode != input.m_u64EpisodeIndex) ||
            *optStart > *optEnd ||
            (strKind == "point" && *optStart != *optEnd) ||
            (strKind == "interval" && *optStart == *optEnd)) {
            return fail(AiTaskInputStatus::kIncomplete, "qc_annotation_event_unmapped",
                        "QC 标注事件字段/标签/episode 非法");
        }
        const bool bIntersects = *optEnd > u64StartUs && *optStart < u64EndUs;
        if (bRequireAllEvents) {
            if (bQcSyncEpisode) {
                // 同步整集：窗口 0..集时长，全部冻结段必须完整覆盖；point 在 0 点计入，
                // 落在排他端点 == end 的零点不属于本集。
                if (strKind == "interval") {
                    if (*optStart < u64StartUs || *optEnd > u64EndUs) {
                        return fail(AiTaskInputStatus::kIncomplete,
                                    "qc_annotation_event_outside_window",
                                    "同步整集窗口外标注事件");
                    }
                } else if (*optStart < u64StartUs) {
                    return fail(AiTaskInputStatus::kIncomplete,
                                "qc_annotation_event_outside_window",
                                "同步整集窗口外零点");
                } else if (*optStart == u64EndUs) {
                    continue;
                } else if (*optStart > u64EndUs) {
                    return fail(AiTaskInputStatus::kIncomplete,
                                "qc_annotation_event_outside_window",
                                "同步整集零点超出集时长");
                }
            } else if (*optStart < u64StartUs || *optEnd > u64EndUs ||
                       !bIntersects || (strKind == "point" && *optStart == u64EndUs)) {
                // 整段 QC 必须完整覆盖每个事件；窗口外事件/零点落在排他端点都显式拒绝，
                // 不能静默丢弃后声称“整段已质检”。
                return fail(AiTaskInputStatus::kIncomplete,
                            "qc_annotation_event_outside_window",
                            "QC 整段窗口外/不可表示边界事件");
            }
        } else {
            if (!bIntersects) continue;
            if (*optStart < u64StartUs || *optEnd > u64EndUs) {
                return fail(AiTaskInputStatus::kIncomplete, "qc_annotation_event_crossing",
                            "QC 窗口边界切割标注事件，不能静默忽略");
            }
        }
        if (!setIds.insert(strEventId).second) {
            return fail(AiTaskInputStatus::kIncomplete, "qc_annotation_event_duplicate",
                        "QC 标注事件重复");
        }
        if (vSegments.size() >= kAiTaskStoreMaxQcSegments) {
            return fail(AiTaskInputStatus::kIncomplete, "qc_annotation_segment_capacity",
                        "QC 窗口内标注事件超过上限");
        }
        vSegments.push_back(AiQcSegment{strEventId, *optStart, *optEnd});
    }
    if (vSegments.empty()) {
        return fail(AiTaskInputStatus::kIncomplete, "qc_annotation_window_empty",
                    "QC 窗口内没有被完整覆盖的标注事件");
    }
    std::sort(vSegments.begin(), vSegments.end(),
              [](const AiQcSegment &left, const AiQcSegment &right) {
                  if (left.m_u64StartUs != right.m_u64StartUs) {
                      return left.m_u64StartUs < right.m_u64StartUs;
                  }
                  if (left.m_u64EndUs != right.m_u64EndUs) {
                      return left.m_u64EndUs < right.m_u64EndUs;
                  }
                  return left.m_strEventId < right.m_strEventId;
              });
    return {AiTaskInputStatus::kOk, "", "", input};
}

namespace {

bool descriptorSafeRelativePath(const std::string &strValue, std::size_t nMaxBytes) {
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

bool descriptorCameraKey(const std::string &strValue) {
    if (strValue.empty() || strValue.size() > 64) return false;
    for (unsigned char byValue : strValue) {
        if (byValue < 0x21 || byValue > 0x7E) return false;
        if (byValue == '/' || byValue == '\\' || byValue == ':' || byValue == '?' ||
            byValue == '#') {
            return false;
        }
    }
    return strValue.find("..") == std::string::npos;
}

// 解析冻结预览索引正文：只用 pinned 字节，不回退当前/最新工作区。
AiPreviewIndexParseResult parsePreviewIndexForDescriptor(
    const std::string &strIndexBytes, const std::string &strProjectId,
    const std::string &strPackageId, const std::string &strWorkspaceRawDigest,
    std::uint64_t u64EpisodeIndex) {
    (void)strProjectId;
    AiPreviewIndexParseResult result;
    Json jsIndex;
    try {
        jsIndex = parseJsonStrict(strIndexBytes, "previews/index.json");
    } catch (const std::exception &) {
        result.m_eStatus = AiTaskInputStatus::kUnavailable;
        result.m_strCode = "preview_index_corrupt";
        result.m_strMessage = "预览索引不是合法 JSON";
        return result;
    }
    if (!jsIndex.is_object()) {
        result.m_eStatus = AiTaskInputStatus::kUnavailable;
        result.m_strCode = "preview_index_corrupt";
        result.m_strMessage = "预览索引必须是对象";
        return result;
    }
    const auto optSchema = unsignedField(jsIndex, "schema_version");
    if (!optSchema.has_value() || *optSchema != 1) {
        result.m_eStatus = AiTaskInputStatus::kStale;
        result.m_strCode = "preview_index_schema_unsupported";
        result.m_strMessage = "预览索引版本不受支持";
        return result;
    }
    const auto iterSource = jsIndex.find("source");
    if (iterSource == jsIndex.end() || !iterSource->is_object()) {
        result.m_eStatus = AiTaskInputStatus::kStale;
        result.m_strCode = "preview_index_source_missing";
        result.m_strMessage = "预览索引缺少 source";
        return result;
    }
    const Json &jsSource = *iterSource;
    const auto optSourceVersion = unsignedField(jsSource, "version");
    if (stringOrEmpty(jsSource, "package_id") != strPackageId ||
        !optSourceVersion.has_value() || *optSourceVersion == 0) {
        result.m_eStatus = AiTaskInputStatus::kStale;
        result.m_strCode = "preview_index_source_stale";
        result.m_strMessage = "预览索引的来源包/版本与任务不一致";
        return result;
    }
    if (stringOrEmpty(jsSource, "raw_digest") != strWorkspaceRawDigest) {
        result.m_eStatus = AiTaskInputStatus::kStale;
        result.m_strCode = "preview_index_raw_digest_stale";
        result.m_strMessage = "预览索引的原始映射指纹与任务不一致";
        return result;
    }
    const auto iterEpisodes = jsIndex.find("episodes");
    if (iterEpisodes == jsIndex.end() || !iterEpisodes->is_array()) {
        result.m_eStatus = AiTaskInputStatus::kStale;
        result.m_strCode = "preview_index_episodes_missing";
        result.m_strMessage = "预览索引缺少 episodes";
        return result;
    }
    const Json *pjsEpisode = nullptr;
    std::size_t nMatches = 0;
    for (const Json &jsEpisode : *iterEpisodes) {
        if (!jsEpisode.is_object()) continue;
        if (unsignedField(jsEpisode, "episode_index").value_or(~std::uint64_t{0}) !=
            u64EpisodeIndex) {
            continue;
        }
        pjsEpisode = &jsEpisode;
        ++nMatches;
    }
    if (nMatches != 1) {
        result.m_eStatus = AiTaskInputStatus::kStale;
        result.m_strCode = "episode_not_unique_in_preview";
        result.m_strMessage = "目标集在预览索引中不唯一";
        return result;
    }
    const auto optDuration = unsignedField(*pjsEpisode, "duration_us");
    if (!optDuration.has_value() || *optDuration == 0 ||
        *optDuration > kAiTaskStoreMaxEpisodeDurationUs) {
        result.m_eStatus = AiTaskInputStatus::kStale;
        result.m_strCode = "episode_duration_invalid";
        result.m_strMessage = "预览索引的集时长无效";
        return result;
    }
    const auto iterCameras = pjsEpisode->find("cameras");
    if (iterCameras != pjsEpisode->end()) {
        if (!iterCameras->is_object()) {
            result.m_eStatus = AiTaskInputStatus::kStale;
            result.m_strCode = "preview_index_cameras_invalid";
            result.m_strMessage = "预览索引 cameras 必须是对象";
            return result;
        }
        for (const auto &item : iterCameras->items()) {
            if (!descriptorCameraKey(item.key()) || !item.value().is_string() ||
                !descriptorSafeRelativePath(item.value().get<std::string>(), 512)) {
                result.m_eStatus = AiTaskInputStatus::kStale;
                result.m_strCode = "preview_index_cameras_invalid";
                result.m_strMessage = "预览索引相机键/路径非法";
                return result;
            }
            result.m_vCameraPaths.emplace_back(item.key(), item.value().get<std::string>());
        }
        std::sort(result.m_vCameraPaths.begin(), result.m_vCameraPaths.end());
    }
    result.m_eStatus = AiTaskInputStatus::kOk;
    result.m_u64EpisodeDurationUs = *optDuration;
    result.m_u64SourceVersion = *optSourceVersion;
    return result;
}

// 从冻结标注 JSONL 提取窗口内完整 segment，并保留 kind/label/attrs 语义。
AiTaskInputResult extractFrozenQcSegments(const AiTaskInput &input, std::uint64_t u64StartUs,
                                          std::uint64_t u64EndUs,
                                          const std::string &strBytes,
                                          std::vector<AiFrozenQcSegment> &vSegments,
                                          bool bRequireAllEvents,
                                          bool bQcSyncEpisode) {
    vSegments.clear();
    if (sha256Hex(strBytes) != input.m_strQcAnnotationSha256) {
        return fail(AiTaskInputStatus::kTransient, "qc_annotation_local_digest_mismatch",
                    "本节点读取的 QC 标注正文与冻结摘要不一致");
    }
    AnnotationJsonlDoc doc;
    try {
        doc = parseAnnotationJsonl(strBytes);
    } catch (const std::exception &) {
        return fail(AiTaskInputStatus::kUnavailable, "qc_annotation_corrupt",
                    "QC 标注 JSONL 损坏");
    }
    std::set<std::string> setIds;
    for (const Json &jsEvent : doc.m_jsEvents) {
        if (!jsEvent.is_object()) {
            return fail(AiTaskInputStatus::kUnavailable, "qc_annotation_event_corrupt",
                        "QC 标注事件不是对象");
        }
        const std::string strRecord = stringOrEmpty(jsEvent, "record");
        if (!strRecord.empty() && strRecord != kAnnotationRecordEvent) {
            return fail(AiTaskInputStatus::kUnavailable, "qc_annotation_event_corrupt",
                        "QC 标注事件 record 非法");
        }
        const std::string strEventId = stringOrEmpty(jsEvent, "event_id");
        const std::string strKind = stringOrEmpty(jsEvent, "kind");
        const std::string strLabelId = stringOrEmpty(jsEvent, "label_id");
        const std::string strLabelName = stringOrEmpty(jsEvent, "label_name");
        const auto optStart = unsignedField(jsEvent, "start_us");
        const auto optEnd = unsignedField(jsEvent, "end_us");
        const auto optEpisode = unsignedField(jsEvent, "episode_index");
        if (!isAiStoreId(strEventId) || (strKind != "interval" && strKind != "point") ||
            !isAiStoreId(strLabelId) || strLabelName.empty() || !optStart.has_value() ||
            !optEnd.has_value() ||
            (optEpisode.has_value() && *optEpisode != input.m_u64EpisodeIndex) ||
            *optStart > *optEnd ||
            (strKind == "point" && *optStart != *optEnd) ||
            (strKind == "interval" && *optStart == *optEnd)) {
            return fail(AiTaskInputStatus::kIncomplete, "qc_annotation_event_unmapped",
                        "QC 标注事件字段/标签/episode 非法");
        }
        const bool bIntersects = *optEnd > u64StartUs && *optStart < u64EndUs;
        if (bRequireAllEvents) {
            if (bQcSyncEpisode) {
                if (strKind == "interval") {
                    if (*optStart < u64StartUs || *optEnd > u64EndUs) {
                        return fail(AiTaskInputStatus::kIncomplete,
                                    "qc_annotation_event_outside_window",
                                    "同步整集窗口外标注事件");
                    }
                } else if (*optStart < u64StartUs) {
                    return fail(AiTaskInputStatus::kIncomplete,
                                "qc_annotation_event_outside_window",
                                "同步整集窗口外零点");
                } else if (*optStart == u64EndUs) {
                    continue;
                } else if (*optStart > u64EndUs) {
                    return fail(AiTaskInputStatus::kIncomplete,
                                "qc_annotation_event_outside_window",
                                "同步整集零点超出集时长");
                }
            } else if (*optStart < u64StartUs || *optEnd > u64EndUs ||
                       !bIntersects || (strKind == "point" && *optStart == u64EndUs)) {
                return fail(AiTaskInputStatus::kIncomplete,
                            "qc_annotation_event_outside_window",
                            "QC 整段窗口外/不可表示边界事件");
            }
        } else {
            if (!bIntersects) continue;
            if (*optStart < u64StartUs || *optEnd > u64EndUs) {
                return fail(AiTaskInputStatus::kIncomplete, "qc_annotation_event_crossing",
                            "QC 窗口边界切割标注事件，不能静默忽略");
            }
        }
        if (!setIds.insert(strEventId).second) {
            return fail(AiTaskInputStatus::kIncomplete, "qc_annotation_event_duplicate",
                        "QC 标注事件重复");
        }
        if (vSegments.size() >= kAiTaskStoreMaxQcSegments) {
            return fail(AiTaskInputStatus::kIncomplete, "qc_annotation_segment_capacity",
                        "QC 窗口内标注事件超过上限");
        }
        AiFrozenQcSegment segment;
        segment.m_strEventId = strEventId;
        segment.m_strKind = strKind;
        segment.m_strLabelId = strLabelId;
        segment.m_strLabelName = strLabelName;
        segment.m_u64StartUs = *optStart;
        segment.m_u64EndUs = *optEnd;
        const auto iterAttrs = jsEvent.find("attrs");
        if (iterAttrs != jsEvent.end() && !iterAttrs->is_null()) {
            if (!iterAttrs->is_object()) {
                return fail(AiTaskInputStatus::kIncomplete, "qc_annotation_attrs_invalid",
                            "QC 标注事件 attrs 必须是对象");
            }
            std::string strArm;
            std::string strObjectId;
            if (iterAttrs->contains("arm") && !iterAttrs->at("arm").is_null()) {
                if (!iterAttrs->at("arm").is_string()) {
                    return fail(AiTaskInputStatus::kIncomplete,
                                "qc_annotation_attrs_invalid", "attrs.arm 类型非法");
                }
                strArm = iterAttrs->at("arm").get<std::string>();
            }
            if (iterAttrs->contains("object_id") && !iterAttrs->at("object_id").is_null()) {
                if (!iterAttrs->at("object_id").is_string()) {
                    return fail(AiTaskInputStatus::kIncomplete,
                                "qc_annotation_attrs_invalid", "attrs.object_id 类型非法");
                }
                strObjectId = iterAttrs->at("object_id").get<std::string>();
            }
            if (!strArm.empty()) segment.m_optArm = strArm;
            if (!strObjectId.empty()) segment.m_optObjectId = strObjectId;
        }
        vSegments.push_back(std::move(segment));
    }
    if (vSegments.empty()) {
        return fail(AiTaskInputStatus::kIncomplete, "qc_annotation_window_empty",
                    "QC 窗口内没有被完整覆盖的标注事件");
    }
    std::sort(vSegments.begin(), vSegments.end(),
              [](const AiFrozenQcSegment &left, const AiFrozenQcSegment &right) {
                  if (left.m_u64StartUs != right.m_u64StartUs) {
                      return left.m_u64StartUs < right.m_u64StartUs;
                  }
                  if (left.m_u64EndUs != right.m_u64EndUs) {
                      return left.m_u64EndUs < right.m_u64EndUs;
                  }
                  return left.m_strEventId < right.m_strEventId;
              });
    return {AiTaskInputStatus::kOk, "", "", input};
}

}  // namespace

AiTaskInputResult buildAiFrozenExecutionDescriptor(
    MetaState &meta, const AiFrozenDescriptorRequest &request,
    const AiTaskInputBlobReader &fnReadBlob,
    AiFrozenExecutionDescriptor &descriptor) {
    if (!fnReadBlob || request.m_strTaskId.empty() || request.m_strWindowId.empty() ||
        request.m_strProtocol.empty() || request.m_strOutputMode.empty() ||
        request.m_strBaseUrl.empty() || request.m_strModel.empty() ||
        request.m_strExpectedResponseModel.empty() || request.m_u64MaxOutputTokens == 0 ||
        request.m_strChatTokenField.empty()) {
        return fail(AiTaskInputStatus::kInvalidRequest, "descriptor_request_invalid",
                    "冻结描述符请求字段不完整");
    }
    const bool bSyncCameras =
        request.m_bQcSyncEpisode || !request.m_vCameraKeys.empty();
    std::vector<std::string> vCameraKeys;
    if (bSyncCameras) {
        if (request.m_vCameraKeys.size() != kAiFrozenSyncCameraCount ||
            !request.m_strCameraKey.empty()) {
            return fail(AiTaskInputStatus::kInvalidRequest,
                        "descriptor_cameras_invalid",
                        "同步整集描述符必须恰好三路相机且不得混用单相机");
        }
        vCameraKeys = request.m_vCameraKeys;
    } else {
        if (request.m_strCameraKey.empty()) {
            return fail(AiTaskInputStatus::kInvalidRequest, "descriptor_request_invalid",
                        "冻结描述符缺少相机");
        }
        vCameraKeys.push_back(request.m_strCameraKey);
    }
    if (request.m_u64StartUs >= request.m_u64EndUs ||
        request.m_u64EndUs - request.m_u64StartUs > kAiTaskStoreMaxWindowDurationUs) {
        return fail(AiTaskInputStatus::kInvalidRequest, "descriptor_window_invalid",
                    "窗口必须非空且不超过 60 秒");
    }
    // 1) MetaState-only 复核固定输入（源/预览/标签 revision/QC 工件引用）。
    const AiTaskInputResult inputResult = readAiTaskInputWithPreviewEvidence(
        meta, request.m_input, request.m_evidence);
    if (inputResult.m_eStatus != AiTaskInputStatus::kOk) return inputResult;
    const AiTaskInput &input = inputResult.m_input;
    if (request.m_u64EndUs > input.m_u64EpisodeDurationUs) {
        return fail(AiTaskInputStatus::kInvalidRequest, "descriptor_window_beyond_episode",
                    "窗口超出冻结集时长");
    }
    if (bSyncCameras) {
        if (input.m_eKind != AiTaskKind::kQcAdvisory) {
            return fail(AiTaskInputStatus::kInvalidRequest,
                        "descriptor_sync_not_qc", "同步整集相机只用于 QC 任务");
        }
        if (request.m_u64StartUs != 0 ||
            request.m_u64EndUs != input.m_u64EpisodeDurationUs) {
            return fail(AiTaskInputStatus::kInvalidRequest,
                        "descriptor_sync_window_not_episode",
                        "同步整集必须覆盖 0..冻结集时长");
        }
        if (input.m_u64EpisodeDurationUs >
            kAiProjectActivationQcEpisodeMaxWindowUs) {
            return fail(AiTaskInputStatus::kInvalidRequest,
                        "descriptor_sync_window_exceeds",
                        "同步整集时长超过 20 秒批准上限");
        }
    }
    if (request.m_evidence.m_strIndexBlobId != input.m_strPreviewIndexBlobId ||
        request.m_evidence.m_strIndexSha256 != input.m_strPreviewIndexSha256) {
        return fail(AiTaskInputStatus::kStale, "descriptor_index_evidence_changed",
                    "预览索引证据与冻结输入不一致");
    }

    // 2) 读取 pinned 预览索引正文（入口侧；apply 不调用），再次核对摘要后解析。
    std::string strIndexBytes;
    bool bTooLarge = false;
    if (!fnReadBlob(input.m_strPreviewIndexBlobId, strIndexBytes, 8ULL << 20, &bTooLarge)) {
        if (bTooLarge) {
            return fail(AiTaskInputStatus::kStale, "preview_index_too_large",
                        "预览索引超过读取上限");
        }
        return fail(AiTaskInputStatus::kTransient, "preview_index_read_failed",
                    "预览索引正文暂时不可读");
    }
    if (sha256Hex(strIndexBytes) != input.m_strPreviewIndexSha256) {
        return fail(AiTaskInputStatus::kTransient, "preview_index_local_digest_mismatch",
                    "本节点读取的预览索引与冻结摘要不一致");
    }
    const AiPreviewIndexParseResult index = parsePreviewIndexForDescriptor(
        strIndexBytes, input.m_strProjectId, input.m_source.m_strPackageId,
        input.m_strWorkspaceRawDigest, input.m_u64EpisodeIndex);
    if (index.m_eStatus != AiTaskInputStatus::kOk) {
        return {index.m_eStatus, index.m_strCode, index.m_strMessage, AiTaskInput{}};
    }
    if (index.m_u64EpisodeDurationUs != input.m_u64EpisodeDurationUs) {
        return fail(AiTaskInputStatus::kStale, "descriptor_duration_changed",
                    "预览索引集时长与冻结输入不一致");
    }

    // 3) 相机组：目标集 cameras → 冻结预览版本 Manifest 的精确路径 → Blob 身份。
    std::vector<std::string> vCameraPaths;
    vCameraPaths.reserve(vCameraKeys.size());
    for (const std::string &strCameraKey : vCameraKeys) {
        if (!descriptorCameraKey(strCameraKey)) {
            return fail(AiTaskInputStatus::kInvalidRequest, "descriptor_camera_invalid",
                        "相机键形状非法");
        }
        const auto iterPath = std::find_if(
            index.m_vCameraPaths.begin(), index.m_vCameraPaths.end(),
            [&strCameraKey](const auto &item) { return item.first == strCameraKey; });
        if (iterPath == index.m_vCameraPaths.end() || iterPath->second.empty()) {
            return fail(AiTaskInputStatus::kInvalidRequest,
                        "descriptor_camera_not_in_preview",
                        "所选相机不在冻结预览索引中");
        }
        vCameraPaths.push_back(iterPath->second);
    }
    VersionStore previewVersion;
    Json jsPreviewVersion;
    AiTaskInputResult previewRead;
    if (!readPublishedVersion(meta, input.m_strPreviewPackageId, input.m_u64PreviewVersion,
                              previewVersion, jsPreviewVersion, previewRead)) {
        return previewRead;
    }
    if (previewVersion.m_strManifestDigest != input.m_strPreviewManifestDigest) {
        return fail(AiTaskInputStatus::kStale, "descriptor_preview_manifest_changed",
                    "预览版本 Manifest 摘要与冻结值不一致");
    }
    if (!previewVersion.m_optManifest.has_value() ||
        !previewVersion.m_optManifest->is_object()) {
        return fail(AiTaskInputStatus::kStale, "descriptor_preview_manifest_missing",
                    "预览版本缺少 Manifest");
    }
    const auto iterEntries = previewVersion.m_optManifest->find("entries");
    if (iterEntries == previewVersion.m_optManifest->end() || !iterEntries->is_array()) {
        return fail(AiTaskInputStatus::kStale, "descriptor_preview_manifest_missing",
                    "预览版本 Manifest 缺少 entries");
    }
    std::vector<AiFrozenCameraRef> vCameraRefs;
    std::set<std::string> setCameraKeys;
    std::set<std::string> setCameraPaths;
    std::set<std::string> setCameraBlobIds;
    for (std::size_t nIndex = 0; nIndex < vCameraKeys.size(); ++nIndex) {
        if (!setCameraKeys.insert(vCameraKeys[nIndex]).second) {
            return fail(AiTaskInputStatus::kInvalidRequest, "descriptor_cameras_duplicate",
                        "同步整集相机键重复");
        }
        if (!setCameraPaths.insert(vCameraPaths[nIndex]).second) {
            return fail(AiTaskInputStatus::kInvalidRequest,
                        "descriptor_cameras_path_aliased",
                        "同步整集多个相机键指向同一预览路径");
        }
        std::string strCameraBlobId;
        for (const Json &jsEntry : *iterEntries) {
            if (!jsEntry.is_object()) continue;
            if (stringOrEmpty(jsEntry, "path") != vCameraPaths[nIndex]) continue;
            strCameraBlobId = stringOrEmpty(jsEntry, "blob_id");
            break;
        }
        if (!isAiStoreId(strCameraBlobId)) {
            return fail(AiTaskInputStatus::kStale, "descriptor_camera_blob_missing",
                        "所选相机在冻结预览 Manifest 中没有 Blob");
        }
        if (strCameraBlobId == input.m_strPreviewIndexBlobId ||
            !setCameraBlobIds.insert(strCameraBlobId).second) {
            return fail(AiTaskInputStatus::kInvalidRequest,
                        "descriptor_cameras_blob_aliased",
                        "同步整集相机复用了预览索引或另一相机的 Blob");
        }
        const std::optional<ObjectRecord> optCameraObject = meta.getObject(strCameraBlobId);
        if (!optCameraObject.has_value()) {
            return fail(AiTaskInputStatus::kStale, "descriptor_camera_blob_missing",
                        "相机 Blob 对象不存在");
        }
        if (optCameraObject->m_strTenant != input.m_strProjectId) {
            return fail(AiTaskInputStatus::kUnauthorized, "descriptor_camera_cross_project",
                        "相机 Blob 不属于请求项目");
        }
        if (optCameraObject->m_eState != ObjectState::kCommitted ||
            !isAiStoreDigest(optCameraObject->m_strSha256)) {
            return fail(AiTaskInputStatus::kStale, "descriptor_camera_not_committed",
                        "相机 Blob 未提交或缺少摘要");
        }
        vCameraRefs.push_back(AiFrozenCameraRef{vCameraKeys[nIndex], strCameraBlobId,
                                                optCameraObject->m_strSha256});
    }

    // 4) 标签/机械臂（标注）或完整语义 QC 段。
    std::vector<std::pair<std::string, std::string>> vLabelNames;
    std::vector<AiFrozenQcSegment> vQcSegments;
    std::optional<AiFrozenQcAnnotation> optQcAnnotation;
    if (input.m_eKind == AiTaskKind::kAnnotationCandidate) {
        if (input.m_u64LabelRevision == 0) {
            return fail(AiTaskInputStatus::kIncomplete, "descriptor_label_revision_missing",
                        "标注任务缺少冻结 label revision");
        }
        const auto optLabelsRaw =
            meta.getGeneric(MetaState::cfMeta(), keyAnnotationLabels(input.m_strProjectId));
        if (!optLabelsRaw.has_value()) {
            return fail(AiTaskInputStatus::kStale, "descriptor_labels_missing",
                        "项目标签集不存在");
        }
        const auto optLabelSet = decodeAnnotationLabels(*optLabelsRaw);
        if (!optLabelSet.has_value()) {
            return fail(AiTaskInputStatus::kUnavailable, "descriptor_labels_corrupt",
                        "项目标签集不可解析");
        }
        if (optLabelSet->m_u64Revision != input.m_u64LabelRevision) {
            return fail(AiTaskInputStatus::kStale, "descriptor_label_revision_changed",
                        "标签 revision 已变化");
        }
        std::map<std::string, std::string> mapIdToName;
        for (const AnnotationLabel &label : optLabelSet->m_vLabels) {
            if (label.m_bActive) mapIdToName.emplace(label.m_strLabelId, label.m_strName);
        }
        auto collectLabels = [&](const std::vector<std::string> &vIds,
                                 std::vector<std::string> &vOut) {
            return std::all_of(vIds.begin(), vIds.end(), [&](const std::string &strId) {
                if (mapIdToName.find(strId) == mapIdToName.end()) return false;
                vOut.push_back(strId);
                return true;
            });
        };
        std::vector<std::string> vInterval;
        std::vector<std::string> vPoint;
        if (!collectLabels(request.m_vIntervalLabelIds, vInterval) ||
            !collectLabels(request.m_vPointLabelIds, vPoint)) {
            return fail(AiTaskInputStatus::kStale, "descriptor_label_not_active",
                        "请求的标签不在冻结 revision 的启用集合内");
        }
        std::set<std::string> setUnion(vInterval.begin(), vInterval.end());
        setUnion.insert(vPoint.begin(), vPoint.end());
        for (const std::string &strId : setUnion) {
            vLabelNames.emplace_back(strId, mapIdToName.at(strId));
        }
        std::sort(vLabelNames.begin(), vLabelNames.end());
        descriptor.m_vIntervalLabelIds = std::move(vInterval);
        descriptor.m_vPointLabelIds = std::move(vPoint);
        descriptor.m_vLabelNames = std::move(vLabelNames);
        descriptor.m_vArms = request.m_vArms;
        std::sort(descriptor.m_vArms.begin(), descriptor.m_vArms.end());
        descriptor.m_vArms.erase(
            std::unique(descriptor.m_vArms.begin(), descriptor.m_vArms.end()),
            descriptor.m_vArms.end());
    } else {
        const AiTaskInputResult verified = verifyAiQcAnnotationRef(
            meta, input.m_strProjectId, input.m_source, input.m_strAnnotationPath,
            input.m_strQcAnnotationBlobId, input.m_strQcAnnotationSha256);
        if (verified.m_eStatus != AiTaskInputStatus::kOk) return verified;
        std::string strAnnotationBytes;
        bool bAnnotationTooLarge = false;
        if (!fnReadBlob(input.m_strQcAnnotationBlobId, strAnnotationBytes, 16ULL << 20,
                        &bAnnotationTooLarge)) {
            if (bAnnotationTooLarge) {
                return fail(AiTaskInputStatus::kStale, "qc_annotation_too_large",
                            "QC 标注 Blob 超过读取上限");
            }
            return fail(AiTaskInputStatus::kTransient, "qc_annotation_read_failed",
                        "QC 标注 Blob 正文暂时不可读");
        }
        const AiTaskInputResult extracted = extractFrozenQcSegments(
            input, request.m_u64StartUs, request.m_u64EndUs, strAnnotationBytes,
            vQcSegments, request.m_bQcWholeEpisode || bSyncCameras, bSyncCameras);
        if (extracted.m_eStatus != AiTaskInputStatus::kOk) return extracted;
        descriptor.m_vQcSegments = std::move(vQcSegments);
        AiFrozenQcAnnotation annotation;
        annotation.m_strPath = input.m_strAnnotationPath;
        annotation.m_strBlobId = input.m_strQcAnnotationBlobId;
        annotation.m_strSha256 = input.m_strQcAnnotationSha256;
        optQcAnnotation = std::move(annotation);
    }

    // 5) 组装规范描述符；最终语义由 store 层同一校验器复核。
    descriptor.m_strTaskId = request.m_strTaskId;
    descriptor.m_strWindowId = request.m_strWindowId;
    descriptor.m_eKind = input.m_eKind;
    descriptor.m_strEpisodeId = std::to_string(input.m_u64EpisodeIndex);
    descriptor.m_u64StartUs = request.m_u64StartUs;
    descriptor.m_u64EndUs = request.m_u64EndUs;
    descriptor.m_source = input.m_source;
    descriptor.m_preview.m_strPackageId = input.m_strPreviewPackageId;
    descriptor.m_preview.m_u64Version = input.m_u64PreviewVersion;
    descriptor.m_preview.m_strManifestDigest = input.m_strPreviewManifestDigest;
    descriptor.m_u64PreviewSourceVersion = index.m_u64SourceVersion;
    descriptor.m_previewIndex.m_strBlobId = input.m_strPreviewIndexBlobId;
    descriptor.m_previewIndex.m_strSha256 = input.m_strPreviewIndexSha256;
    if (bSyncCameras) {
        descriptor.m_vCameras = std::move(vCameraRefs);
    } else {
        descriptor.m_camera = std::move(vCameraRefs.front());
    }
    descriptor.m_strInputManifestDigest = input.m_strInputDigest;
    descriptor.m_strWorkspaceRawDigest = input.m_strWorkspaceRawDigest;
    descriptor.m_model.m_strProtocol = request.m_strProtocol;
    descriptor.m_model.m_strOutputMode = request.m_strOutputMode;
    descriptor.m_model.m_strBaseUrl = request.m_strBaseUrl;
    descriptor.m_model.m_strModel = request.m_strModel;
    descriptor.m_model.m_strExpectedResponseModel = request.m_strExpectedResponseModel;
    descriptor.m_model.m_u64MaxOutputTokens = request.m_u64MaxOutputTokens;
    descriptor.m_model.m_optTemperature = request.m_optTemperature;
    descriptor.m_model.m_strChatTokenField = request.m_strChatTokenField;
    descriptor.m_optQcAnnotation = std::move(optQcAnnotation);

    std::string strDescriptorMessage;
    if (!validateAiFrozenDescriptor(descriptor, strDescriptorMessage)) {
        return fail(AiTaskInputStatus::kInvalidRequest, "descriptor_invalid",
                    strDescriptorMessage);
    }
    return {AiTaskInputStatus::kOk, "", "", input};
}

const char *aiTaskInputStatusCode(AiTaskInputStatus eStatus) {
    switch (eStatus) {
        case AiTaskInputStatus::kOk:
            return "ok";
        case AiTaskInputStatus::kInvalidRequest:
            return "invalid_request";
        case AiTaskInputStatus::kNotFound:
            return "not_found";
        case AiTaskInputStatus::kStale:
            return "stale";
        case AiTaskInputStatus::kIncomplete:
            return "incomplete";
        case AiTaskInputStatus::kUnauthorized:
            return "unauthorized";
        case AiTaskInputStatus::kTransient:
            return "transient";
        case AiTaskInputStatus::kUnavailable:
            return "unavailable";
    }
    return "unavailable";
}

AiPreviewIndexParseResult parseAiPreviewIndexForEpisode(
    const std::string &strIndexBytes, const AiPreviewIndexParseRequest &request) {
    AiPreviewIndexParseResult result;
    Json jsIndex;
    try {
        jsIndex = parseJsonStrict(strIndexBytes, "previews/index.json");
    } catch (const std::exception &) {
        result.m_eStatus = AiTaskInputStatus::kUnavailable;
        result.m_strCode = "preview_index_corrupt";
        result.m_strMessage = "预览索引不是合法 JSON";
        return result;
    }
    if (!jsIndex.is_object()) {
        result.m_eStatus = AiTaskInputStatus::kUnavailable;
        result.m_strCode = "preview_index_corrupt";
        result.m_strMessage = "预览索引必须是对象";
        return result;
    }
    const auto optSchema = unsignedField(jsIndex, "schema_version");
    if (!optSchema.has_value() || *optSchema != 1) {
        result.m_eStatus = AiTaskInputStatus::kStale;
        result.m_strCode = "preview_index_schema_unsupported";
        result.m_strMessage = "预览索引版本不受支持";
        return result;
    }
    const auto iterSource = jsIndex.find("source");
    if (iterSource == jsIndex.end() || !iterSource->is_object()) {
        result.m_eStatus = AiTaskInputStatus::kStale;
        result.m_strCode = "preview_index_source_missing";
        result.m_strMessage = "预览索引缺少 source";
        return result;
    }
    const Json &jsSource = *iterSource;
    if (stringOrEmpty(jsSource, "package_id") != request.m_strPackageId ||
        unsignedField(jsSource, "version").value_or(0) !=
            request.m_u64PreviewSourceVersion) {
        result.m_eStatus = AiTaskInputStatus::kStale;
        result.m_strCode = "preview_index_source_stale";
        result.m_strMessage = "预览索引的来源包/版本与请求不一致";
        return result;
    }
    const std::string strIndexRawDigest = stringOrEmpty(jsSource, "raw_digest");
    if (strIndexRawDigest.empty() || strIndexRawDigest != request.m_strWorkspaceRawDigest) {
        result.m_eStatus = AiTaskInputStatus::kStale;
        result.m_strCode = "preview_index_raw_digest_stale";
        result.m_strMessage = "预览索引的原始映射指纹与工作区不一致";
        return result;
    }
    const auto iterEpisodes = jsIndex.find("episodes");
    if (iterEpisodes == jsIndex.end() || !iterEpisodes->is_array()) {
        result.m_eStatus = AiTaskInputStatus::kStale;
        result.m_strCode = "preview_index_episodes_missing";
        result.m_strMessage = "预览索引缺少 episodes";
        return result;
    }
    const Json *pjsEpisode = nullptr;
    std::size_t nMatches = 0;
    for (const Json &jsEpisode : *iterEpisodes) {
        if (!jsEpisode.is_object()) continue;
        if (unsignedField(jsEpisode, "episode_index").value_or(~std::uint64_t{0}) !=
            request.m_u64EpisodeIndex) {
            continue;
        }
        pjsEpisode = &jsEpisode;
        ++nMatches;
    }
    if (nMatches == 0) {
        result.m_eStatus = AiTaskInputStatus::kStale;
        result.m_strCode = "episode_not_in_preview";
        result.m_strMessage = "目标集不在预览索引中";
        return result;
    }
    if (nMatches > 1) {
        result.m_eStatus = AiTaskInputStatus::kStale;
        result.m_strCode = "episode_duplicate_in_preview";
        result.m_strMessage = "预览索引重复包含目标集";
        return result;
    }
    const auto optDuration = unsignedField(*pjsEpisode, "duration_us");
    if (!optDuration.has_value() || *optDuration == 0 ||
        *optDuration > kAiTaskStoreMaxEpisodeDurationUs) {
        result.m_eStatus = AiTaskInputStatus::kStale;
        result.m_strCode = "episode_duration_invalid";
        result.m_strMessage = "预览索引的集时长无效";
        return result;
    }
    result.m_eStatus = AiTaskInputStatus::kOk;
    result.m_u64EpisodeDurationUs = *optDuration;
    return result;
}

std::string aiTaskInputDigest(const AiTaskInput &input) {
    Json jsQcRef = {
        {"package_id", input.m_qcRef.m_strPackageId},
        {"version", input.m_qcRef.m_u64Version},
        {"manifest_digest", input.m_qcRef.m_strManifestDigest},
        {"annotation_digest", input.m_qcRef.m_strAnnotationDigest},
        {"rules_version", input.m_qcRef.m_strRulesVersion},
    };
    Json js = {
        {"project_id", input.m_strProjectId},
        {"kind", aiTaskKindCode(input.m_eKind)},
        {"source",
         {{"package_id", input.m_source.m_strPackageId},
          {"version", input.m_source.m_u64Version},
          {"manifest_digest", input.m_source.m_strManifestDigest}}},
        {"episode_index", input.m_u64EpisodeIndex},
        {"episode_duration_us", input.m_u64EpisodeDurationUs},
        {"workspace_raw_digest", input.m_strWorkspaceRawDigest},
        {"preview_package_id", input.m_strPreviewPackageId},
        {"preview_version", input.m_u64PreviewVersion},
        {"preview_manifest_digest", input.m_strPreviewManifestDigest},
        {"preview_index_blob_id", input.m_strPreviewIndexBlobId},
        {"preview_index_sha256", input.m_strPreviewIndexSha256},
        {"label_revision", input.m_u64LabelRevision},
        {"base_submission_id",
         input.m_optBaseSubmissionId.has_value() ? Json(*input.m_optBaseSubmissionId)
                                                 : Json(nullptr)},
        {"base_annotation_digest",
         input.m_optBaseAnnotationDigest.has_value()
             ? Json(*input.m_optBaseAnnotationDigest)
             : Json(nullptr)},
        {"submission_id", input.m_strSubmissionId},
        {"annotation_digest", input.m_strAnnotationDigest},
        {"round", input.m_u64Round},
        {"qc_ref", jsQcRef},
        {"qc_report_sha256", input.m_strQcReportSha256},
    };
    return sha256Hex(canonicalJson(js));
}

AiTaskInputResult readAiTaskInputWithPreviewEvidence(MetaState &meta,
                                                     const AiTaskInputRequest &request,
                                                     const AiPreviewIndexEvidence &evidence) {
    if (request.m_strProjectId.empty()) {
        return fail(AiTaskInputStatus::kInvalidRequest, "project_id_missing",
                    "缺少项目 ID");
    }
    if (request.m_strPackageId.empty()) {
        return fail(AiTaskInputStatus::kInvalidRequest, "package_id_missing",
                    "缺少数据包 ID");
    }
    if (request.m_u64SourceVersion == 0 ||
        request.m_u64SourceVersion > static_cast<std::uint64_t>(nMaxPackageVersion)) {
        return fail(AiTaskInputStatus::kInvalidRequest, "source_version_invalid",
                    "源版本无效");
    }
    if (!isAiStoreDigest(request.m_strSourceManifestDigest)) {
        return fail(AiTaskInputStatus::kInvalidRequest, "source_manifest_digest_invalid",
                    "源 Manifest 摘要必须是 64 位小写十六进制");
    }
    if (request.m_eKind != AiTaskKind::kAnnotationCandidate &&
        request.m_eKind != AiTaskKind::kQcAdvisory) {
        return fail(AiTaskInputStatus::kInvalidRequest, "task_kind_invalid",
                    "任务类型不支持");
    }
    if (!validBoundedText(evidence.m_strPreviewPackageId) ||
        evidence.m_u64PreviewVersion == 0 ||
        !isAiStoreDigest(evidence.m_strPreviewManifestDigest) ||
        !validBoundedText(evidence.m_strIndexBlobId) ||
        !isAiStoreDigest(evidence.m_strIndexSha256)) {
        return fail(AiTaskInputStatus::kInvalidRequest, "preview_evidence_invalid",
                    "预览包/版本/Manifest/索引 Blob 证据不完整");
    }
    if (evidence.m_u64EpisodeIndex != request.m_u64EpisodeIndex) {
        return fail(AiTaskInputStatus::kInvalidRequest, "preview_evidence_episode_mismatch",
                    "预览证据的集号与请求不一致");
    }
    if (evidence.m_u64EpisodeDurationUs == 0 ||
        evidence.m_u64EpisodeDurationUs > kAiTaskStoreMaxEpisodeDurationUs) {
        return fail(AiTaskInputStatus::kInvalidRequest, "episode_duration_invalid",
                    "预览证据的集时长必须为正且有界");
    }

    std::optional<std::string> optPackageRaw;
    try {
        optPackageRaw = meta.getPackageMeta(request.m_strPackageId);
    } catch (...) {
        return fail(AiTaskInputStatus::kUnavailable, "package_read_failed",
                    "数据包读取失败");
    }
    if (!optPackageRaw.has_value()) {
        return fail(AiTaskInputStatus::kNotFound, "package_not_found", "数据包不存在");
    }
    try {
        const PackageStore packageEntry = packageFromJson(*optPackageRaw);
        if (packageEntry.m_strPackageId != request.m_strPackageId) {
            return fail(AiTaskInputStatus::kUnavailable, "package_identity_mismatch",
                        "数据包记录身份与键不一致");
        }
        if (packageEntry.m_strProjectId != request.m_strProjectId) {
            return fail(AiTaskInputStatus::kUnauthorized, "package_cross_project",
                        "数据包不属于请求项目");
        }
    } catch (const std::exception &) {
        return fail(AiTaskInputStatus::kUnavailable, "package_corrupt",
                    "数据包记录不可解析");
    }

    VersionStore sourceVersion;
    Json jsSourceVersion;
    AiTaskInputResult versionResult;
    if (!readPublishedVersion(meta, request.m_strPackageId, request.m_u64SourceVersion,
                              sourceVersion, jsSourceVersion, versionResult)) {
        return versionResult;
    }
    if (sourceVersion.m_strManifestDigest != request.m_strSourceManifestDigest) {
        return fail(AiTaskInputStatus::kStale, "source_manifest_digest_mismatch",
                    "源 Manifest 摘要与请求不一致");
    }
    if (!sourceVersion.m_optSource.has_value() || !sourceVersion.m_optSource->is_object() ||
        stringOrEmpty(*sourceVersion.m_optSource, "package_id").empty() ||
        unsignedField(*sourceVersion.m_optSource, "version").value_or(0) == 0) {
        return fail(AiTaskInputStatus::kStale, "source_not_derived",
                    "源版本缺少派生来源链");
    }

    AiTaskInput input;
    input.m_strProjectId = request.m_strProjectId;
    input.m_eKind = request.m_eKind;
    input.m_source = AiSourceRef{request.m_strPackageId, request.m_u64SourceVersion,
                                 request.m_strSourceManifestDigest};
    input.m_u64EpisodeIndex = request.m_u64EpisodeIndex;
    input.m_u64EpisodeDurationUs = evidence.m_u64EpisodeDurationUs;

    AiTaskInputResult workspaceResult;
    if (!readWorkspaceReadiness(meta, request, sourceVersion, evidence, input,
                                workspaceResult)) {
        return workspaceResult;
    }

    Json jsFlow;
    bool bHasFlow = false;
    AiTaskInputResult flowResult;
    if (!readFlowRecord(meta, request, jsFlow, bHasFlow, flowResult)) {
        return flowResult;
    }
    if (request.m_eKind == AiTaskKind::kAnnotationCandidate) {
        const AiTaskInputResult annotationResult =
            readAnnotationInput(meta, request, input, jsFlow, bHasFlow);
        if (annotationResult.m_eStatus != AiTaskInputStatus::kOk) return annotationResult;
    } else {
        const AiTaskInputResult qcResult = readQcInput(meta, request, input, jsFlow, bHasFlow);
        if (qcResult.m_eStatus != AiTaskInputStatus::kOk) return qcResult;
    }

    input.m_strInputDigest = aiTaskInputDigest(input);
    AiTaskInputResult result;
    result.m_eStatus = AiTaskInputStatus::kOk;
    result.m_input = std::move(input);
    return result;
}

}  // namespace sp::engine::ai

namespace sp::engine {

namespace {

ai::AiTaskInputResult prepareFail(ai::AiTaskInputStatus eStatus, std::string strCode,
                                  std::string strMessage) {
    ai::AiTaskInputResult result;
    result.m_eStatus = eStatus;
    result.m_strCode = std::move(strCode);
    result.m_strMessage = std::move(strMessage);
    return result;
}

bool isHexDigestText(const std::string &strValue) {
    return ai::isAiStoreDigest(strValue);
}

}  // namespace

ai::AiTaskInputResult DistributedEngine::prepareAiTaskInput(
    const ai::AiTaskInputRequest &request) {
    if (request.m_strProjectId.empty() || request.m_strPackageId.empty() ||
        request.m_u64SourceVersion == 0 ||
        request.m_u64SourceVersion > static_cast<std::uint64_t>(nMaxPackageVersion) ||
        !isHexDigestText(request.m_strSourceManifestDigest) ||
        (request.m_eKind != ai::AiTaskKind::kAnnotationCandidate &&
         request.m_eKind != ai::AiTaskKind::kQcAdvisory)) {
        return prepareFail(ai::AiTaskInputStatus::kInvalidRequest, "request_invalid",
                           "项目/包/版本/Manifest 摘要/任务类型不完整");
    }

    // 工作区是预览身份的唯一入口；READY 之前不能排任务。
    const std::optional<AnnotationWorkspaceRecord> optWorkspace =
        loadAnnotationWorkspace(request.m_strProjectId, request.m_strPackageId);
    if (!optWorkspace.has_value()) {
        return prepareFail(ai::AiTaskInputStatus::kNotFound, "workspace_not_found",
                           "标注工作区不存在");
    }
    const AnnotationWorkspaceRecord &workspace = *optWorkspace;
    if (workspace.m_strProjectId != request.m_strProjectId) {
        return prepareFail(ai::AiTaskInputStatus::kUnauthorized, "workspace_cross_project",
                           "标注工作区不属于请求项目");
    }
    if (workspace.m_strPackageId != request.m_strPackageId) {
        return prepareFail(ai::AiTaskInputStatus::kUnavailable, "workspace_package_mismatch",
                           "标注工作区的包与请求不一致");
    }
    if (workspace.m_strPrepState != "READY") {
        return prepareFail(ai::AiTaskInputStatus::kStale, "workspace_not_ready",
                           "标注工作区尚未 READY");
    }
    if (workspace.m_strRawDigest.empty()) {
        return prepareFail(ai::AiTaskInputStatus::kIncomplete,
                           "workspace_raw_digest_missing", "标注工作区缺少原始映射指纹");
    }
    if (workspace.m_strPreviewPackageId.empty() || workspace.m_u64PreviewVersion == 0) {
        return prepareFail(ai::AiTaskInputStatus::kStale, "preview_not_ready",
                           "标注工作区缺少预览包/版本");
    }

    // 预览版本必须仍为 PUBLISHED；冻结其 Manifest 摘要以发现同身份内容变化。
    std::optional<std::string> optPreviewRaw;
    try {
        optPreviewRaw = m_meta->getPackageVersion(workspace.m_strPreviewPackageId,
                                                  workspace.m_u64PreviewVersion);
    } catch (...) {
        return prepareFail(ai::AiTaskInputStatus::kUnavailable, "preview_read_failed",
                           "预览版本读取失败");
    }
    if (!optPreviewRaw.has_value()) {
        return prepareFail(ai::AiTaskInputStatus::kStale, "preview_not_ready",
                           "预览版本不存在");
    }
    Json jsPreviewVersion;
    try {
        jsPreviewVersion = parseJsonStrict(*optPreviewRaw, "preview version");
    } catch (const std::exception &) {
        return prepareFail(ai::AiTaskInputStatus::kUnavailable, "preview_corrupt",
                           "预览版本记录不可解析");
    }
    VersionStore previewVersion;
    try {
        previewVersion = versionFromJson(*optPreviewRaw);
    } catch (const std::exception &) {
        return prepareFail(ai::AiTaskInputStatus::kUnavailable, "preview_corrupt",
                           "预览版本字段不可解析");
    }
    if (previewVersion.m_strPackageId != workspace.m_strPreviewPackageId ||
        previewVersion.m_u64Version != workspace.m_u64PreviewVersion) {
        return prepareFail(ai::AiTaskInputStatus::kUnavailable, "preview_identity_mismatch",
                           "预览版本记录身份与工作区不一致");
    }
    if (previewVersion.m_strState != "PUBLISHED" ||
        (previewVersion.m_strDeletedAt.has_value())) {
        return prepareFail(ai::AiTaskInputStatus::kStale, "preview_not_ready",
                           "预览版本不是已发布未删除版本");
    }
    if (previewVersion.m_strManifestDigest.empty() ||
        !previewVersion.m_optManifest.has_value()) {
        return prepareFail(ai::AiTaskInputStatus::kStale, "preview_manifest_missing",
                           "预览版本缺少 Manifest/摘要");
    }
    const std::string strIndexBlobId = findPreviewIndexBlobId(*optPreviewRaw);
    if (strIndexBlobId.empty()) {
        return prepareFail(ai::AiTaskInputStatus::kStale, "preview_index_missing",
                           "预览版本 Manifest 缺少 previews/index.json");
    }
    if (!workspace.m_strIndexBlobId.empty() &&
        workspace.m_strIndexBlobId != strIndexBlobId) {
        return prepareFail(ai::AiTaskInputStatus::kStale, "preview_index_changed",
                           "工作区记录的预览索引 Blob 已变化");
    }

    // 对象记录先做 MetaState 判定；正文读取失败只算本地 transient。
    std::optional<ObjectRecord> optIndexObject;
    try {
        optIndexObject = m_meta->getObject(strIndexBlobId);
    } catch (...) {
        return prepareFail(ai::AiTaskInputStatus::kUnavailable, "preview_index_read_failed",
                           "预览索引对象记录读取失败");
    }
    if (!optIndexObject.has_value()) {
        return prepareFail(ai::AiTaskInputStatus::kStale, "preview_index_blob_missing",
                           "预览索引对象不存在");
    }
    if (optIndexObject->m_strTenant != request.m_strProjectId) {
        return prepareFail(ai::AiTaskInputStatus::kUnauthorized,
                           "preview_index_cross_project", "预览索引对象不属于请求项目");
    }
    if (optIndexObject->m_eState != ObjectState::kCommitted) {
        return prepareFail(ai::AiTaskInputStatus::kStale, "preview_index_not_committed",
                           "预览索引对象未提交");
    }
    if (optIndexObject->m_strSha256.empty()) {
        return prepareFail(ai::AiTaskInputStatus::kUnavailable, "preview_index_digest_missing",
                           "预览索引对象缺少摘要");
    }

    std::string strIndexBytes;
    bool bTooLarge = false;
    if (!readBlobFromMetadata(request.m_strProjectId, strIndexBlobId, strIndexBytes,
                              m_config.m_u64AnnotationPreviewIndexMaxBytes, &bTooLarge)) {
        if (bTooLarge) {
            return prepareFail(ai::AiTaskInputStatus::kStale, "preview_index_too_large",
                               "预览索引超过读取上限");
        }
        return prepareFail(ai::AiTaskInputStatus::kTransient, "preview_index_read_failed",
                           "预览索引正文暂时不可读");
    }
    if (sha256Hex(strIndexBytes) != optIndexObject->m_strSha256) {
        return prepareFail(ai::AiTaskInputStatus::kTransient,
                           "preview_index_local_digest_mismatch",
                           "本节点读取的预览索引正文与对象摘要不一致");
    }

    ai::AiPreviewIndexParseRequest parseRequest;
    parseRequest.m_strProjectId = request.m_strProjectId;
    parseRequest.m_strPackageId = request.m_strPackageId;
    parseRequest.m_u64PreviewSourceVersion = workspace.m_u64SourceVersion;
    parseRequest.m_strWorkspaceRawDigest = workspace.m_strRawDigest;
    parseRequest.m_u64EpisodeIndex = request.m_u64EpisodeIndex;
    const ai::AiPreviewIndexParseResult parsed =
        ai::parseAiPreviewIndexForEpisode(strIndexBytes, parseRequest);
    if (parsed.m_eStatus != ai::AiTaskInputStatus::kOk) {
        return prepareFail(parsed.m_eStatus, parsed.m_strCode, parsed.m_strMessage);
    }

    // 源版本派生完整性：复用既有校验；报告正文读取失败单独归为 transient。
    std::optional<std::string> optSourceRaw;
    try {
        optSourceRaw = m_meta->getPackageVersion(request.m_strPackageId,
                                                 request.m_u64SourceVersion);
    } catch (...) {
        return prepareFail(ai::AiTaskInputStatus::kUnavailable, "source_version_read_failed",
                           "源版本读取失败");
    }
    if (!optSourceRaw.has_value()) {
        return prepareFail(ai::AiTaskInputStatus::kNotFound, "version_not_found",
                           "源包版本不存在");
    }
    Json jsSourceVersion;
    try {
        jsSourceVersion = parseJsonStrict(*optSourceRaw, "source version");
    } catch (const std::exception &) {
        return prepareFail(ai::AiTaskInputStatus::kUnavailable, "version_corrupt",
                           "源版本记录不可解析");
    }
    VersionStore sourceVersion;
    try {
        sourceVersion = versionFromJson(*optSourceRaw);
    } catch (const std::exception &) {
        return prepareFail(ai::AiTaskInputStatus::kUnavailable, "version_corrupt",
                           "源版本字段不可解析");
    }
    if (sourceVersion.m_strPackageId != request.m_strPackageId ||
        sourceVersion.m_u64Version != request.m_u64SourceVersion) {
        return prepareFail(ai::AiTaskInputStatus::kUnavailable, "version_identity_mismatch",
                           "源版本记录身份与请求不一致");
    }
    if (sourceVersion.m_strState != "PUBLISHED" ||
        sourceVersion.m_strDeletedAt.has_value() ||
        sourceVersion.m_strManifestDigest != request.m_strSourceManifestDigest ||
        !sourceVersion.m_optManifest.has_value()) {
        return prepareFail(ai::AiTaskInputStatus::kStale, "source_not_published",
                           "源版本不是请求的已发布未删除版本");
    }
    const std::string strReportBlobId = [&]() {
        const auto iterEntries = sourceVersion.m_optManifest->find("entries");
        if (iterEntries == sourceVersion.m_optManifest->end() || !iterEntries->is_array()) {
            return std::string();
        }
        const std::string strReportPath = "conversion/report.json";
        for (const Json &jsEntry : *iterEntries) {
            const std::string strPath = stringOrEmpty(jsEntry, "path");
            if (strPath.size() >= strReportPath.size() &&
                strPath.compare(strPath.size() - strReportPath.size(),
                                strReportPath.size(), strReportPath) == 0) {
                return stringOrEmpty(jsEntry, "blob_id");
            }
        }
        return std::string();
    }();
    if (!strReportBlobId.empty()) {
        std::optional<ObjectRecord> optReportObject;
        try {
            optReportObject = m_meta->getObject(strReportBlobId);
        } catch (...) {
            return prepareFail(ai::AiTaskInputStatus::kUnavailable,
                               "derivation_report_read_failed",
                               "转换报告对象记录读取失败");
        }
        if (!optReportObject.has_value()) {
            return prepareFail(ai::AiTaskInputStatus::kStale,
                               "derivation_report_missing", "转换报告对象不存在");
        }
        if (optReportObject->m_strTenant != request.m_strProjectId) {
            return prepareFail(ai::AiTaskInputStatus::kUnauthorized,
                               "derivation_report_cross_project",
                               "转换报告对象不属于请求项目");
        }
        if (optReportObject->m_eState != ObjectState::kCommitted) {
            return prepareFail(ai::AiTaskInputStatus::kStale,
                               "derivation_report_not_committed", "转换报告对象未提交");
        }
        if (optReportObject->m_strSha256.empty()) {
            return prepareFail(ai::AiTaskInputStatus::kUnavailable,
                               "derivation_report_digest_missing", "转换报告对象缺少摘要");
        }
        std::string strReportBytes;
        bool bReportTooLarge = false;
        if (!readBlobFromMetadata(request.m_strProjectId, strReportBlobId, strReportBytes,
                                  4ULL << 20, &bReportTooLarge)) {
            if (bReportTooLarge) {
                return prepareFail(ai::AiTaskInputStatus::kStale,
                                   "derivation_report_too_large",
                                   "转换报告超过读取上限");
            }
            return prepareFail(ai::AiTaskInputStatus::kTransient,
                               "derivation_report_read_failed",
                               "转换报告正文暂时不可读");
        }
        if (sha256Hex(strReportBytes) != optReportObject->m_strSha256) {
            return prepareFail(ai::AiTaskInputStatus::kTransient,
                               "derivation_report_local_digest_mismatch",
                               "本节点读取的转换报告与对象摘要不一致");
        }
    }
    const Json jsSourceRef = (sourceVersion.m_optSource.has_value() &&
                              sourceVersion.m_optSource->is_object())
                                 ? *sourceVersion.m_optSource
                                 : Json::object();
    const std::string strDerivationError =
        checkUpstreamDerivation(*sourceVersion.m_optManifest, jsSourceRef,
                                request.m_strProjectId);
    if (!strDerivationError.empty()) {
        if (strDerivationError.find("不可读") != std::string::npos ||
            strDerivationError.find("blob_unavailable") != std::string::npos) {
            return prepareFail(ai::AiTaskInputStatus::kTransient,
                               "derivation_report_read_failed", strDerivationError);
        }
        return prepareFail(ai::AiTaskInputStatus::kStale, "derivation_incomplete",
                           strDerivationError);
    }

    ai::AiPreviewIndexEvidence evidence;
    evidence.m_strPreviewPackageId = workspace.m_strPreviewPackageId;
    evidence.m_u64PreviewVersion = workspace.m_u64PreviewVersion;
    evidence.m_strPreviewManifestDigest = previewVersion.m_strManifestDigest;
    evidence.m_strIndexBlobId = strIndexBlobId;
    evidence.m_strIndexSha256 = optIndexObject->m_strSha256;
    evidence.m_u64EpisodeIndex = request.m_u64EpisodeIndex;
    evidence.m_u64EpisodeDurationUs = parsed.m_u64EpisodeDurationUs;
    return ai::readAiTaskInputWithPreviewEvidence(*m_meta, request, evidence);
}

}  // namespace sp::engine
