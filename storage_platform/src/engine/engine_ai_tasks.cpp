/**
 * @file engine_ai_tasks.cpp
 * @brief AI 任务创建 apply 与项目内任务摘要读取（Pass 3 第一窄片）。
 *
 * 边界：
 *   - 外部 POST 只在项目 `ai_admission` provisional 闸门开启时可准入；默认关闭并返回
 *     501。准入入口通过 prepareAiTaskInput 读取本地预览索引/Blob/chunk 后冻结输入，再由
 *     本文件 apply 复算配置、consent、输入与幂等回执。
 *   - apply 只读 MetaState，不读文件、网络、时钟或环境；配置 revision/digest、输入摘要、
 *     权限与 outbound consent 全部在 apply 内复核。
 *   - 正式写按任务类型要求 annotation.edit 或 quality.review，且项目必须与授权上下文一致。
 *   - GET 只返回无 digest/secret 的任务摘要；跨项目与不存在统一 404。
 *   - 无 Worker 时准入回执带 execution_supported=false；GET capability 仍保持 disabled。
 */

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <exception>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "common/crypto.h"
#include "common/jsonutil.h"
#include "engine/ai_config.h"
#include "engine/ai_project_activation.h"
#include "engine/ai_result_validate.h"
#include "engine/ai_task_input.h"
#include "engine/ai_task_store.h"
#include "engine/ai_worker_credential.h"
#include "engine/annotationrec.h"
#include "engine/command.h"
#include "engine/distributed_engine.h"
#include "engine/engine_internal.h"
#include "engine/keycodec.h"
#include "engine/metastate.h"
#include "engine/webrecord.h"
#include "engine/workflow.h"

namespace sp::engine {
namespace {

constexpr std::size_t kAiTaskProjectMaxBytes = 128;
constexpr char kAiTaskModelProfileId[] = "openai-config";
constexpr char kAiTaskPromptId[] = "ai-default";
// 隔离 pilot 的服务端常量（无通用管理面）：staged episode 0 / [0,5s) / 单相机。
constexpr char kPilotCamera[] = "cam_d435";
constexpr char kPilotModel[] = "deepseek-v4.1-flash";
constexpr char kPilotLiftLabelId[] = "2ac6085cde793ba3afceed59f115cbd4";
constexpr std::uint64_t kPilotMaxOutputTokens = 4096;
constexpr std::uint64_t kPilotPromptRevision = 2;
const std::vector<std::string> kPilotIntervalLabels = {
    "5121e3e64be0e02d1415f5484287f92c",
    "4ec498b73168cdb086e41a9cfb42b2a9",
    kPilotLiftLabelId};
constexpr char kAiTaskReceiptSchema[] = "sp_ai_task_receipt_v1";

// 生产标注外发（cv33）：父级在 command.h 登记同名常量后，这里切换为引用。
// 本文件先以局部常量落地，避免与另一 lane 同时改共享头文件。
constexpr std::uint64_t kAiProductionCommandVersion = 33;
constexpr char kAiTaskCreateProductionV1[] = "ai_task_create_prod_v1";
// 生产创建/领取/执行必须携带的批准绑定；apply 逐字对照当前激活记录与冻结回执。
constexpr char kAiProductionActivationField[] = "production_activation";
constexpr char kAiProductionBindingSchema[] = "sp_ai_production_task_binding_v1";
constexpr char kAiProductionBindingPrefix[] = "ai/task-prod/";

bool isBoundedProject(const std::string &strValue) {
    if (strValue.empty() || strValue.size() > kAiTaskProjectMaxBytes) return false;
    for (unsigned char byValue : strValue) {
        if (byValue < 0x20 || byValue == 0x7F || byValue == '/') return false;
    }
    return true;
}

bool isBoundedPackage(const std::string &strValue) {
    if (strValue.empty() || strValue.size() > 128) return false;
    for (unsigned char byValue : strValue) {
        if (byValue < 0x20 || byValue == 0x7F || byValue == '/') return false;
    }
    return true;
}

bool isBoundedPath(const std::string &strValue) {
    if (strValue.empty() || strValue.size() > 1024) return false;
    for (unsigned char byValue : strValue) {
        if (byValue < 0x20 || byValue == 0x7F) return false;
    }
    return true;
}

bool isIdempotencyKeyShape(const std::string &strKey) {
    if (strKey.empty() || strKey.size() > 128) return false;
    for (unsigned char byValue : strKey) {
        if (byValue < 0x20 || byValue > 0x7E) return false;
    }
    return true;
}

bool readString(const Json &jsObject, const char *szKey, std::string &strOut) {
    const auto iter = jsObject.find(szKey);
    if (iter == jsObject.end() || !iter->is_string()) return false;
    strOut = iter->get<std::string>();
    return true;
}

bool readUint64(const Json &jsObject, const char *szKey, std::uint64_t &u64Out) {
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

bool readInt64(const Json &jsObject, const char *szKey, std::int64_t &i64Out) {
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

bool readBool(const Json &jsObject, const char *szKey, bool &bOut) {
    const auto iter = jsObject.find(szKey);
    if (iter == jsObject.end() || !iter->is_boolean()) return false;
    bOut = iter->get<bool>();
    return true;
}

bool allowedKeys(const Json &jsObject, const std::vector<std::string> &vAllowed) {
    if (!jsObject.is_object()) return false;
    for (const auto &item : jsObject.items()) {
        if (std::find(vAllowed.begin(), vAllowed.end(), item.key()) == vAllowed.end()) {
            return false;
        }
    }
    return true;
}

bool exactKeys(const Json &jsObject, const std::vector<std::string> &vAllowed) {
    if (!jsObject.is_object() || jsObject.size() != vAllowed.size()) return false;
    for (const auto &item : jsObject.items()) {
        if (std::find(vAllowed.begin(), vAllowed.end(), item.key()) == vAllowed.end()) {
            return false;
        }
    }
    return true;
}

bool parseKind(const std::string &strValue, ai::AiTaskKind &eKind) {
    if (strValue == ai::aiTaskKindCode(ai::AiTaskKind::kAnnotationCandidate)) {
        eKind = ai::AiTaskKind::kAnnotationCandidate;
        return true;
    }
    if (strValue == ai::aiTaskKindCode(ai::AiTaskKind::kQcAdvisory)) {
        eKind = ai::AiTaskKind::kQcAdvisory;
        return true;
    }
    return false;
}

bool parseEpisodeIndex(const std::string &strValue, std::uint64_t &u64Out);

struct EvidenceFrame {
    std::string m_strEvidenceId;
    std::uint64_t m_u64PartOrdinal = 0;
    std::uint64_t m_u64SourceFrameIndex = 0;
    std::uint64_t m_u64SourceTimeUs = 0;
    std::uint64_t m_u64MediaPtsUs = 0;
    std::string m_strJpegSha256;
    std::uint64_t m_u64Width = 0;
    std::uint64_t m_u64Height = 0;
    /// schema_version=2 同步整集才有：帧所属相机与目标采样时刻。
    std::string m_strCameraKey;
    std::uint64_t m_u64SampleTimeUs = 0;
};

struct EvidenceManifest {
    std::string m_strTaskId;
    ai::AiTaskKind m_eKind = ai::AiTaskKind::kAnnotationCandidate;
    std::string m_strPromptTaskKind;
    std::string m_strEpisodeId;
    std::uint64_t m_u64StartUs = 0;
    std::uint64_t m_u64EndUs = 0;
    ai::AiSourceRef m_source;
    std::string m_strPreviewPackageId;
    std::uint64_t m_u64PreviewVersion = 0;
    std::string m_strPreviewManifestDigest;
    std::string m_strIndexBlobId;
    std::string m_strIndexSha256;
    /// 旧单路证据清单的 schema_version=1 与单相机。
    std::uint64_t m_u64SchemaVersion = 1;
    std::string m_strCameraKey;
    std::string m_strCameraBlobId;
    std::string m_strCameraSha256;
    /// schema_version=2 同步整集的三路相机（按授权顺序）；v1 为空。
    std::vector<ai::AiFrozenCameraRef> m_vCameras;
    std::uint64_t m_u64FrameCount = 0;
    std::vector<EvidenceFrame> m_vFrames;
    std::string m_strExtractorVersion;
};

bool isBlobIdText(const std::string &strValue) {
    return ai::isAiStoreId(strValue) || ai::isAiStoreDigest(strValue);
}

/**
 * @brief 给定预览身份是否仍是项目工作区当前 READY 的已发布预览。
 *
 * 本地不可变 VFR 预览重绑只更新工作区记录里的 preview package/version 与索引
 * Blob。带冻结描述符的任务若仍指向重绑前的预览，其证据不再算当前，统一返回
 * ai_stale；记录缺失/未 READY/身份不同算“过期”，记录不可解析算“损坏”，用
 * database_unavailable 区分，避免把损坏误报成可重试的预览变化。
 *
 * 只读 MetaState 身份，不读副本正文；verifyEvidenceManifest 与
 * verifyFrozenPreviewBinding 共用同一份比较，避免两条路径漂移。
 */
bool verifyCurrentWorkspacePreview(MetaState &meta, const std::string &strProjectId,
                                   const std::string &strSourcePackageId,
                                   const std::string &strPreviewPackageId,
                                   std::uint64_t u64PreviewVersion,
                                   const std::string &strPreviewManifestDigest,
                                   const std::string &strIndexBlobId,
                                   const std::string &strIndexSha256,
                                   std::string &strCode, std::string &strMessage) {
    const auto optWorkspace = meta.getGeneric(
        MetaState::cfMeta(),
        keyAnnotationWorkspace(strProjectId, strSourcePackageId));
    if (!optWorkspace.has_value()) {
        strCode = "ai_stale";
        strMessage = "冻结工作区不存在";
        return false;
    }
    const auto optWorkspaceRecord = decodeAnnotationWorkspace(*optWorkspace);
    if (!optWorkspaceRecord.has_value()) {
        strCode = "database_unavailable";
        strMessage = "冻结工作区记录损坏";
        return false;
    }
    const auto &workspace = *optWorkspaceRecord;
    if (workspace.m_strProjectId != strProjectId ||
        workspace.m_strPackageId != strSourcePackageId ||
        workspace.m_strPrepState != "READY") {
        strCode = "ai_stale";
        strMessage = "冻结工作区已不再 READY";
        return false;
    }
    if (workspace.m_strPreviewPackageId.empty() || workspace.m_u64PreviewVersion == 0) {
        strCode = "ai_stale";
        strMessage = "冻结工作区缺少当前预览";
        return false;
    }
    if (workspace.m_strPreviewPackageId != strPreviewPackageId ||
        workspace.m_u64PreviewVersion != u64PreviewVersion) {
        strCode = "ai_stale";
        strMessage = "任务证据冻结于旧预览，工作区已重绑到新预览";
        return false;
    }
    if (!workspace.m_strIndexBlobId.empty() &&
        workspace.m_strIndexBlobId != strIndexBlobId) {
        strCode = "ai_stale";
        strMessage = "证据清单预览索引与工作区不一致";
        return false;
    }
    const auto optPreviewMeta = meta.getPackageMeta(strPreviewPackageId);
    const auto optPreviewVersion =
        meta.getPackageVersion(strPreviewPackageId, u64PreviewVersion);
    if (!optPreviewMeta.has_value() || !optPreviewVersion.has_value()) {
        strCode = "ai_stale";
        strMessage = "当前预览版本不存在";
        return false;
    }
    VersionStore previewVersion;
    try {
        if (packageFromJson(*optPreviewMeta).m_strProjectId != strProjectId) {
            strCode = "ai_stale";
            strMessage = "当前预览版本跨项目";
            return false;
        }
        previewVersion = versionFromJson(*optPreviewVersion);
    } catch (const std::exception &) {
        strCode = "database_unavailable";
        strMessage = "当前预览版本损坏";
        return false;
    }
    if (previewVersion.m_strState != "PUBLISHED" ||
        previewVersion.m_strManifestDigest != strPreviewManifestDigest ||
        !previewVersion.m_optManifest.has_value()) {
        strCode = "ai_stale";
        strMessage = "当前预览 Manifest 已变化";
        return false;
    }
    std::string strManifestIndexBlobId;
    for (const Json &jsEntry : previewVersion.m_optManifest->value("entries", Json::array())) {
        if (jsEntry.value("path", std::string()) == "previews/index.json") {
            strManifestIndexBlobId = jsEntry.value("blob_id", std::string());
            break;
        }
    }
    if (strManifestIndexBlobId.empty() || strManifestIndexBlobId != strIndexBlobId) {
        strCode = "ai_stale";
        strMessage = "当前预览索引 Blob 不一致";
        return false;
    }
    const auto optIndexObject = meta.getObject(strIndexBlobId);
    if (!optIndexObject.has_value() ||
        optIndexObject->m_strTenant != strProjectId ||
        optIndexObject->m_eState != ObjectState::kCommitted ||
        optIndexObject->m_strSha256 != strIndexSha256) {
        strCode = "ai_stale";
        strMessage = "当前预览索引对象已变化";
        return false;
    }
    return true;
}

/**
 * @brief 带冻结描述符的任务：当前 READY 工作区必须仍绑定同一份预览。
 *
 * 描述符less 的历史任务（cv27 及未冻结路径）保持原行为直接放行，避免把旧任务
 * 误判成“预览重绑后的过期证据”。调用方按任务状态决定是否要求当前预览：新领取
 * 只看 QUEUED，已领取/终结命令交给 store 的 replay/lease 语义。
 */
bool verifyFrozenPreviewBinding(MetaState &meta, const ai::AiTaskSnapshot &task,
                                std::string &strCode, std::string &strMessage) {
    if (!task.m_optFrozenDescriptor.has_value()) return true;
    const ai::AiFrozenExecutionDescriptor &descriptor = *task.m_optFrozenDescriptor;
    return verifyCurrentWorkspacePreview(
        meta, task.m_strProjectId, task.m_source.m_strPackageId,
        descriptor.m_preview.m_strPackageId, descriptor.m_preview.m_u64Version,
        descriptor.m_preview.m_strManifestDigest, descriptor.m_previewIndex.m_strBlobId,
        descriptor.m_previewIndex.m_strSha256, strCode, strMessage);
}

bool parseEvidenceManifest(const Json &jsManifest, EvidenceManifest &manifest,
                           std::string &strMessage) {
    std::uint64_t u64SchemaVersion = 0;
    if (!jsManifest.is_object() ||
        !readUint64(jsManifest, "schema_version", u64SchemaVersion) ||
        (u64SchemaVersion != 1 && u64SchemaVersion != 2)) {
        strMessage = "证据清单 schema 非法";
        return false;
    }
    manifest.m_u64SchemaVersion = u64SchemaVersion;
    const bool bSync = u64SchemaVersion == 2;
    const std::vector<std::string> vCommonKeys = {
        "schema_version", "task_id", "task_kind", "prompt_task_kind", "episode_id",
        "window", "source", "preview", "preview_index", "frame_count", "frames",
        "extractor_version"};
    std::vector<std::string> vExpectedKeys = vCommonKeys;
    vExpectedKeys.push_back(bSync ? "cameras" : "camera");
    if (!exactKeys(jsManifest, vExpectedKeys)) {
        strMessage = "证据清单 schema 非法";
        return false;
    }
    std::string strKind;
    if (!readString(jsManifest, "task_id", manifest.m_strTaskId) ||
        !ai::isAiStoreId(manifest.m_strTaskId) ||
        !readString(jsManifest, "task_kind", strKind) ||
        !parseKind(strKind, manifest.m_eKind) ||
        !readString(jsManifest, "prompt_task_kind", manifest.m_strPromptTaskKind) ||
        !readString(jsManifest, "episode_id", manifest.m_strEpisodeId) ||
        !readString(jsManifest, "extractor_version", manifest.m_strExtractorVersion) ||
        !isBoundedPath(manifest.m_strExtractorVersion) ||
        !readUint64(jsManifest, "frame_count", manifest.m_u64FrameCount) ||
        manifest.m_u64FrameCount == 0 ||
        manifest.m_u64FrameCount > (bSync ? ai::kAiFrozenSyncEvidenceMaxFrames : 64U) ||
        (bSync && manifest.m_u64FrameCount % ai::kAiFrozenSyncCameraCount != 0)) {
        strMessage = "证据清单基本字段非法";
        return false;
    }
    std::uint64_t u64Episode = 0;
    if (!parseEpisodeIndex(manifest.m_strEpisodeId, u64Episode)) {
        strMessage = "证据清单 episode 非法";
        return false;
    }
    const Json &jsWindow = jsManifest["window"];
    if (!exactKeys(jsWindow, {"start_us", "end_us"}) ||
        !readUint64(jsWindow, "start_us", manifest.m_u64StartUs) ||
        !readUint64(jsWindow, "end_us", manifest.m_u64EndUs) ||
        manifest.m_u64StartUs >= manifest.m_u64EndUs) {
        strMessage = "证据清单 window 非法";
        return false;
    }
    const Json &jsSource = jsManifest["source"];
    if (!exactKeys(jsSource, {"package_id", "version", "manifest_digest"}) ||
        !readString(jsSource, "package_id", manifest.m_source.m_strPackageId) ||
        !isBoundedPackage(manifest.m_source.m_strPackageId) ||
        !readUint64(jsSource, "version", manifest.m_source.m_u64Version) ||
        manifest.m_source.m_u64Version == 0 ||
        !readString(jsSource, "manifest_digest", manifest.m_source.m_strManifestDigest) ||
        !ai::isAiStoreDigest(manifest.m_source.m_strManifestDigest)) {
        strMessage = "证据清单 source 非法";
        return false;
    }
    const Json &jsPreview = jsManifest["preview"];
    if (!exactKeys(jsPreview, {"package_id", "version", "manifest_digest"}) ||
        !readString(jsPreview, "package_id", manifest.m_strPreviewPackageId) ||
        !isBoundedPackage(manifest.m_strPreviewPackageId) ||
        !readUint64(jsPreview, "version", manifest.m_u64PreviewVersion) ||
        manifest.m_u64PreviewVersion == 0 ||
        !readString(jsPreview, "manifest_digest", manifest.m_strPreviewManifestDigest) ||
        !ai::isAiStoreDigest(manifest.m_strPreviewManifestDigest)) {
        strMessage = "证据清单 preview 非法";
        return false;
    }
    const Json &jsIndex = jsManifest["preview_index"];
    if (!exactKeys(jsIndex, {"blob_id", "sha256"}) ||
        !readString(jsIndex, "blob_id", manifest.m_strIndexBlobId) ||
        !isBlobIdText(manifest.m_strIndexBlobId) ||
        !readString(jsIndex, "sha256", manifest.m_strIndexSha256) ||
        !ai::isAiStoreDigest(manifest.m_strIndexSha256)) {
        strMessage = "证据清单 preview_index 非法";
        return false;
    }
    if (bSync) {
        const Json &jsCameras = jsManifest["cameras"];
        if (!jsCameras.is_array() ||
            jsCameras.size() != ai::kAiFrozenSyncCameraCount) {
            strMessage = "证据清单 cameras 数量非法";
            return false;
        }
        std::set<std::string> setKeys;
        for (const Json &jsCamera : jsCameras) {
            if (!exactKeys(jsCamera, {"camera_key", "preview_blob_id", "preview_sha256"})) {
                strMessage = "证据清单 cameras 字段非法";
                return false;
            }
            ai::AiFrozenCameraRef camera;
            if (!readString(jsCamera, "camera_key", camera.m_strCameraKey) ||
                !isBoundedProject(camera.m_strCameraKey) ||
                !setKeys.insert(camera.m_strCameraKey).second ||
                !readString(jsCamera, "preview_blob_id", camera.m_strPreviewBlobId) ||
                !isBlobIdText(camera.m_strPreviewBlobId) ||
                !readString(jsCamera, "preview_sha256", camera.m_strPreviewSha256) ||
                !ai::isAiStoreDigest(camera.m_strPreviewSha256)) {
                strMessage = "证据清单 cameras 值非法";
                return false;
            }
            manifest.m_vCameras.push_back(std::move(camera));
        }
    } else {
        const Json &jsCamera = jsManifest["camera"];
        if (!exactKeys(jsCamera, {"camera_key", "preview_blob_id", "preview_sha256"}) ||
            !readString(jsCamera, "camera_key", manifest.m_strCameraKey) ||
            !isBoundedProject(manifest.m_strCameraKey) ||
            !readString(jsCamera, "preview_blob_id", manifest.m_strCameraBlobId) ||
            !isBlobIdText(manifest.m_strCameraBlobId) ||
            !readString(jsCamera, "preview_sha256", manifest.m_strCameraSha256) ||
            !ai::isAiStoreDigest(manifest.m_strCameraSha256)) {
            strMessage = "证据清单 camera 非法";
            return false;
        }
    }
    const Json &jsFrames = jsManifest["frames"];
    if (!jsFrames.is_array() || jsFrames.size() != manifest.m_u64FrameCount) {
        strMessage = "证据清单 frames 数量非法";
        return false;
    }
    std::vector<std::string> vIds;
    for (std::size_t nIndex = 0; nIndex < jsFrames.size(); ++nIndex) {
        const Json &jsFrame = jsFrames[nIndex];
        std::vector<std::string> vFrameKeys = {
            "evidence_id", "part_ordinal", "source_frame_index", "source_time_us",
            "media_pts_us", "jpeg_sha256", "width", "height"};
        if (bSync) {
            vFrameKeys.push_back("camera_key");
            vFrameKeys.push_back("sample_time_us");
        }
        if (!exactKeys(jsFrame, vFrameKeys)) {
            strMessage = "证据清单 frame 字段非法";
            return false;
        }
        EvidenceFrame frame;
        if (!readString(jsFrame, "evidence_id", frame.m_strEvidenceId) ||
            !ai::isAiStoreId(frame.m_strEvidenceId) ||
            !readUint64(jsFrame, "part_ordinal", frame.m_u64PartOrdinal) ||
            frame.m_u64PartOrdinal != nIndex + 1 ||
            !readUint64(jsFrame, "source_frame_index", frame.m_u64SourceFrameIndex) ||
            !readUint64(jsFrame, "source_time_us", frame.m_u64SourceTimeUs) ||
            !readUint64(jsFrame, "media_pts_us", frame.m_u64MediaPtsUs) ||
            !readString(jsFrame, "jpeg_sha256", frame.m_strJpegSha256) ||
            !ai::isAiStoreDigest(frame.m_strJpegSha256) ||
            !readUint64(jsFrame, "width", frame.m_u64Width) ||
            !readUint64(jsFrame, "height", frame.m_u64Height) ||
            frame.m_u64Width == 0 || frame.m_u64Height == 0 ||
            frame.m_u64SourceTimeUs < manifest.m_u64StartUs ||
            frame.m_u64SourceTimeUs >= manifest.m_u64EndUs) {
            strMessage = "证据清单 frame 值非法";
            return false;
        }
        if (bSync) {
            if (!readString(jsFrame, "camera_key", frame.m_strCameraKey) ||
                !isBoundedProject(frame.m_strCameraKey) ||
                !readUint64(jsFrame, "sample_time_us", frame.m_u64SampleTimeUs)) {
                strMessage = "证据清单同步 frame 值非法";
                return false;
            }
        }
        if (std::find(vIds.begin(), vIds.end(), frame.m_strEvidenceId) != vIds.end()) {
            strMessage = "证据清单 evidence_id 重复";
            return false;
        }
        vIds.push_back(frame.m_strEvidenceId);
        manifest.m_vFrames.push_back(std::move(frame));
    }
    return true;
}

bool verifyEvidenceManifest(MetaState &meta, const ai::AiTaskSnapshot &task,
                            const EvidenceManifest &manifest, std::string &strCode,
                            std::string &strMessage) {
    std::uint64_t u64EpisodeIndex = 0;
    if (!parseEpisodeIndex(task.m_strEpisodeId, u64EpisodeIndex) ||
        manifest.m_strTaskId != task.m_strTaskId ||
        manifest.m_eKind != task.m_eKind ||
        manifest.m_strEpisodeId != task.m_strEpisodeId ||
        manifest.m_u64StartUs != task.m_u64StartUs ||
        manifest.m_u64EndUs != task.m_u64EndUs ||
        !(manifest.m_source == task.m_source)) {
        strCode = "ai_stale";
        strMessage = "证据清单任务/窗口/source 与冻结身份不一致";
        return false;
    }
    if ((task.m_eKind == ai::AiTaskKind::kAnnotationCandidate &&
         manifest.m_strPromptTaskKind != ai::aiTaskKindCode(task.m_eKind)) ||
        (task.m_eKind == ai::AiTaskKind::kQcAdvisory &&
         manifest.m_strPromptTaskKind != "QC_SEGMENT_REVIEW")) {
        strCode = "ai_stale";
        strMessage = "证据清单 prompt_task_kind 不一致";
        return false;
    }

    if (!verifyCurrentWorkspacePreview(
            meta, task.m_strProjectId, task.m_source.m_strPackageId,
            manifest.m_strPreviewPackageId, manifest.m_u64PreviewVersion,
            manifest.m_strPreviewManifestDigest, manifest.m_strIndexBlobId,
            manifest.m_strIndexSha256, strCode, strMessage)) {
        return false;
    }
    const bool bSyncTask =
        task.m_optFrozenDescriptor.has_value() &&
        ai::aiFrozenDescriptorIsSync(*task.m_optFrozenDescriptor);
    if (bSyncTask != (manifest.m_u64SchemaVersion == 2)) {
        strCode = "ai_stale";
        strMessage = "证据清单 schema 与任务冻结形状不一致";
        return false;
    }
    if (bSyncTask) {
        for (const ai::AiFrozenCameraRef &camera : manifest.m_vCameras) {
            const auto optCameraObject = meta.getObject(camera.m_strPreviewBlobId);
            if (!optCameraObject.has_value() ||
                optCameraObject->m_strTenant != task.m_strProjectId ||
                optCameraObject->m_eState != ObjectState::kCommitted ||
                optCameraObject->m_strSha256 != camera.m_strPreviewSha256) {
                strCode = "ai_stale";
                strMessage = "证据清单 cameras 对象已变化";
                return false;
            }
        }
    } else {
        const auto optCameraObject = meta.getObject(manifest.m_strCameraBlobId);
        if (!optCameraObject.has_value() ||
            optCameraObject->m_strTenant != task.m_strProjectId ||
            optCameraObject->m_eState != ObjectState::kCommitted ||
            optCameraObject->m_strSha256 != manifest.m_strCameraSha256) {
            strCode = "ai_stale";
            strMessage = "证据清单 camera 对象已变化";
            return false;
        }
    }
    // 冻结描述符任务：证据必须与该任务创建时冻结的同一预览/索引/相机逐字一致，
    // 不接受“同项目任意 committed Blob”。旧任务无描述符时保持原语义。
    if (task.m_optFrozenDescriptor.has_value()) {
        const ai::AiFrozenExecutionDescriptor &d = *task.m_optFrozenDescriptor;
        if (manifest.m_strPreviewPackageId != d.m_preview.m_strPackageId ||
            manifest.m_u64PreviewVersion != d.m_preview.m_u64Version ||
            manifest.m_strPreviewManifestDigest != d.m_preview.m_strManifestDigest ||
            manifest.m_strIndexBlobId != d.m_previewIndex.m_strBlobId ||
            manifest.m_strIndexSha256 != d.m_previewIndex.m_strSha256) {
            strCode = "ai_stale";
            strMessage = "证据清单与冻结执行描述符不一致";
            return false;
        }
        if (bSyncTask) {
            if (manifest.m_vCameras != d.m_vCameras) {
                strCode = "ai_stale";
                strMessage = "证据清单 cameras 与授权顺序/身份不一致";
                return false;
            }
        } else if (manifest.m_strCameraKey != d.m_camera.m_strCameraKey ||
                   manifest.m_strCameraBlobId != d.m_camera.m_strPreviewBlobId ||
                   manifest.m_strCameraSha256 != d.m_camera.m_strPreviewSha256) {
            strCode = "ai_stale";
            strMessage = "证据清单与冻结执行描述符不一致";
            return false;
        }
    }
    if (bSyncTask) {
        const ai::AiFrozenExecutionDescriptor &d = *task.m_optFrozenDescriptor;
        if (manifest.m_vFrames.size() != manifest.m_u64FrameCount ||
            manifest.m_vFrames.size() % ai::kAiFrozenSyncCameraCount != 0 ||
            manifest.m_vFrames.size() > ai::kAiFrozenSyncEvidenceMaxFrames) {
            strCode = "ai_stale";
            strMessage = "同步证据帧数必须为三的倍数且有界";
            return false;
        }
        std::vector<std::uint64_t> vSampleTimes;
        for (std::size_t nIndex = 0; nIndex < manifest.m_vFrames.size(); ++nIndex) {
            const EvidenceFrame &frame = manifest.m_vFrames[nIndex];
            const std::size_t nCameraIndex = nIndex % ai::kAiFrozenSyncCameraCount;
            if (frame.m_strCameraKey != d.m_vCameras[nCameraIndex].m_strCameraKey) {
                strCode = "ai_stale";
                strMessage = "同步证据帧未按授权相机顺序排列";
                return false;
            }
            if (nCameraIndex == 0) {
                vSampleTimes.push_back(frame.m_u64SampleTimeUs);
            } else if (frame.m_u64SampleTimeUs != vSampleTimes.back()) {
                strCode = "ai_stale";
                strMessage = "同步证据三元组 sample_time_us 不一致";
                return false;
            }
            if (frame.m_u64SourceTimeUs > frame.m_u64SampleTimeUs
                    ? frame.m_u64SourceTimeUs - frame.m_u64SampleTimeUs
                          > ai::kAiFrozenSyncMaxTimeSkewUs
                    : frame.m_u64SampleTimeUs - frame.m_u64SourceTimeUs
                          > ai::kAiFrozenSyncMaxTimeSkewUs) {
                strCode = "ai_stale";
                strMessage = "同步证据源时间偏离目标采样超过 50ms";
                return false;
            }
            if (frame.m_u64MediaPtsUs > frame.m_u64SourceTimeUs
                    ? frame.m_u64MediaPtsUs - frame.m_u64SourceTimeUs
                          > ai::kAiFrozenSyncMaxTimeSkewUs
                    : frame.m_u64SourceTimeUs - frame.m_u64MediaPtsUs
                          > ai::kAiFrozenSyncMaxTimeSkewUs) {
                strCode = "ai_stale";
                strMessage = "同步证据媒体 PTS 偏离共享源时间超过 50ms";
                return false;
            }
        }
        for (std::size_t nTriplet = 0; nTriplet < vSampleTimes.size(); ++nTriplet) {
            const std::size_t nBase = nTriplet * ai::kAiFrozenSyncCameraCount;
            std::uint64_t u64Min = manifest.m_vFrames[nBase].m_u64SourceTimeUs;
            std::uint64_t u64Max = u64Min;
            std::uint64_t u64MediaMin = manifest.m_vFrames[nBase].m_u64MediaPtsUs;
            std::uint64_t u64MediaMax = u64MediaMin;
            for (std::size_t nCamera = 1; nCamera < ai::kAiFrozenSyncCameraCount;
                 ++nCamera) {
                const std::uint64_t u64Value =
                    manifest.m_vFrames[nBase + nCamera].m_u64SourceTimeUs;
                u64Min = std::min(u64Min, u64Value);
                u64Max = std::max(u64Max, u64Value);
                const std::uint64_t u64MediaValue =
                    manifest.m_vFrames[nBase + nCamera].m_u64MediaPtsUs;
                u64MediaMin = std::min(u64MediaMin, u64MediaValue);
                u64MediaMax = std::max(u64MediaMax, u64MediaValue);
            }
            if (u64Max - u64Min > ai::kAiFrozenSyncMaxTimeSkewUs) {
                strCode = "ai_stale";
                strMessage = "同步证据三元组内源时间差超过 50ms";
                return false;
            }
            if (u64MediaMax - u64MediaMin > ai::kAiFrozenSyncMaxTimeSkewUs) {
                strCode = "ai_stale";
                strMessage = "同步证据三元组内媒体 PTS 差超过 50ms";
                return false;
            }
            if (nTriplet > 0 && vSampleTimes[nTriplet] <= vSampleTimes[nTriplet - 1]) {
                strCode = "ai_stale";
                strMessage = "同步证据采样时间必须严格递增";
                return false;
            }
        }
        // 证据必须真正覆盖每个冻结 segment，而不仅是三路相机都存在：
        // interval 需要至少一个采样点落在 [start,end)；point 需要采样点等于其时刻。
        for (const ai::AiFrozenQcSegment &segment : d.m_vQcSegments) {
            const bool bCovered = std::any_of(
                vSampleTimes.begin(), vSampleTimes.end(),
                [&segment](std::uint64_t u64SampleUs) {
                    if (segment.m_strKind == "point") {
                        return u64SampleUs == segment.m_u64StartUs;
                    }
                    return u64SampleUs >= segment.m_u64StartUs &&
                           u64SampleUs < segment.m_u64EndUs;
                });
            if (!bCovered) {
                strCode = "ai_stale";
                strMessage = "同步证据采样未覆盖全部冻结 segment";
                return false;
            }
        }
    }
    return true;
}

bool buildAnnotationResultContext(MetaState &meta, const ai::AiTaskSnapshot &task,
                                  const EvidenceManifest &manifest,
                                  ai::AiResultFrozenContext &context,
                                  std::map<std::string, std::string> &mapLabelNames,
                                  std::string &strCode, std::string &strMessage) {
    if (!verifyEvidenceManifest(meta, task, manifest, strCode, strMessage)) {
        return false;
    }
    const auto optLabels =
        meta.getGeneric(MetaState::cfMeta(), keyAnnotationLabels(task.m_strProjectId));
    if (!optLabels.has_value()) {
        strCode = "ai_stale";
        strMessage = "冻结标签集不存在";
        return false;
    }
    const auto optDecoded = decodeAnnotationLabels(*optLabels);
    if (!optDecoded.has_value() ||
        optDecoded->m_strProjectId != task.m_strProjectId ||
        optDecoded->m_u64Revision != task.m_target.m_annotation.m_u64LabelRevision) {
        strCode = "ai_stale";
        strMessage = "冻结标签集 revision 已变化";
        return false;
    }
    std::set<std::string> setSeen;
    for (const AnnotationLabel &label : optDecoded->m_vLabels) {
        if (!label.m_bActive) continue;
        if (!ai::isAiStoreId(label.m_strLabelId)) {
            strCode = "ai_stale";
            strMessage = "冻结标签集包含非法标签 ID";
            return false;
        }
        if (!setSeen.insert(label.m_strLabelId).second) continue;
        mapLabelNames[label.m_strLabelId] = label.m_strName;
        context.m_vLabels.push_back(
            ai::AiResultLabel{label.m_strLabelId, "interval"});
        context.m_vLabels.push_back(ai::AiResultLabel{label.m_strLabelId, "point"});
    }
    // 空标签白名单合法：模型可为尚未提升的 clip 标签输出 note-only 候选。
    context.m_eTaskKind = ai::AiResultTaskKind::kAnnotationV1;
    context.m_strTaskId = task.m_strTaskId;
    context.m_strEpisodeId = task.m_strEpisodeId;
    context.m_strWindowId = task.m_strWindowId;
    context.m_u64WindowStartUs = task.m_u64StartUs;
    context.m_u64WindowEndUs = task.m_u64EndUs;
    context.m_vAllowedArms = {"left", "right", "both"};
    context.m_vAllowedLimitations = {"SPARSE_FRAMES", "OCCLUSION", "STATE_UNKNOWN",
                                     "ACTION_UNKNOWN", "TIME_UNCERTAIN"};
    for (const EvidenceFrame &frame : manifest.m_vFrames) {
        ai::AiResultEvidence evidence;
        evidence.m_strEvidenceId = frame.m_strEvidenceId;
        evidence.m_strModality = "frame";
        evidence.m_optTimeUs = frame.m_u64SourceTimeUs;
        Json jsLocator{{"camera_key", frame.m_strCameraKey.empty()
                                          ? manifest.m_strCameraKey
                                          : frame.m_strCameraKey},
                       {"frame_index", frame.m_u64SourceFrameIndex},
                       {"media_pts_us", frame.m_u64MediaPtsUs},
                       {"time_us", frame.m_u64SourceTimeUs}};
        if (!frame.m_strCameraKey.empty()) {
            jsLocator["sample_time_us"] = frame.m_u64SampleTimeUs;
        }
        evidence.m_strLocator = canonicalJson(jsLocator);
        evidence.m_strSha256 = frame.m_strJpegSha256;
        context.m_vEvidence.push_back(std::move(evidence));
    }
    if (context.m_vEvidence.empty()) {
        strCode = "ai_stale";
        strMessage = "证据清单没有可引用证据";
        return false;
    }
    return true;
}

Json buildAnnotationResultProjection(const ai::AiResultValidation &validation,
                                     const ai::AiTaskSnapshot &task,
                                     const std::map<std::string, std::string> &mapLabelNames,
                                     const std::string &strCameraKey,
                                     const ai::AiSourceRef &source,
                                     const std::string &strResultRef) {
    Json jsItems = Json::array();
    for (const ai::AiResultItemProjection &item : validation.m_vItems) {
        const std::string strSuggestionId =
            sha256Hex(canonicalJson(Json{{"kind", ai::aiResultTaskKindCode(
                                                     validation.m_eTaskKind)},
                                         {"ordinal", item.m_nSourceIndex},
                                         {"task_id", task.m_strTaskId},
                                         {"window_id", task.m_strWindowId}}))
                .substr(0, 32);
        const bool bEdgeTruncated =
            !item.m_optStartUs.has_value() || !item.m_optEndUs.has_value() ||
            *item.m_optStartUs == task.m_u64StartUs ||
            *item.m_optEndUs == task.m_u64EndUs;
        const auto iterName = mapLabelNames.find(item.m_strLabelId);
        Json jsEvidenceRefs = Json::array();
        for (const std::string &strEvidenceId : item.m_vEvidenceIds) {
            const auto iterEvidence =
                validation.m_mapReferencedEvidence.find(strEvidenceId);
            if (iterEvidence == validation.m_mapReferencedEvidence.end()) continue;
            const ai::AiResultEvidenceProjection &evidence = iterEvidence->second;
            std::string strEvidenceCameraKey = strCameraKey;
            if (evidence.m_strLocator.has_value()) {
                try {
                    const Json jsLocator = parseJsonStrict(*evidence.m_strLocator,
                                                           "evidence locator");
                    strEvidenceCameraKey =
                        jsLocator.value("camera_key", strEvidenceCameraKey);
                } catch (const std::exception &) {
                    strEvidenceCameraKey = strCameraKey;
                }
            }
            Json jsRef{{"evidence_id", evidence.m_strEvidenceId},
                       {"sha256", evidence.m_strSha256},
                       {"locator",
                        evidence.m_strLocator.has_value() ? Json(*evidence.m_strLocator)
                                                          : Json(nullptr)},
                       {"source", Json{{"package_id", source.m_strPackageId},
                                       {"version", source.m_u64Version},
                                       {"manifest_digest", source.m_strManifestDigest},
                                       {"camera_key", strEvidenceCameraKey}}}};
            if (evidence.m_optTimeUs.has_value()) {
                jsRef["time_us"] = *evidence.m_optTimeUs;
            }
            jsEvidenceRefs.push_back(std::move(jsRef));
        }
        jsItems.push_back(
            Json{{"ordinal", item.m_nSourceIndex},
                 {"suggestion_id", strSuggestionId},
                 {"status", "PROPOSED"},
                 {"kind", item.m_strKind},
                 {"label_id", item.m_strLabelId},
                 {"label_name", iterName != mapLabelNames.end() ? Json(iterName->second)
                                                                : Json(nullptr)},
                 {"source", Json{{"task_id", task.m_strTaskId},
                                 {"window_id", task.m_strWindowId},
                                 {"suggestion_id", strSuggestionId},
                                 {"result_ref", strResultRef}}},
                 {"start_us", item.m_optStartUs.has_value() ? Json(*item.m_optStartUs)
                                                            : Json(nullptr)},
                 {"end_us", item.m_optEndUs.has_value() ? Json(*item.m_optEndUs)
                                                        : Json(nullptr)},
                 {"edge_truncated", bEdgeTruncated},
                 {"attrs", Json{{"arm", item.m_strArm.has_value() ? Json(*item.m_strArm)
                                                                  : Json(nullptr)},
                                {"object_id",
                                 item.m_strObjectId.has_value() ? Json(*item.m_strObjectId)
                                                                : Json(nullptr)}}},
                 {"rationale", item.m_strRationale.has_value()
                                   ? Json(*item.m_strRationale)
                                   : Json(nullptr)},
                 {"confidence", item.m_optConfidence.has_value()
                                    ? Json(*item.m_optConfidence)
                                    : Json(nullptr)},
                 {"evidence_refs", std::move(jsEvidenceRefs)}});
        // 缺省不写 note：旧结果投影字节保持不变；导入侧把缺省视作空 note。
        if (item.m_strNote.has_value()) {
            jsItems.back()["note"] = *item.m_strNote;
        }
    }
    return jsItems;
}

bool validateAnnotationSuccessResult(MetaState &meta, const ai::AiTaskSnapshot &task,
                                     const Json &jsAnchor,
                                     const Json &jsResult,
                                     ai::AiResultValidation &validation,
                                     std::map<std::string, std::string> &mapLabelNames,
                                     EvidenceManifest &manifest, std::string &strCode,
                                     std::string &strMessage) {
    std::string strParseMessage;
    if (!parseEvidenceManifest(jsAnchor, manifest, strParseMessage)) {
        strCode = "ai_stale";
        strMessage = strParseMessage;
        return false;
    }
    ai::AiResultFrozenContext context;
    if (!buildAnnotationResultContext(meta, task, manifest, context, mapLabelNames,
                                      strCode, strMessage)) {
        return false;
    }
    validation = ai::validateAiResult(jsResult, context);
    if (validation.m_eStatus != ai::AiResultStatus::kOk) {
        strCode = validation.m_strCode;
        strMessage = validation.m_strMessage;
        return false;
    }
    return true;
}

bool buildQcResultContext(MetaState &meta, const ai::AiTaskSnapshot &task,
                          const EvidenceManifest &manifest,
                          ai::AiResultFrozenContext &context, std::string &strCode,
                          std::string &strMessage) {
    if (task.m_eKind != ai::AiTaskKind::kQcAdvisory || task.m_vQcSegments.empty()) {
        strCode = "ai_result_semantics_unavailable";
        strMessage = "QC 成功结果尚未开放";
        return false;
    }
    if (task.m_strQcAnnotationSha256 !=
        task.m_target.m_quality.m_strAnnotationDigest) {
        strCode = "ai_stale";
        strMessage = "QC 标注工件摘要与冻结目标不一致";
        return false;
    }
    const ai::AiTaskInputResult verified = ai::verifyAiQcAnnotationRef(
        meta, task.m_strProjectId, task.m_source, task.m_strQcAnnotationPath,
        task.m_strQcAnnotationBlobId, task.m_strQcAnnotationSha256);
    if (verified.m_eStatus != ai::AiTaskInputStatus::kOk) {
        strCode = verified.m_eStatus == ai::AiTaskInputStatus::kUnavailable
                      ? "database_unavailable"
                      : "ai_stale";
        strMessage = verified.m_strMessage;
        return false;
    }
    context.m_eTaskKind = ai::AiResultTaskKind::kQcSegmentReviewV2;
    context.m_strTaskId = task.m_strTaskId;
    context.m_strEpisodeId = task.m_strEpisodeId;
    context.m_strWindowId = task.m_strWindowId;
    context.m_u64WindowStartUs = task.m_u64StartUs;
    context.m_u64WindowEndUs = task.m_u64EndUs;
    context.m_vAllowedArms = {"left", "right", "both"};
    context.m_vAllowedLimitations = {"SPARSE_FRAMES", "OCCLUSION", "STATE_UNKNOWN",
                                     "ACTION_UNKNOWN", "TIME_UNCERTAIN"};
    for (const ai::AiQcSegment &segment : task.m_vQcSegments) {
        if (segment.m_u64StartUs < task.m_u64StartUs ||
            segment.m_u64EndUs > task.m_u64EndUs ||
            segment.m_u64StartUs > segment.m_u64EndUs) {
            strCode = "ai_stale";
            strMessage = "冻结 QC segment 边界已失效";
            return false;
        }
        context.m_vExpectedEventIds.push_back(segment.m_strEventId);
    }
    for (const EvidenceFrame &frame : manifest.m_vFrames) {
        ai::AiResultEvidence evidence;
        evidence.m_strEvidenceId = frame.m_strEvidenceId;
        evidence.m_strModality = "frame";
        evidence.m_optTimeUs = frame.m_u64SourceTimeUs;
        Json jsLocator{{"camera_key", frame.m_strCameraKey.empty()
                                          ? manifest.m_strCameraKey
                                          : frame.m_strCameraKey},
                       {"frame_index", frame.m_u64SourceFrameIndex},
                       {"media_pts_us", frame.m_u64MediaPtsUs},
                       {"time_us", frame.m_u64SourceTimeUs}};
        if (!frame.m_strCameraKey.empty()) {
            jsLocator["sample_time_us"] = frame.m_u64SampleTimeUs;
        }
        evidence.m_strLocator = canonicalJson(jsLocator);
        evidence.m_strSha256 = frame.m_strJpegSha256;
        context.m_vEvidence.push_back(std::move(evidence));
    }
    if (context.m_vEvidence.empty()) {
        strCode = "ai_stale";
        strMessage = "证据清单没有可引用证据";
        return false;
    }
    return true;
}

bool validateQcSuccessResult(MetaState &meta, const ai::AiTaskSnapshot &task,
                             const Json &jsAnchor, const Json &jsResult,
                             ai::AiResultValidation &validation,
                             EvidenceManifest &manifest, std::string &strCode,
                             std::string &strMessage) {
    std::string strParseMessage;
    if (!parseEvidenceManifest(jsAnchor, manifest, strParseMessage)) {
        strCode = "ai_stale";
        strMessage = strParseMessage;
        return false;
    }
    if (!verifyEvidenceManifest(meta, task, manifest, strCode, strMessage)) {
        return false;
    }
    ai::AiResultFrozenContext context;
    if (!buildQcResultContext(meta, task, manifest, context, strCode, strMessage)) {
        return false;
    }
    validation = ai::validateAiResult(jsResult, context);
    if (validation.m_eStatus != ai::AiResultStatus::kOk) {
        strCode = validation.m_strCode;
        strMessage = validation.m_strMessage;
        return false;
    }
    return true;
}

Json buildQcResultProjection(const ai::AiResultValidation &validation,
                             const ai::AiTaskSnapshot &task,
                             const std::string &strCameraKey,
                             const ai::AiSourceRef &source,
                             const std::string &strResultRef) {
    std::map<std::string, const ai::AiQcSegment *> mapSegments;
    for (const ai::AiQcSegment &segment : task.m_vQcSegments) {
        mapSegments[segment.m_strEventId] = &segment;
    }
    Json jsItems = Json::array();
    for (const ai::AiResultItemProjection &item : validation.m_vItems) {
        const std::string strFindingId =
            sha256Hex(canonicalJson(Json{{"kind", ai::aiResultTaskKindCode(
                                                     validation.m_eTaskKind)},
                                         {"ordinal", item.m_nSourceIndex},
                                         {"task_id", task.m_strTaskId},
                                         {"window_id", task.m_strWindowId}}))
                .substr(0, 32);
        const auto iterSegment = mapSegments.find(item.m_strEventId);
        Json jsEvidenceRefs = Json::array();
        for (const std::string &strEvidenceId : item.m_vEvidenceIds) {
            const auto iterEvidence =
                validation.m_mapReferencedEvidence.find(strEvidenceId);
            if (iterEvidence == validation.m_mapReferencedEvidence.end()) continue;
            const ai::AiResultEvidenceProjection &evidence = iterEvidence->second;
            std::string strEvidenceCameraKey = strCameraKey;
            if (evidence.m_strLocator.has_value()) {
                try {
                    const Json jsLocator = parseJsonStrict(*evidence.m_strLocator,
                                                           "evidence locator");
                    strEvidenceCameraKey =
                        jsLocator.value("camera_key", strEvidenceCameraKey);
                } catch (const std::exception &) {
                    strEvidenceCameraKey = strCameraKey;
                }
            }
            Json jsRef{{"evidence_id", evidence.m_strEvidenceId},
                       {"sha256", evidence.m_strSha256},
                       {"locator",
                        evidence.m_strLocator.has_value() ? Json(*evidence.m_strLocator)
                                                          : Json(nullptr)},
                       {"source", Json{{"package_id", source.m_strPackageId},
                                       {"version", source.m_u64Version},
                                       {"manifest_digest", source.m_strManifestDigest},
                                       {"camera_key", strEvidenceCameraKey}}}};
            if (evidence.m_optTimeUs.has_value()) {
                jsRef["time_us"] = *evidence.m_optTimeUs;
            }
            jsEvidenceRefs.push_back(std::move(jsRef));
        }
        jsItems.push_back(
            Json{{"ordinal", item.m_nSourceIndex},
                 {"finding_id", strFindingId},
                 {"event_id", item.m_strEventId},
                 {"status", item.m_strStatus},
                 {"conclusion", item.m_strConclusion},
                 {"recommendation", item.m_strRecommendation.has_value()
                                        ? Json(*item.m_strRecommendation)
                                        : Json(nullptr)},
                 {"confidence", item.m_optConfidence.has_value()
                                    ? Json(*item.m_optConfidence)
                                    : Json(nullptr)},
                 {"start_us", iterSegment != mapSegments.end()
                                  ? Json(iterSegment->second->m_u64StartUs)
                                  : Json(nullptr)},
                 {"end_us", iterSegment != mapSegments.end()
                                ? Json(iterSegment->second->m_u64EndUs)
                                : Json(nullptr)},
                 {"source", Json{{"task_id", task.m_strTaskId},
                                 {"window_id", task.m_strWindowId},
                                 {"suggestion_id", strFindingId},
                                 {"result_ref", strResultRef}}},
                 {"evidence_refs", std::move(jsEvidenceRefs)}});
    }
    return jsItems;
}

bool parseWindowOutcome(const std::string &strValue, ai::AiWindowOutcome &eOutcome) {
    if (strValue == "SUCCEEDED") {
        eOutcome = ai::AiWindowOutcome::kSucceeded;
        return true;
    }
    if (strValue == "RETRYABLE") {
        eOutcome = ai::AiWindowOutcome::kRetryable;
        return true;
    }
    if (strValue == "INVALID") {
        eOutcome = ai::AiWindowOutcome::kInvalid;
        return true;
    }
    if (strValue == "MISSING") {
        eOutcome = ai::AiWindowOutcome::kMissing;
        return true;
    }
    return false;
}

bool isKnownResultErrorCode(const std::string &strCode) {
    static const std::vector<std::string> s_vAllowed = {
        "ai_transport_error", "ai_timeout", "ai_http_408", "ai_http_429",
        "ai_http_5xx", "ai_budget_exceeded", "ai_unknown_cost", "ai_invalid_result",
        "ai_missing_input", "ai_worker_aborted"};
    return std::find(s_vAllowed.begin(), s_vAllowed.end(), strCode) != s_vAllowed.end();
}

ai::AiWindowState windowStateForOutcome(ai::AiWindowOutcome eOutcome) {
    switch (eOutcome) {
        case ai::AiWindowOutcome::kRetryable:
            return ai::AiWindowState::kRetryable;
        case ai::AiWindowOutcome::kInvalid:
            return ai::AiWindowState::kInvalid;
        case ai::AiWindowOutcome::kMissing:
            return ai::AiWindowState::kMissing;
        case ai::AiWindowOutcome::kSucceeded:
            return ai::AiWindowState::kSucceeded;
    }
    return ai::AiWindowState::kInvalid;
}

bool readCurrentConfig(MetaState &meta, std::uint64_t u64ExpectedRevision,
                       const std::string &strExpectedDigest, Json &jsConfig,
                       std::string &strMessage) {
    const auto optRaw = meta.getGeneric(MetaState::cfMeta(), ai::kOpenAiConfigCurrentKey);
    if (!optRaw.has_value()) {
        strMessage = "OpenAI 配置尚未设置";
        return false;
    }
    try {
        jsConfig = parseJsonStrict(*optRaw, "ai_openai_config");
    } catch (const std::exception &) {
        strMessage = "OpenAI 配置记录损坏";
        return false;
    }
    std::uint64_t u64Revision = 0;
    if (!jsConfig.is_object() || !readUint64(jsConfig, "revision", u64Revision)) {
        strMessage = "OpenAI 配置记录缺少 revision";
        return false;
    }
    if (u64Revision != u64ExpectedRevision ||
        jsonDigest(jsConfig) != strExpectedDigest) {
        strMessage = "OpenAI 配置 revision/digest 已变化";
        return false;
    }
    return true;
}

bool parseEpisodeIndex(const std::string &strValue, std::uint64_t &u64Out) {
    if (strValue.empty() || strValue.size() > 20) return false;
    const auto result =
        std::from_chars(strValue.data(), strValue.data() + strValue.size(), u64Out);
    return result.ec == std::errc() && result.ptr == strValue.data() + strValue.size();
}

std::string aiWorkerKey(const std::string &strProjectId, const std::string &strUserId) {
    return "ai/worker/" + encodeSegment(strProjectId) + "/" + encodeSegment(strUserId);
}

bool readAiWorkerRegistration(MetaState &meta, const std::string &strProjectId,
                              const std::string &strUserId,
                              const std::string &strSessionDigest) {
    const auto optRaw = meta.getGeneric(MetaState::cfMeta(),
                                        aiWorkerKey(strProjectId, strUserId));
    if (!optRaw.has_value()) return false;
    try {
        const Json jsWorker = parseJsonStrict(*optRaw, "ai worker registration");
        return jsWorker.value("schema", std::string()) == "sp_ai_worker_v1" &&
               jsWorker.value("project_id", std::string()) == strProjectId &&
               jsWorker.value("user_id", std::string()) == strUserId &&
               jsWorker.value("session_digest", std::string()) == strSessionDigest &&
               jsWorker.value("enabled", false);
    } catch (const std::exception &) {
        return false;
    }
}

bool verifyFrozenTaskContext(MetaState &meta, const ai::AiTaskSnapshot &task,
                             std::string &strCode, std::string &strMessage) {
    std::uint64_t u64EpisodeIndex = 0;
    if (!parseEpisodeIndex(task.m_strEpisodeId, u64EpisodeIndex)) {
        strCode = "ai_stale";
        strMessage = "冻结 episode 索引不可解析";
        return false;
    }
    const auto optConfig = meta.getGeneric(MetaState::cfMeta(), ai::kOpenAiConfigCurrentKey);
    if (!optConfig.has_value()) {
        strCode = "ai_stale";
        strMessage = "OpenAI 配置已不存在";
        return false;
    }
    Json jsConfig;
    try {
        jsConfig = parseJsonStrict(*optConfig, "ai config");
    } catch (const std::exception &) {
        strCode = "database_unavailable";
        strMessage = "OpenAI 配置损坏";
        return false;
    }
    std::uint64_t u64Revision = 0;
    if (!readUint64(jsConfig, "revision", u64Revision) ||
        u64Revision != task.m_u64ModelProfileRevision ||
        jsonDigest(jsConfig) != task.m_strServiceConfigDigest) {
        strCode = "ai_stale";
        strMessage = "冻结配置 revision/digest 已变化";
        return false;
    }

    const auto optSourcePackage = meta.getPackageMeta(task.m_source.m_strPackageId);
    const auto optSource = meta.getPackageVersion(task.m_source.m_strPackageId,
                                                  task.m_source.m_u64Version);
    if (!optSourcePackage.has_value() || !optSource.has_value()) {
        strCode = "ai_stale";
        strMessage = "冻结源版本不存在";
        return false;
    }
    VersionStore sourceVersion;
    try {
        if (packageFromJson(*optSourcePackage).m_strProjectId != task.m_strProjectId) {
            strCode = "ai_stale";
            strMessage = "冻结源版本不属于项目";
            return false;
        }
        sourceVersion = versionFromJson(*optSource);
    } catch (const std::exception &) {
        strCode = "database_unavailable";
        strMessage = "冻结源版本损坏";
        return false;
    }
    if (sourceVersion.m_strManifestDigest != task.m_source.m_strManifestDigest ||
        sourceVersion.m_strState != "PUBLISHED" ||
        sourceVersion.m_strDeletedAt.has_value()) {
        strCode = "ai_stale";
        strMessage = "冻结源版本已变化";
        return false;
    }

    // 本地不可变 VFR 预览重绑后，仍处于可领取状态的旧预览冻结任务不得把旧证据
    // 当作当前证据。已领取/终结任务不走这里的新规则（见 store 的 replay/lease
    // 状态判定），避免历史 cv27..cv37 命令在重绑后重放被误判。
    if (task.m_eState == ai::AiTaskState::kQueued &&
        !verifyFrozenPreviewBinding(meta, task, strCode, strMessage)) {
        return false;
    }

    if (task.m_eKind == ai::AiTaskKind::kQcAdvisory) {
        const ai::AiQcRef &ref = task.m_target.m_quality.m_qcRef;
        const auto optQcPackage = meta.getPackageMeta(ref.m_strPackageId);
        const auto optQc = meta.getPackageVersion(ref.m_strPackageId, ref.m_u64Version);
        if (!optQcPackage.has_value() || !optQc.has_value()) {
            strCode = "ai_stale";
            strMessage = "冻结 QC 报告版本不存在";
            return false;
        }
        VersionStore qcVersion;
        try {
            if (packageFromJson(*optQcPackage).m_strProjectId != task.m_strProjectId) {
                strCode = "ai_stale";
                strMessage = "冻结 QC 报告版本不属于项目";
                return false;
            }
            qcVersion = versionFromJson(*optQc);
        } catch (const std::exception &) {
            strCode = "database_unavailable";
            strMessage = "冻结 QC 报告版本损坏";
            return false;
        }
        if (qcVersion.m_strManifestDigest != ref.m_strManifestDigest) {
            strCode = "ai_stale";
            strMessage = "冻结 QC 报告版本已变化";
            return false;
        }
        const auto optFlow = meta.getGeneric(
            MetaState::cfMeta(),
            workflow::key(task.m_strProjectId, task.m_source.m_strPackageId,
                          u64EpisodeIndex));
        if (!optFlow.has_value()) {
            strCode = "ai_stale";
            strMessage = "QC 流转已不存在";
            return false;
        }
        try {
            const Json jsFlow = parseJsonStrict(*optFlow, "frozen qc flow");
            const std::string strState = jsFlow.value("state", std::string());
            if ((strState != "AWAITING_REVIEW" && strState != "NEEDS_CONFIRMATION") ||
                jsFlow.value("submission_id", std::string()) !=
                    task.m_target.m_quality.m_strSubmissionId ||
                jsFlow.value("annotation_digest", std::string()) !=
                    task.m_target.m_quality.m_strAnnotationDigest ||
                jsFlow.value("round", uint64_t{0}) != task.m_target.m_quality.m_u64Round) {
                strCode = "ai_stale";
                strMessage = "QC 流转已变化";
                return false;
            }
            const Json jsQcRef = jsFlow.value("qc_ref", Json::object());
            if (jsQcRef.value("package_id", std::string()) !=
                    task.m_target.m_quality.m_qcRef.m_strPackageId ||
                jsQcRef.value("version", uint64_t{0}) !=
                    task.m_target.m_quality.m_qcRef.m_u64Version ||
                jsQcRef.value("annotation_digest", std::string()) !=
                    task.m_target.m_quality.m_qcRef.m_strAnnotationDigest ||
                jsQcRef.value("versions", Json::object())
                        .value("qc_rule_version", std::string()) !=
                    task.m_target.m_quality.m_qcRef.m_strRulesVersion ||
                (!task.m_target.m_quality.m_qcRef.m_strReportSha256.empty() &&
                 jsQcRef.value("report_sha256", std::string()) !=
                     task.m_target.m_quality.m_qcRef.m_strReportSha256)) {
                strCode = "ai_stale";
                strMessage = "当前 QC qc_ref 已变化";
                return false;
            }
        } catch (const std::exception &) {
            strCode = "database_unavailable";
            strMessage = "QC 流转损坏";
            return false;
        }
    } else {
        const auto optLabels = meta.getGeneric(
            MetaState::cfMeta(), keyAnnotationLabels(task.m_strProjectId));
        if (!optLabels.has_value()) {
            strCode = "ai_stale";
            strMessage = "标签集不存在";
            return false;
        }
        const auto optDecoded = decodeAnnotationLabels(*optLabels);
        if (!optDecoded.has_value() ||
            optDecoded->m_u64Revision !=
                task.m_target.m_annotation.m_u64LabelRevision) {
            strCode = "ai_stale";
            strMessage = "标签 revision 已变化";
            return false;
        }
        const auto optFlow = meta.getGeneric(
            MetaState::cfMeta(),
            workflow::key(task.m_strProjectId, task.m_source.m_strPackageId,
                          u64EpisodeIndex));
        const bool bHasBase = task.m_target.m_annotation.m_optBaseSubmissionId.has_value();
        if (bHasBase) {
            if (!optFlow.has_value()) {
                strCode = "ai_stale";
                strMessage = "标注基准流转不存在";
                return false;
            }
            try {
                const Json jsFlow = parseJsonStrict(*optFlow, "frozen annotation flow");
                if (jsFlow.value("submission_id", std::string()) !=
                        *task.m_target.m_annotation.m_optBaseSubmissionId ||
                    jsFlow.value("annotation_digest", std::string()) !=
                        *task.m_target.m_annotation.m_optBaseAnnotationDigest) {
                    strCode = "ai_stale";
                    strMessage = "标注基准已变化";
                    return false;
                }
            } catch (const std::exception &) {
                strCode = "database_unavailable";
                strMessage = "标注基准流转损坏";
                return false;
            }
        } else if (optFlow.has_value()) {
            try {
                const Json jsFlow = parseJsonStrict(*optFlow, "frozen annotation flow");
                if (!jsFlow.value("submission_id", std::string()).empty()) {
                    strCode = "ai_stale";
                    strMessage = "任务无基准但已有正式提交";
                    return false;
                }
            } catch (const std::exception &) {
                strCode = "database_unavailable";
                strMessage = "标注流转损坏";
                return false;
            }
        }
    }
    return true;
}

// 三路同步/单路描述符的相机 Blob 必须在项目内、已提交且摘要逐字匹配；lease/begin/
// result 都以此证明证据只来自冻结范围，而不是同项目任意 committed Blob。
bool verifyFrozenCameraRefs(MetaState &meta, const std::string &strProjectId,
                            const ai::AiFrozenExecutionDescriptor &descriptor,
                            std::string &strCode, std::string &strMessage) {
    auto verifyOne = [&](const ai::AiFrozenCameraRef &camera) {
        const auto optObject = meta.getObject(camera.m_strPreviewBlobId);
        return optObject.has_value() &&
               optObject->m_strTenant == strProjectId &&
               optObject->m_eState == ObjectState::kCommitted &&
               optObject->m_strSha256 == camera.m_strPreviewSha256;
    };
    if (ai::aiFrozenDescriptorIsSync(descriptor)) {
        for (const ai::AiFrozenCameraRef &camera : descriptor.m_vCameras) {
            if (!verifyOne(camera)) {
                strCode = "ai_stale";
                strMessage = "同步相机 Blob 已变化或不在冻结范围";
                return false;
            }
        }
        return true;
    }
    if (!verifyOne(descriptor.m_camera)) {
        strCode = "ai_stale";
        strMessage = "相机 Blob 已变化或不在冻结范围";
        return false;
    }
    return true;
}

bool preflightAiSuccessResult(MetaState &meta, const std::string &strProjectId,
                              const std::string &strTaskId,
                              const std::string &strWindowId, const Json &jsRequest,
                              int &nStatus, std::string &strCode,
                              std::string &strMessage) {
    if (jsRequest.value("outcome", std::string()) != "SUCCEEDED") return true;
    std::uint64_t u64Attempt = 0;
    std::string strLeaseDigest;
    std::string strCallKey;
    std::string strRequestDigest;
    std::string strEvidenceDigest;
    const auto iterResult = jsRequest.find("result");
    if (!readUint64(jsRequest, "attempt", u64Attempt) ||
        !readString(jsRequest, "lease_digest", strLeaseDigest) ||
        !readString(jsRequest, "call_key", strCallKey) ||
        !readString(jsRequest, "request_digest", strRequestDigest) ||
        !readString(jsRequest, "evidence_digest", strEvidenceDigest) ||
        iterResult == jsRequest.end() || !iterResult->is_object()) {
        // 形状问题交给 apply 统一拒绝，入口不重复定义错误码。
        return true;
    }
    ai::MetaStateAiTaskStoreIo io(meta);
    const ai::AiTaskReadResult task = ai::getAiTask(io, strProjectId, strTaskId);
    if (!task.m_bOk || !task.m_bFound) return true;
    if (task.m_task.m_eState == ai::AiTaskState::kSucceeded) return true;
    if (task.m_task.m_strWindowId != strWindowId ||
        task.m_task.m_u64Attempt != u64Attempt) {
        nStatus = 409;
        strCode = "ai_lease_conflict";
        strMessage = "任务/窗口/attempt 不匹配";
        return false;
    }
    const bool bQcTask = task.m_task.m_eKind == ai::AiTaskKind::kQcAdvisory;
    if (bQcTask && task.m_task.m_vQcSegments.empty()) {
        nStatus = 501;
        strCode = "ai_result_semantics_unavailable";
        strMessage = "QC 成功结果尚未开放（缺少冻结 segment）";
        return false;
    }
    std::string strContextCode;
    std::string strContextMessage;
    if (!verifyFrozenTaskContext(meta, task.m_task, strContextCode,
                                 strContextMessage)) {
        if (strContextCode == "database_unavailable") return true;
        nStatus = strContextCode == "ai_stale" ? 409 : 400;
        strCode = strContextCode;
        strMessage = strContextMessage;
        return false;
    }
    const ai::AiWindowCallRead call =
        ai::getAiWindowCall(io, strProjectId, strTaskId, strCallKey);
    if (!call.m_bOk || !call.m_bFound) return true;
    if (call.m_call.m_strRequestDigest != strRequestDigest ||
        call.m_call.m_strEvidenceManifestDigest != strEvidenceDigest) {
        nStatus = 409;
        strCode = "ai_result_conflict";
        strMessage = "结果摘要与已授权 call 不一致";
        return false;
    }
    Json jsAnchor;
    try {
        jsAnchor = parseJsonStrict(call.m_call.m_strEvidenceManifestJson,
                                   "preflight evidence manifest");
    } catch (const std::exception &) {
        return true;
    }
    ai::AiResultValidation validation;
    std::map<std::string, std::string> mapLabelNames;
    EvidenceManifest manifest;
    std::string strValidateCode;
    std::string strValidateMessage;
    const bool bValidated =
        bQcTask ? validateQcSuccessResult(meta, task.m_task, jsAnchor, *iterResult,
                                          validation, manifest, strValidateCode,
                                          strValidateMessage)
                : validateAnnotationSuccessResult(meta, task.m_task, jsAnchor, *iterResult,
                                                  validation, mapLabelNames, manifest,
                                                  strValidateCode, strValidateMessage);
    if (!bValidated) {
        nStatus = 400;
        strCode = strValidateCode;
        strMessage = strValidateMessage;
        return false;
    }
    // The isolated one-camera pilot has no independent separation evidence.
    // Keep this at HTTP admission so it does not reinterpret old Raft results.
    if (bQcTask && task.m_task.m_optFrozenDescriptor.has_value()) {
        const auto &vSegments = task.m_task.m_optFrozenDescriptor->m_vQcSegments;
        for (const auto &item : validation.m_vItems) {
            if (item.m_strStatus != "SUPPORTED") continue;
            const auto iterSegment = std::find_if(vSegments.begin(), vSegments.end(),
                [&item](const ai::AiFrozenQcSegment &segment) {
                    return segment.m_strEventId == item.m_strEventId;
                });
            if (iterSegment != vSegments.end() && iterSegment->m_strLabelId == kPilotLiftLabelId) {
                nStatus = 422;
                strCode = "ai_qc_support_requires_separation_evidence";
                strMessage = "单视角试点无独立离桌证据，不能将提起标注判为支持";
                return false;
            }
        }
    }
    return true;
}

std::string aiAdmissionKey(const std::string &strProjectId) {
    return "ai/admission/" + encodeSegment(strProjectId);
}

std::string aiIsolatedKey(const std::string &strProjectId) {
    return "ai/isolated/" + encodeSegment(strProjectId);
}

// 仅由测试/隔离服务直写的执行闸门；没有 HTTP/管理命令入口，生产不可激活。
bool aiIsolatedEnabled(MetaState &meta, const std::string &strProjectId) {
    const auto optRaw = meta.getGeneric(MetaState::cfMeta(), aiIsolatedKey(strProjectId));
    if (!optRaw.has_value()) return false;
    try {
        const Json jsGate = parseJsonStrict(*optRaw, "ai isolated gate");
        return jsGate.value("schema", std::string()) == "sp_ai_isolated_v1" &&
               jsGate.value("enabled", false);
    } catch (const std::exception &) {
        return false;
    }
}

bool aiAdmissionEnabled(MetaState &meta, const std::string &strProjectId) {
    const auto optRaw = meta.getGeneric(MetaState::cfMeta(), aiAdmissionKey(strProjectId));
    if (!optRaw.has_value()) return false;
    try {
        const Json jsGate = parseJsonStrict(*optRaw, "ai admission gate");
        return jsGate.value("schema", std::string()) == "sp_ai_admission_v1" &&
               jsGate.value("enabled", false) &&
               jsGate.value("fixture", std::string()) == "provisional";
    } catch (const std::exception &) {
        return false;
    }
}

bool readCurrentConfigForAdmission(MetaState &meta, std::uint64_t u64ExpectedRevision,
                                   Json &jsConfig, std::string &strDigest,
                                   std::string &strMessage) {
    const auto optRaw = meta.getGeneric(MetaState::cfMeta(), ai::kOpenAiConfigCurrentKey);
    if (!optRaw.has_value()) {
        strMessage = "OpenAI 配置尚未设置";
        return false;
    }
    try {
        jsConfig = parseJsonStrict(*optRaw, "ai_openai_config");
    } catch (const std::exception &) {
        strMessage = "OpenAI 配置记录损坏";
        return false;
    }
    std::uint64_t u64Revision = 0;
    if (!jsConfig.is_object() || !readUint64(jsConfig, "revision", u64Revision) ||
        u64Revision != u64ExpectedRevision) {
        strMessage = "OpenAI 配置 revision 已变化";
        return false;
    }
    strDigest = jsonDigest(jsConfig);
    return true;
}


std::string requestIntentFingerprint(const std::string &strProjectId,
                                     const std::string &strActor,
                                     ai::AiTaskKind eKind,
                                     const ai::AiSourceRef &source,
                                     std::uint64_t u64EpisodeIndex,
                                     std::uint64_t u64StartUs, std::uint64_t u64EndUs,
                                     std::uint64_t u64ConfigRevision,
                                     const std::vector<std::string> &vModalities) {
    return jsonDigest(Json{{"op", cmd::kAiTaskCreateV1},
                           {"project_id", strProjectId},
                           {"actor_user_id", strActor},
                           {"kind", ai::aiTaskKindCode(eKind)},
                           {"source", ai::aiSourceRefJson(source)},
                           {"episode_index", u64EpisodeIndex},
                           {"start_us", u64StartUs},
                           {"end_us", u64EndUs},
                           {"config_revision", u64ConfigRevision},
                           {"modalities", vModalities}});
}

std::string requestParametersDigest(const ai::AiTaskCreateCommand &command,
                                    std::uint64_t u64ConfigRevision,
                                    const std::string &strConfigDigest,
                                    const std::vector<std::string> &vModalities) {
    return jsonDigest(Json{{"kind", ai::aiTaskKindCode(command.m_eKind)},
                           {"source", ai::aiSourceRefJson(command.m_source)},
                           {"episode_id", command.m_strEpisodeId},
                           {"episode_duration_us", command.m_u64EpisodeDurationUs},
                           {"start_us", command.m_u64StartUs},
                           {"end_us", command.m_u64EndUs},
                           {"target", ai::aiTargetCommandJson(command.m_target)},
                           {"input_manifest_digest", command.m_strInputManifestDigest},
                           {"config_revision", u64ConfigRevision},
                           {"config_digest", strConfigDigest},
                           {"consent_digest", command.m_strConsentDigest},
                           {"modalities", vModalities}});
}

EngineResult translateAiExecutionCommit(const std::optional<std::string> &optResult) {
    if (!optResult.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "执行命令提交失败，请重试"}}}}};
    }
    try {
        const Json jsResult = parseJsonStrict(*optResult, "ai execution result");
        if (jsResult.value("ok", false)) {
            return {200, jsResult.value("response", Json::object())};
        }
        const std::string strCode =
            jsResult.value("code", std::string("ai_execution_failed"));
        int nStatus = 500;
        if (strCode == "invalid_request") nStatus = 400;
        else if (strCode == "ai_invalid_result" || strCode == "ai_result_identity" ||
                 strCode == "ai_result_time" || strCode == "ai_result_label" ||
                 strCode == "ai_result_arm" || strCode == "ai_result_evidence" ||
                 strCode == "ai_result_limit" || strCode == "ai_result_limitations" ||
                 strCode == "ai_result_coverage" || strCode == "ai_result_status" ||
                 strCode == "ai_result_invalid_context")
            nStatus = 400;
        else if (strCode == "forbidden") nStatus = 403;
        else if (strCode == "unauthorized") nStatus = 401;
        else if (strCode == "not_found") nStatus = 404;
        else if (strCode == "ai_lease_conflict" || strCode == "ai_lease_expired" ||
                 strCode == "ai_invalid_state" || strCode == "ai_stale")
            nStatus = 409;
        else if (strCode == "ai_budget_exceeded") nStatus = 429;
        else if (strCode == "ai_result_semantics_unavailable") nStatus = 501;
        else if (strCode == "ai_result_conflict") nStatus = 409;
        else if (strCode == "cluster_version_too_old" ||
                 strCode == "predecessor_conf_in_flight" ||
                 strCode == "database_unavailable" || strCode == "storage_failure")
            nStatus = 503;
        Json jsError = {{"code", strCode},
                        {"message", jsResult.value("message", std::string())}};
        return {nStatus, Json{{"error", std::move(jsError)}}};
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "执行结果不可解析"}}}}};
    }
}

EngineResult translateAiTaskAdmissionCommit(const std::optional<std::string> &optResult,
                                            const char *szAdmission) {
    if (!optResult.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "任务提交失败，请重试"}}}}};
    }
    try {
        const Json jsResult = parseJsonStrict(*optResult, "ai task admission result");
        if (jsResult.value("ok", false)) {
            Json jsBody = jsResult.value("response", Json::object());
            jsBody["admission"] = szAdmission;
            return {201, jsBody};
        }
        const std::string strCode =
            jsResult.value("code", std::string("ai_task_command_failed"));
        int nStatus = 500;
        if (strCode == "invalid_request") nStatus = 400;
        else if (strCode == "forbidden") nStatus = 403;
        else if (strCode == "unauthorized") nStatus = 401;
        else if (strCode == "not_found") nStatus = 404;
        else if (strCode == "idempotency_conflict" || strCode == "ai_stale" ||
                 strCode == "ai_incomplete" || strCode == "ai_revision_conflict" ||
                 strCode == "ai_consent_conflict" || strCode == "ai_disabled" ||
                 strCode == "ai_lease_conflict")
            nStatus = 409;
        else if (strCode == "ai_capacity_exceeded") nStatus = 429;
        else if (strCode == "cluster_version_too_old" ||
                 strCode == "predecessor_conf_in_flight" ||
                 strCode == "database_unavailable" || strCode == "storage_failure")
            nStatus = 503;
        Json jsError = {{"code", strCode},
                        {"message", jsResult.value("message", std::string())}};
        if (jsResult.contains("response") && jsResult["response"].is_object() &&
            !jsResult["response"].empty()) {
            jsError["details"] = jsResult["response"];
        }
        return {nStatus, Json{{"error", std::move(jsError)}}};
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "任务结果不可解析"}}}}};
    }
}

}  // namespace

// 供标注草稿 AI 来源写入（cv30）复用的窄包装：不改变 task/result 的既有判据，只把
// engine_ai_tasks.cpp 内的匿名实现暴露给同一引擎的 engine_annotation.cpp。调用方仍须
// 自行复核任务 kind/窗口/结果身份。
bool verifyAiFrozenTaskContextForImport(MetaState &meta, const ai::AiTaskSnapshot &task,
                                        std::string &strCode, std::string &strMessage) {
    return verifyFrozenTaskContext(meta, task, strCode, strMessage);
}

// 供标注草稿 AI 来源写入复用的 per-project 闸门读取：与隔离执行路径共用同一
// `sp_ai_admission_v1` 夹具语义，不引入用户可调用的激活入口，也不读全局能力开关。
bool aiAdmissionEnabledForImport(MetaState &meta, const std::string &strProjectId) {
    return aiAdmissionEnabled(meta, strProjectId);
}

bool DistributedEngine::aiWorkerIdentityAllowed(const std::string &strProjectId,
                                               const std::string &strUserId,
                                               const std::string &strSessionDigest,
                                               std::int64_t i64NowMs) {
    if (!isBoundedProject(strProjectId) || strUserId.empty() ||
        strSessionDigest.empty() || i64NowMs <= 0) {
        return false;
    }
    // 历史单测夹具：仅当 provisional 闸门存在时才接受旧登记键。
    if (aiAdmissionEnabled(*m_meta, strProjectId)) {
        return readAiWorkerRegistration(*m_meta, strProjectId, strUserId, strSessionDigest);
    }
    // 隔离执行：只在测试/隔离服务的闸门开启时接受真实登记 + program 会话。
    if (!aiIsolatedEnabled(*m_meta, strProjectId)) return false;
    const auto optIndex = m_meta->getGeneric(
        MetaState::cfMeta(), ai::aiWorkerRegistrationUserKey(strProjectId, strUserId));
    if (!optIndex.has_value()) return false;
    const auto optRaw = m_meta->getGeneric(
        MetaState::cfMeta(), ai::aiWorkerRegistrationKey(*optIndex));
    if (!optRaw.has_value()) return false;
    ai::AiWorkerRegistrationRecord record;
    if (!ai::parseAiWorkerRegistrationRecord(*optRaw, record) || !record.m_bEnabled ||
        record.m_strProjectId != strProjectId || record.m_strUserId != strUserId) {
        return false;
    }
    const auto optSessionRaw =
        m_meta->getGeneric(MetaState::cfMeta(), keyWebSession(strSessionDigest));
    if (!optSessionRaw.has_value()) return false;
    const auto optSession = decodeWebSession(*optSessionRaw);
    if (!optSession.has_value() || optSession->m_strKind != "program" ||
        optSession->m_strUserId != strUserId || optSession->m_bRevoked ||
        optSession->i64AbsoluteExpiresMs <= i64NowMs) {
        return false;
    }
    return workflowActorAllowed(strProjectId, strUserId, strSessionDigest, "data.convert",
                                i64NowMs);
}


// ---- 生产标注外发（cv33）：批准绑定与专用身份 ----

bool isProductionCommand(const Json &jsCmd) {
    std::uint64_t u64Cv = 0;
    return readUint64(jsCmd, "cv", u64Cv) && u64Cv == kAiProductionCommandVersion;
}

struct ProductionActivationBinding {
    std::string m_strPolicyDigest;
    std::string m_strAuthorizationGeneration;
};

std::string bindProductionApproval(const std::string &strDigest,
                                   const ProductionActivationBinding &binding) {
    return jsonDigest(Json{{"digest", strDigest}, {"policy_digest", binding.m_strPolicyDigest},
                           {"generation", binding.m_strAuthorizationGeneration}});
}

bool readProductionActivationField(const Json &jsCmd, ProductionActivationBinding &binding) {
    const auto iter = jsCmd.find(kAiProductionActivationField);
    if (iter == jsCmd.end() || !iter->is_object() ||
        !exactKeys(*iter, {"policy_digest", "authorization_generation"})) {
        return false;
    }
    return readString(*iter, "policy_digest", binding.m_strPolicyDigest) &&
           ai::isAiProjectActivationSha256(binding.m_strPolicyDigest) &&
           readString(*iter, "authorization_generation",
                      binding.m_strAuthorizationGeneration) &&
           ai::isCanonicalAiProjectActivationGeneration(
               binding.m_strAuthorizationGeneration);
}

std::string productionBindingKey(const std::string &strProjectId,
                                 const std::string &strTaskId) {
    return std::string(kAiProductionBindingPrefix) + encodeSegment(strProjectId) + "/" +
           strTaskId;
}

bool readProductionBinding(MetaState &meta, const std::string &strProjectId,
                           const std::string &strTaskId,
                           ProductionActivationBinding &binding) {
    const auto optRaw = meta.getGeneric(MetaState::cfMeta(),
                                        productionBindingKey(strProjectId, strTaskId));
    if (!optRaw.has_value()) return false;
    try {
        const Json js = parseJsonStrict(*optRaw, "ai production binding");
        return js.value("schema", std::string()) == kAiProductionBindingSchema &&
               js.value("project_id", std::string()) == strProjectId &&
               js.value("task_id", std::string()) == strTaskId &&
               readString(js, "policy_digest", binding.m_strPolicyDigest) &&
               readString(js, "authorization_generation",
                          binding.m_strAuthorizationGeneration);
    } catch (const std::exception &) {
        return false;
    }
}

Json productionBindingJson(const std::string &strProjectId, const std::string &strTaskId,
                           const ai::AiProjectActivationEvaluation &evaluation) {
    return Json{{"schema", kAiProductionBindingSchema},
                {"project_id", strProjectId},
                {"task_id", strTaskId},
                {"policy_digest", evaluation.m_strPolicyDigest},
                {"authorization_generation",
                 evaluation.m_record.m_strAuthorizationGeneration}};
}

// ---- 生产 QC（cv35）：独立绑定、审核租约与 creator 会话 ----
constexpr char kAiQcActivationField[] = "qc_activation";
constexpr char kAiQcTargetField[] = "qc_target";
constexpr char kAiQcBindingSchema[] = "sp_ai_qc_task_binding_v1";
constexpr char kAiQcBindingPrefix[] = "ai/task-qc/";

bool isQcCommandVersion(const Json &jsCmd) {
    std::uint64_t u64Cv = 0;
    return readUint64(jsCmd, "cv", u64Cv) &&
           (u64Cv == cmd::kAiQcActivationCommandVersion ||
            u64Cv == cmd::kAiQcEpisodeCommandVersion ||
            u64Cv == cmd::kAiQcSyncEpisodeCommandVersion);
}

bool isQcEpisodeCommandVersion(const Json &jsCmd) {
    std::uint64_t u64Cv = 0;
    return readUint64(jsCmd, "cv", u64Cv) &&
           u64Cv == cmd::kAiQcEpisodeCommandVersion;
}

bool isQcSyncEpisodeCommandVersion(const Json &jsCmd) {
    std::uint64_t u64Cv = 0;
    return readUint64(jsCmd, "cv", u64Cv) &&
           u64Cv == cmd::kAiQcSyncEpisodeCommandVersion;
}

struct QcActivationBinding {
    std::string m_strPolicyDigest;
    std::string m_strAuthorizationGeneration;
    std::string m_strLeaseDigest;
    std::string m_strCreatorSessionDigest;
    std::string m_strSubmissionId;
    std::uint64_t m_u64Round = 0;
    std::string m_strAnnotationDigest;
    std::string m_strQcRefSha256;
    /// "segment"（cv35 ≤5s/≤3）、"episode"（cv36 整集）或
    /// "episode_sync"（cv37 三路同步/≤12）。
    std::string m_strScope = ai::kAiProjectActivationQcScopeSegment;
};

bool isEpisodeScope(const std::string &strScope) {
    return strScope == ai::kAiProjectActivationQcScopeEpisode;
}

bool isEpisodeSyncScope(const std::string &strScope) {
    return strScope == ai::kAiProjectActivationQcScopeEpisodeSync;
}

bool isEpisodeLikeScope(const std::string &strScope) {
    return isEpisodeScope(strScope) || isEpisodeSyncScope(strScope);
}

/** @brief 持久 marker scope 必须与当前命令的精确 scope 一致（sync/episode/segment 不互认）。 */
bool qcScopeMatchesCommand(const std::string &strScope, bool bQcSyncEpisode,
                           bool bQcEpisode) {
    if (bQcSyncEpisode) return isEpisodeSyncScope(strScope);
    if (bQcEpisode) return isEpisodeScope(strScope);
    return strScope == ai::kAiProjectActivationQcScopeSegment;
}

/** @brief 授权记录对应的 QC scope；同步记录优先于旧整集。 */
std::string qcPolicyScope(const ai::AiProjectActivationRecord &record) {
    if (ai::aiProjectActivationQcIsSyncPolicy(record)) {
        return ai::kAiProjectActivationQcScopeEpisodeSync;
    }
    return ai::aiProjectActivationQcIsEpisodePolicy(record)
               ? ai::kAiProjectActivationQcScopeEpisode
               : ai::kAiProjectActivationQcScopeSegment;
}

/** @brief lifecycle 命令版本：sync(37) > episode(36) > QC short(35) > annotation prod(33)。 */
std::uint64_t qcExecutionCommandVersion(bool bQcSync, bool bQcEpisode, bool bQcTask,
                                        bool bProduction, std::uint64_t u64Legacy) {
    if (bQcSync) return cmd::kAiQcSyncEpisodeCommandVersion;
    if (bQcEpisode) return cmd::kAiQcEpisodeCommandVersion;
    if (bQcTask && bProduction) return cmd::kAiQcActivationCommandVersion;
    if (bProduction) return kAiProductionCommandVersion;
    return u64Legacy;
}

std::string bindQcApproval(const std::string &strDigest,
                           const QcActivationBinding &binding) {
    Json js{{"digest", strDigest},
            {"policy_digest", binding.m_strPolicyDigest},
            {"generation", binding.m_strAuthorizationGeneration},
            {"lease_digest", binding.m_strLeaseDigest},
            {"creator_session_digest", binding.m_strCreatorSessionDigest},
            {"qc_target",
             Json{{"submission_id", binding.m_strSubmissionId},
                  {"round", binding.m_u64Round},
                  {"annotation_digest", binding.m_strAnnotationDigest},
                  {"qc_ref_sha256", binding.m_strQcRefSha256}}}};
    // cv35 历史同意/幂等字节不含 scope；整段/同步整集才追加该字段。
    if (isEpisodeLikeScope(binding.m_strScope)) js["scope"] = binding.m_strScope;
    return jsonDigest(js);
}

bool readQcActivationField(const Json &jsCmd, QcActivationBinding &binding) {
    const auto iter = jsCmd.find(kAiQcActivationField);
    if (iter == jsCmd.end() || !iter->is_object() ||
        !exactKeys(*iter, {"policy_digest", "authorization_generation"})) {
        return false;
    }
    return readString(*iter, "policy_digest", binding.m_strPolicyDigest) &&
           ai::isAiProjectActivationSha256(binding.m_strPolicyDigest) &&
           readString(*iter, "authorization_generation",
                      binding.m_strAuthorizationGeneration) &&
           ai::isCanonicalAiProjectActivationGeneration(
               binding.m_strAuthorizationGeneration);
}

bool readQcTarget(const Json &jsCmd, QcActivationBinding &binding) {
    const auto iter = jsCmd.find(kAiQcTargetField);
    if (iter == jsCmd.end() || !iter->is_object() ||
        !exactKeys(*iter, {"submission_id", "round", "annotation_digest",
                           "qc_ref_sha256"})) {
        return false;
    }
    return readString(*iter, "submission_id", binding.m_strSubmissionId) &&
           readUint64(*iter, "round", binding.m_u64Round) &&
           readString(*iter, "annotation_digest", binding.m_strAnnotationDigest) &&
           ai::isAiStoreDigest(binding.m_strAnnotationDigest) &&
           readString(*iter, "qc_ref_sha256", binding.m_strQcRefSha256) &&
           ai::isAiStoreDigest(binding.m_strQcRefSha256);
}

std::string qcBindingKey(const std::string &strProjectId, const std::string &strTaskId) {
    return std::string(kAiQcBindingPrefix) + encodeSegment(strProjectId) + "/" +
           strTaskId;
}

Json qcBindingJson(const std::string &strProjectId, const std::string &strTaskId,
                   const ai::AiProjectActivationEvaluation &evaluation,
                   const QcActivationBinding &binding) {
    Json js{
        {"schema", kAiQcBindingSchema},
        {"project_id", strProjectId},
        {"task_id", strTaskId},
        {"purpose", "qc"},
        {"policy_digest", evaluation.m_strPolicyDigest},
        {"authorization_generation",
         evaluation.m_record.m_strAuthorizationGeneration},
        {"lease_digest", binding.m_strLeaseDigest},
        {"creator_session_digest", binding.m_strCreatorSessionDigest},
        {"qc_target",
         Json{{"submission_id", binding.m_strSubmissionId},
              {"round", binding.m_u64Round},
              {"annotation_digest", binding.m_strAnnotationDigest},
              {"qc_ref_sha256", binding.m_strQcRefSha256}}}};
    // cv35 历史标记字节不含 scope；解析缺失即 segment。
    if (isEpisodeLikeScope(binding.m_strScope)) js["scope"] = binding.m_strScope;
    return js;
}

enum class QcMarkerStatus {
    kAbsent = 0,
    kOk = 1,
    kCorrupt = 2,
};

QcMarkerStatus readQcMarker(MetaState &meta, const std::string &strProjectId,
                            const std::string &strTaskId, QcActivationBinding &binding) {
    std::optional<std::string> optRaw;
    try {
        optRaw = meta.getGeneric(MetaState::cfMeta(),
                                 qcBindingKey(strProjectId, strTaskId));
    } catch (const std::exception &) {
        return QcMarkerStatus::kCorrupt;
    }
    if (!optRaw.has_value()) return QcMarkerStatus::kAbsent;
    try {
        const Json js = parseJsonStrict(*optRaw, "ai qc binding");
        const auto iterTarget = js.find("qc_target");
        binding.m_strScope = ai::kAiProjectActivationQcScopeSegment;
        if (js.contains("scope") &&
            !readString(js, "scope", binding.m_strScope)) {
            return QcMarkerStatus::kCorrupt;
        }
        if (js.value("schema", std::string()) != kAiQcBindingSchema ||
            js.value("project_id", std::string()) != strProjectId ||
            js.value("task_id", std::string()) != strTaskId ||
            js.value("purpose", std::string()) != "qc" ||
            (binding.m_strScope != ai::kAiProjectActivationQcScopeSegment &&
             binding.m_strScope != ai::kAiProjectActivationQcScopeEpisode &&
             binding.m_strScope != ai::kAiProjectActivationQcScopeEpisodeSync) ||
            iterTarget == js.end() || !iterTarget->is_object() ||
            !readString(js, "policy_digest", binding.m_strPolicyDigest) ||
            !readString(js, "authorization_generation",
                       binding.m_strAuthorizationGeneration) ||
            !readString(js, "lease_digest", binding.m_strLeaseDigest) ||
            !readString(js, "creator_session_digest",
                       binding.m_strCreatorSessionDigest) ||
            !readString(*iterTarget, "submission_id", binding.m_strSubmissionId) ||
            !readUint64(*iterTarget, "round", binding.m_u64Round) ||
            !readString(*iterTarget, "annotation_digest",
                       binding.m_strAnnotationDigest) ||
            !readString(*iterTarget, "qc_ref_sha256", binding.m_strQcRefSha256)) {
            return QcMarkerStatus::kCorrupt;
        }
        if (!ai::isAiProjectActivationSha256(binding.m_strPolicyDigest) ||
            !ai::isCanonicalAiProjectActivationGeneration(
                binding.m_strAuthorizationGeneration) ||
            !ai::isAiStoreDigest(binding.m_strLeaseDigest) ||
            !ai::isAiStoreDigest(binding.m_strCreatorSessionDigest) ||
            !ai::isAiStoreDigest(binding.m_strAnnotationDigest) ||
            !ai::isAiStoreDigest(binding.m_strQcRefSha256)) {
            return QcMarkerStatus::kCorrupt;
        }
        return QcMarkerStatus::kOk;
    } catch (const std::exception &) {
        return QcMarkerStatus::kCorrupt;
    }
}

bool readQcBinding(MetaState &meta, const std::string &strProjectId,
                   const std::string &strTaskId, QcActivationBinding &binding) {
    return readQcMarker(meta, strProjectId, strTaskId, binding) == QcMarkerStatus::kOk;
}

// 复核 QC 审核 hold：同一 review 租约仍有效、creator 会话仍有效且有 quality.review。
// 作为引擎私有成员实现：复用真实 workflowActorAllowed 会话/权限判定，不复制半套认证。
// 目标漂移由调用方在任务/流程层返回 ai_stale。
bool DistributedEngine::verifyQcReviewHold(
    MetaState &meta, const std::string &strProjectId, const std::string &strPackageId,
    std::uint64_t u64EpisodeIndex, const std::string &strCreatedBy,
    const std::string &strLeaseDigest, const std::string &strCreatorSessionDigest,
    std::int64_t i64NowMs, std::string &strCode) {
    const auto optEpisode = meta.getGeneric(
        MetaState::cfMeta(),
        keyAnnotationEpisode(strProjectId, strPackageId, u64EpisodeIndex));
    if (!optEpisode.has_value()) {
        strCode = "ai_lease_conflict";
        return false;
    }
    const auto episode = decodeAnnotationEpisode(*optEpisode);
    if (!episode.has_value() || episode->m_strLeasePurpose != "review" ||
        episode->m_strLeaseTokenDigest != strLeaseDigest ||
        episode->m_strLeaseUserId != strCreatedBy ||
        episode->i64LeaseExpiresMs <= i64NowMs) {
        strCode = "ai_lease_conflict";
        return false;
    }
    const auto optSession = meta.getGeneric(
        MetaState::cfMeta(), keyWebSession(strCreatorSessionDigest));
    if (!optSession.has_value()) {
        strCode = "ai_lease_conflict";
        return false;
    }
    const auto session = decodeWebSession(*optSession);
    if (!session.has_value() || session->m_bRevoked ||
        session->m_strUserId != strCreatedBy ||
        (i64NowMs > 0 && session->i64AbsoluteExpiresMs > 0 &&
         session->i64AbsoluteExpiresMs <= i64NowMs) ||
        sessionCredentialRevoked(*session)) {
        strCode = "ai_lease_conflict";
        return false;
    }
    if (!workflowActorAllowed(strProjectId, strCreatedBy, strCreatorSessionDigest,
                              "quality.review", i64NowMs)) {
        strCode = "ai_lease_conflict";
        return false;
    }
    return true;
}

// 冻结描述符必须满足激活记录的相机、窗口和 R4 Chat 契约。短窗限制 3 段；整集使用
// 同一任务协议容量，不因试点段数截取冻结标注。
bool qcDescriptorMatchesActivation(
    const ai::AiFrozenExecutionDescriptor &descriptor,
    const ai::AiProjectActivationRecord &record) {
    if (descriptor.m_eKind != ai::AiTaskKind::kQcAdvisory) return false;
    const bool bSyncPolicy = ai::aiProjectActivationQcIsSyncPolicy(record);
    if (bSyncPolicy) {
        if (descriptor.m_vCameras.size() != ai::kAiFrozenSyncCameraCount) return false;
        for (std::size_t nIndex = 0; nIndex < ai::kAiFrozenSyncCameraCount; ++nIndex) {
            if (descriptor.m_vCameras[nIndex].m_strCameraKey !=
                record.m_vCameraKeys[nIndex]) {
                return false;
            }
        }
        if (!descriptor.m_camera.m_strCameraKey.empty() ||
            !descriptor.m_camera.m_strPreviewBlobId.empty() ||
            !descriptor.m_camera.m_strPreviewSha256.empty()) {
            return false;
        }
    } else if (descriptor.m_camera.m_strCameraKey != record.m_strCamera ||
               !descriptor.m_vCameras.empty()) {
        return false;
    }
    if (!descriptor.m_vIntervalLabelIds.empty() ||
        !descriptor.m_vPointLabelIds.empty() || !descriptor.m_vArms.empty()) {
        return false;
    }
    const std::size_t nMaxSegments = ai::aiProjectActivationQcMaxSegments(record);
    if (descriptor.m_vQcSegments.empty() ||
        descriptor.m_vQcSegments.size() > nMaxSegments) {
        return false;
    }
    const std::uint64_t u64QcMaxWindowUs =
        (bSyncPolicy || ai::aiProjectActivationQcIsEpisodePolicy(record))
            ? ai::kAiProjectActivationQcEpisodeMaxWindowUs
            : ai::kAiProjectActivationMaxWindowUs;
    if (descriptor.m_u64EndUs <= descriptor.m_u64StartUs ||
        descriptor.m_u64EndUs - descriptor.m_u64StartUs >
            record.m_window.m_u64WindowUs ||
        record.m_window.m_u64WindowUs > u64QcMaxWindowUs ||
        record.m_window.m_strInputMode != ai::kAiProjectActivationInputModeImage) {
        return false;
    }
    if (bSyncPolicy && descriptor.m_u64StartUs != 0) {
        return false;
    }
    const ai::AiFrozenModelProfile &model = descriptor.m_model;
    return model.m_strProtocol == ai::kOpenAiChatCompletionsProtocol &&
           model.m_strOutputMode == ai::kOpenAiOutputModePromptJson &&
           model.m_strBaseUrl == record.m_config.m_strBaseUrl &&
           model.m_strModel == record.m_config.m_strModel &&
           model.m_strExpectedResponseModel ==
               record.m_config.m_strExpectedResponseModel &&
           model.m_strChatTokenField == record.m_config.m_strChatTokenField &&
           model.m_u64MaxOutputTokens == record.m_window.m_u64MaxOutputTokens;
}

bool qcTaskBindingMatches(MetaState &meta,
                          const ai::AiProjectActivationEvaluation &evaluation,
                          const std::string &strProjectId,
                          const std::string &strTaskId,
                          const ai::AiTaskSnapshot &task,
                          const QcActivationBinding &binding,
                          std::string &strCode) {
    if (!evaluation.m_bAllowed) {
        strCode = "ai_disabled";
        return false;
    }
    // 命令携带的批准摘要/代际必须等于当前授权。
    if (binding.m_strPolicyDigest != evaluation.m_strPolicyDigest ||
        binding.m_strAuthorizationGeneration !=
            evaluation.m_record.m_strAuthorizationGeneration) {
        strCode = "ai_stale";
        return false;
    }
    const std::string strPolicyScope = qcPolicyScope(evaluation.m_record);
    if (binding.m_strScope != strPolicyScope) {
        strCode = "ai_stale";
        return false;
    }
    QcActivationBinding stored;
    const QcMarkerStatus marker = readQcMarker(meta, strProjectId, strTaskId, stored);
    if (marker == QcMarkerStatus::kAbsent) {
        strCode = "ai_stale";
        return false;
    }
    if (marker == QcMarkerStatus::kCorrupt) {
        strCode = "ai_stale";
        return false;
    }
    if (stored.m_strScope != strPolicyScope) {
        strCode = "ai_stale";
        return false;
    }
    // 持久绑定必须与命令、当前授权三者一致；目标/描述符绑定到任务本身。
    if (stored.m_strPolicyDigest != binding.m_strPolicyDigest ||
        stored.m_strAuthorizationGeneration !=
            binding.m_strAuthorizationGeneration ||
        task.m_eKind != ai::AiTaskKind::kQcAdvisory ||
        task.m_target.m_quality.m_strSubmissionId != stored.m_strSubmissionId ||
        task.m_target.m_quality.m_u64Round != stored.m_u64Round ||
        task.m_target.m_quality.m_strAnnotationDigest !=
            stored.m_strAnnotationDigest ||
        task.m_target.m_quality.m_qcRef.m_strReportSha256 !=
            stored.m_strQcRefSha256 ||
        !task.m_optFrozenDescriptor.has_value() ||
        !qcDescriptorMatchesActivation(*task.m_optFrozenDescriptor,
                                       evaluation.m_record)) {
        strCode = "ai_stale";
        return false;
    }
    std::string strMessage;
    if (ai::aiFrozenDescriptorIsSync(*task.m_optFrozenDescriptor) &&
        !verifyFrozenCameraRefs(meta, strProjectId, *task.m_optFrozenDescriptor,
                                strCode, strMessage)) {
        return false;
    }
    return true;
}

// 专用身份必须同时满足：当前激活 allowed，且凭据快照精确绑定该记录的
// registration id / credential generation / registration revision。
bool productionWorkerMatches(MetaState &meta,
                             const ai::AiProjectActivationEvaluation &evaluation,
                             const std::string &strProjectId, const std::string &strUserId,
                             const std::string &strSessionDigest, std::int64_t i64NowMs) {
    if (!evaluation.m_bAllowed) return false;
    const ai::AiWorkerCredentialResolution credential =
        ai::resolveAiWorkerCredential(meta, strSessionDigest, i64NowMs);
    if (!ai::aiWorkerCredentialValid(credential)) return false;
    const ai::AiWorkerCredentialSnapshot &snapshot = credential.m_snapshot;
    const ai::AiProjectActivationWorkerBinding &worker = evaluation.m_record.m_worker;
    return snapshot.m_strProjectId == strProjectId &&
           snapshot.m_strUserId == strUserId &&
           snapshot.m_strWorkerRegistrationId == worker.m_strRegistrationId &&
           snapshot.m_strCredentialGeneration == worker.m_strCredentialGeneration &&
           snapshot.m_u64RegistrationRevision == worker.m_u64RegistrationRevision;
}

bool productionLabelsMatch(const std::vector<std::string> &vActual,
                           const std::vector<std::string> &vExpected) {
    std::set<std::string> setActual(vActual.begin(), vActual.end());
    std::set<std::string> setExpected(vExpected.begin(), vExpected.end());
    return setActual.size() == vActual.size() && setActual == setExpected;
}

// 冻结描述符必须逐字落在批准记录的相机/标签/窗口/预算与精确 R4 Chat 契约内。
bool productionDescriptorMatchesActivation(
    const ai::AiFrozenExecutionDescriptor &descriptor,
    const ai::AiProjectActivationRecord &record,
    std::uint64_t u64EpisodeDurationUs) {
    if (descriptor.m_camera.m_strCameraKey != record.m_strCamera) return false;
    std::vector<std::string> vInterval;
    std::vector<std::string> vPoint;
    for (const ai::AiProjectActivationLabel &label : record.m_vLabels) {
        if (label.m_strKind == ai::kAiProjectActivationLabelKindInterval) {
            vInterval.push_back(label.m_strLabelId);
        } else if (label.m_strKind == ai::kAiProjectActivationLabelKindPoint) {
            vPoint.push_back(label.m_strLabelId);
        } else {
            return false;
        }
    }
    if (!productionLabelsMatch(descriptor.m_vIntervalLabelIds, vInterval) ||
        !productionLabelsMatch(descriptor.m_vPointLabelIds, vPoint)) {
        return false;
    }
    if (descriptor.m_vArms != std::vector<std::string>{"both", "left", "right"}) return false;
    if (record.m_window.m_strInputMode != ai::kAiProjectActivationInputModeImage ||
        !ai::aiProjectActivationAnnotationWindowValid(
            record, descriptor.m_u64StartUs, descriptor.m_u64EndUs,
            u64EpisodeDurationUs)) {
        return false;
    }
    const ai::AiFrozenModelProfile &model = descriptor.m_model;
    return model.m_strProtocol == ai::kOpenAiChatCompletionsProtocol &&
           model.m_strOutputMode == ai::kOpenAiOutputModePromptJson &&
           model.m_strBaseUrl == record.m_config.m_strBaseUrl &&
           model.m_strModel == record.m_config.m_strModel &&
           model.m_strExpectedResponseModel == record.m_config.m_strExpectedResponseModel &&
           model.m_strChatTokenField == record.m_config.m_strChatTokenField &&
           model.m_u64MaxOutputTokens == record.m_window.m_u64MaxOutputTokens;
}

// 领取/begin/result 复核：任务创建时冻结的批准绑定 == 当前 allowed 记录。
bool productionTaskBindingMatches(MetaState &meta,
                                  const ai::AiProjectActivationEvaluation &evaluation,
                                  const std::string &strProjectId,
                                  const std::string &strTaskId,
                                  const ai::AiTaskSnapshot &task,
                                  const ProductionActivationBinding &binding,
                                  std::string &strCode) {
    if (!evaluation.m_bAllowed) {
        strCode = "ai_disabled";
        return false;
    }
    if (binding.m_strPolicyDigest != evaluation.m_strPolicyDigest ||
        binding.m_strAuthorizationGeneration !=
            evaluation.m_record.m_strAuthorizationGeneration) {
        strCode = "ai_stale";
        return false;
    }
    ProductionActivationBinding stored;
    if (!readProductionBinding(meta, strProjectId, strTaskId, stored) ||
        stored.m_strPolicyDigest != binding.m_strPolicyDigest ||
        stored.m_strAuthorizationGeneration != binding.m_strAuthorizationGeneration) {
        strCode = "ai_stale";
        return false;
    }
    if (!task.m_optFrozenDescriptor.has_value()) {
        strCode = "ai_execution_unavailable";
        return false;
    }
    return true;
}

// 冻结描述符必须与创建命令的不可变事实逐字一致（store 会再复核一次）。
bool describeDescriptorMatchesTask(const ai::AiTaskCreateCommand &command,
                                   const ai::AiFrozenExecutionDescriptor &descriptor) {
    return descriptor.m_strTaskId == command.m_strTaskId &&
           descriptor.m_strWindowId == command.m_strWindowId &&
           descriptor.m_eKind == command.m_eKind &&
           descriptor.m_strEpisodeId == command.m_strEpisodeId &&
           descriptor.m_u64StartUs == command.m_u64StartUs &&
           descriptor.m_u64EndUs == command.m_u64EndUs &&
           descriptor.m_source == command.m_source &&
           descriptor.m_preview.m_strPackageId == command.m_strPreviewPackageId &&
           descriptor.m_preview.m_u64Version == command.m_u64PreviewVersion &&
           descriptor.m_preview.m_strManifestDigest == command.m_strPreviewManifestDigest &&
           descriptor.m_strInputManifestDigest == command.m_strInputManifestDigest;
}

// apply 不读 Blob：命令/描述符两侧的 segment 与标注工件引用必须逐字相同；这样 Leader
// 读到的完整事件集合在 Raft 节点上重放时是命令已携带的确定事实，不依赖各节点本地 I/O。
bool qcCommandMatchesFrozenDescriptor(
    const ai::AiTaskCreateCommand &command,
    const ai::AiFrozenExecutionDescriptor &descriptor) {
    if (command.m_vQcSegments.size() != descriptor.m_vQcSegments.size()) return false;
    for (std::size_t nIndex = 0; nIndex < command.m_vQcSegments.size(); ++nIndex) {
        const ai::AiQcSegment &expected = command.m_vQcSegments[nIndex];
        const ai::AiFrozenQcSegment &actual = descriptor.m_vQcSegments[nIndex];
        if (expected.m_strEventId != actual.m_strEventId ||
            expected.m_u64StartUs != actual.m_u64StartUs ||
            expected.m_u64EndUs != actual.m_u64EndUs) {
            return false;
        }
    }
    if (!descriptor.m_optQcAnnotation.has_value()) return false;
    const ai::AiFrozenQcAnnotation &annotation = *descriptor.m_optQcAnnotation;
    return annotation.m_strBlobId == command.m_strQcAnnotationBlobId &&
           annotation.m_strPath == command.m_strQcAnnotationPath &&
           annotation.m_strSha256 == command.m_strQcAnnotationSha256;
}

std::string DistributedEngine::applyAiTaskCreateV1(const Json &jsCmd) {
    const bool bProduction = isProductionCommand(jsCmd);
    const bool bQcProduction = isQcCommandVersion(jsCmd);
    const bool bQcEpisode = isQcEpisodeCommandVersion(jsCmd);
    const bool bQcSyncEpisode = isQcSyncEpisodeCommandVersion(jsCmd);
    const bool bQcWholeEpisode = bQcEpisode || bQcSyncEpisode;
    // 直接 Raft 命令也必须证明客户端已显式选择 episode_sync；cv37 不能单独作为授权。
    {
        const auto iterQcScope = jsCmd.find("qc_scope");
        std::string strQcScope;
        if (iterQcScope != jsCmd.end() &&
            !readString(jsCmd, "qc_scope", strQcScope)) {
            return applyResult(false, "invalid_request", "qc_scope 必须是字符串",
                               Json::object());
        }
        if (bQcSyncEpisode) {
            if (iterQcScope == jsCmd.end() ||
                strQcScope != ai::kAiProjectActivationQcScopeEpisodeSync) {
                return applyResult(false, "invalid_request",
                                   "三路同步整集命令必须显式携带 qc_scope=episode_sync",
                                   Json::object());
            }
        } else if (iterQcScope != jsCmd.end()) {
            return applyResult(false, "invalid_request",
                               "qc_scope 只允许三路同步整集命令", Json::object());
        }
    }
    ProductionActivationBinding productionBinding;
    QcActivationBinding qcBinding;
    if (bProduction && !readProductionActivationField(jsCmd, productionBinding)) {
        return applyResult(false, "invalid_request", "缺少生产批准绑定", Json::object());
    }
    if (bQcProduction) {
        if (!readQcActivationField(jsCmd, qcBinding) ||
            !readQcTarget(jsCmd, qcBinding) ||
            !readString(jsCmd, "lease_digest", qcBinding.m_strLeaseDigest) ||
            !readString(jsCmd, "creator_session_digest",
                        qcBinding.m_strCreatorSessionDigest) ||
            !ai::isAiStoreDigest(qcBinding.m_strLeaseDigest) ||
            !ai::isAiStoreDigest(qcBinding.m_strCreatorSessionDigest)) {
            return applyResult(false, "invalid_request", "缺少 QC 批准/租约/目标绑定",
                               Json::object());
        }
        qcBinding.m_strScope =
            bQcSyncEpisode
                ? ai::kAiProjectActivationQcScopeEpisodeSync
                : (bQcEpisode ? ai::kAiProjectActivationQcScopeEpisode
                              : ai::kAiProjectActivationQcScopeSegment);
    }
    const auto iterAuth = jsCmd.find("request_authorization");
    if (iterAuth == jsCmd.end() || !iterAuth->is_object()) {
        return applyResult(false, "forbidden", "缺少项目会话授权上下文", Json::object());
    }
    const Json &jsAuth = *iterAuth;
    std::string strAuthProject;
    std::string strUser;
    std::string strSession;
    std::string strPermission;
    std::int64_t i64NowMs = 0;
    if (!readString(jsAuth, "project_id", strAuthProject) ||
        !readString(jsAuth, "user_id", strUser) ||
        !readString(jsAuth, "session_digest", strSession) ||
        !readString(jsAuth, "permission", strPermission) ||
        !readInt64(jsAuth, "now_ms", i64NowMs) || !isBoundedProject(strAuthProject) ||
        strUser.empty() || strSession.empty() || i64NowMs <= 0) {
        return applyResult(false, "invalid_request", "项目授权上下文非法", Json::object());
    }

    std::string strProjectId;
    std::string strTaskId;
    std::string strWindowId;
    std::string strKind;
    std::string strIdempotencyKey;
    if (!readString(jsCmd, "project_id", strProjectId) ||
        !readString(jsCmd, "task_id", strTaskId) ||
        !readString(jsCmd, "window_id", strWindowId) ||
        !readString(jsCmd, "kind", strKind) ||
        !readString(jsCmd, "idempotency_key", strIdempotencyKey) ||
        strProjectId != strAuthProject || !isBoundedProject(strProjectId) ||
        !ai::isAiStoreId(strTaskId) || !ai::isAiStoreId(strWindowId) ||
        !isIdempotencyKeyShape(strIdempotencyKey)) {
        return applyResult(false, "invalid_request", "任务身份或幂等键非法", Json::object());
    }
    ai::AiTaskKind eKind = ai::AiTaskKind::kAnnotationCandidate;
    if (!parseKind(strKind, eKind)) {
        return applyResult(false, "invalid_request", "未知任务类型", Json::object());
    }
    const char *szRequiredPermission =
        eKind == ai::AiTaskKind::kAnnotationCandidate ? "annotation.edit" : "quality.review";
    if (strPermission != szRequiredPermission) {
        return applyResult(false, "forbidden", "任务类型与项目权限不匹配", Json::object());
    }
    if (!workflowActorAllowed(strProjectId, strUser, strSession, szRequiredPermission,
                              i64NowMs)) {
        return applyResult(false, "forbidden", "需要当前有效的项目会话与权限",
                           Json::object());
    }
    if (strTaskId != ai::aiTaskCreateId(strProjectId, strUser, strIdempotencyKey)) {
        return applyResult(false, "invalid_request", "任务 ID 与幂等键不匹配", Json::object());
    }

    const auto iterSource = jsCmd.find("source");
    ai::AiSourceRef source;
    if (iterSource == jsCmd.end() || !ai::parseAiSourceRefJson(*iterSource, source)) {
        return applyResult(false, "invalid_request", "source 形状非法", Json::object());
    }
    std::uint64_t u64EpisodeIndex = 0;
    if (!readUint64(jsCmd, "episode_index", u64EpisodeIndex)) {
        return applyResult(false, "invalid_request", "episode_index 非法", Json::object());
    }
    ai::AiTaskInputRequest request;
    request.m_strProjectId = strProjectId;
    request.m_strPackageId = source.m_strPackageId;
    request.m_u64SourceVersion = source.m_u64Version;
    request.m_strSourceManifestDigest = source.m_strManifestDigest;
    request.m_u64EpisodeIndex = u64EpisodeIndex;
    request.m_eKind = eKind;

    const auto iterEvidence = jsCmd.find("preview_evidence");
    if (iterEvidence == jsCmd.end() || !iterEvidence->is_object()) {
        return applyResult(false, "invalid_request", "缺少预览索引证据", Json::object());
    }
    const Json &jsEvidence = *iterEvidence;
    ai::AiPreviewIndexEvidence evidence;
    if (!readString(jsEvidence, "preview_package_id", evidence.m_strPreviewPackageId) ||
        !readUint64(jsEvidence, "preview_version", evidence.m_u64PreviewVersion) ||
        !readString(jsEvidence, "preview_manifest_digest",
                    evidence.m_strPreviewManifestDigest) ||
        !readString(jsEvidence, "index_blob_id", evidence.m_strIndexBlobId) ||
        !readString(jsEvidence, "index_sha256", evidence.m_strIndexSha256) ||
        !readUint64(jsEvidence, "episode_index", evidence.m_u64EpisodeIndex) ||
        !readUint64(jsEvidence, "episode_duration_us",
                    evidence.m_u64EpisodeDurationUs)) {
        return applyResult(false, "invalid_request", "预览索引证据字段非法",
                           Json::object());
    }

    std::string strInputDigest;
    std::uint64_t u64StartUs = 0;
    std::uint64_t u64EndUs = 0;
    std::int64_t i64CreatedAtMs = 0;
    std::string strConsentDigest;
    if (!readString(jsCmd, "input_digest", strInputDigest) ||
        !ai::isAiStoreDigest(strInputDigest) ||
        !readUint64(jsCmd, "start_us", u64StartUs) ||
        !readUint64(jsCmd, "end_us", u64EndUs) ||
        !readInt64(jsCmd, "created_at_ms", i64CreatedAtMs) ||
        !readString(jsCmd, "consent_digest", strConsentDigest) ||
        !ai::isAiStoreDigest(strConsentDigest) || i64CreatedAtMs <= 0) {
        return applyResult(false, "invalid_request", "窗口/时间/摘要字段非法",
                           Json::object());
    }
    const std::string strEpisodeId = std::to_string(u64EpisodeIndex);
    if (strWindowId != ai::aiWindowId(strTaskId, strEpisodeId, u64StartUs, u64EndUs)) {
        return applyResult(false, "invalid_request", "window_id 与固定摘要不一致",
                           Json::object());
    }

    std::uint64_t u64ConfigRevision = 0;
    std::string strConfigDigest;
    std::vector<std::string> vModalities;
    const auto iterModalities = jsCmd.find("modalities");
    if (!readUint64(jsCmd, "config_revision", u64ConfigRevision) ||
        !readString(jsCmd, "config_digest", strConfigDigest) ||
        !ai::isAiStoreDigest(strConfigDigest) || iterModalities == jsCmd.end() ||
        !ai::aiNormalizeModalities(*iterModalities, vModalities)) {
        return applyResult(false, "invalid_request", "配置引用或 modalities 非法",
                           Json::object());
    }
    std::string strExpectedConsent = ai::aiTaskConsentDigest(
        strProjectId, strUser, u64ConfigRevision, strConfigDigest, source, u64EpisodeIndex,
        u64StartUs, u64EndUs, eKind, vModalities);
    if (bProduction) strExpectedConsent = bindProductionApproval(strExpectedConsent, productionBinding);
    if (bQcProduction) strExpectedConsent = bindQcApproval(strExpectedConsent, qcBinding);
    if (strConsentDigest != strExpectedConsent) {
        return applyResult(false, "ai_consent_conflict", "外发同意摘要不匹配",
                           Json::object());
    }
    const std::string strIntentFingerprint = ai::aiTaskIntentFingerprint(
        strProjectId, strUser, strTaskId, strWindowId, eKind, source, u64EpisodeIndex,
        u64StartUs, u64EndUs, strInputDigest, u64ConfigRevision, strConfigDigest,
        strConsentDigest, vModalities);
    std::string strRequestFingerprint = requestIntentFingerprint(
        strProjectId, strUser, eKind, source, u64EpisodeIndex, u64StartUs, u64EndUs,
        u64ConfigRevision, vModalities);
    if (bProduction) strRequestFingerprint = bindProductionApproval(strRequestFingerprint, productionBinding);
    if (bQcProduction) strRequestFingerprint = bindQcApproval(strRequestFingerprint, qcBinding);
    const std::string strReceiptKey = ai::aiTaskReceiptKey(strProjectId, strTaskId);
    const auto optReceipt = m_meta->getGeneric(MetaState::cfMeta(), strReceiptKey);
    if (optReceipt.has_value()) {
        Json jsReceipt;
        try {
            jsReceipt = parseJsonStrict(*optReceipt, "ai task receipt");
        } catch (const std::exception &) {
            return applyStorageFailureResult("AI 任务回执不可解析");
        }
        std::string strReceiptProject;
        std::string strReceiptTask;
        std::string strReceiptFingerprint;
        std::string strReceiptRequestFingerprint;
        if (jsReceipt.value("schema", std::string()) != kAiTaskReceiptSchema ||
            !readString(jsReceipt, "project_id", strReceiptProject) ||
            !readString(jsReceipt, "task_id", strReceiptTask) ||
            !readString(jsReceipt, "fingerprint", strReceiptFingerprint) ||
            !readString(jsReceipt, "request_fingerprint",
                        strReceiptRequestFingerprint) ||
            strReceiptProject != strProjectId || strReceiptTask != strTaskId) {
            return applyStorageFailureResult("AI 任务回执损坏");
        }
        if (strReceiptFingerprint != strIntentFingerprint ||
            strReceiptRequestFingerprint != strRequestFingerprint) {
            return applyResult(false, "idempotency_conflict",
                               "同幂等键的任务意图不同", Json::object());
        }
        Json jsResponse = jsReceipt.value("response", Json::object());
        jsResponse["replayed"] = true;
        return applyResult(true, std::string(), std::string(), jsResponse);
    }
    Json jsConfig;
    std::string strConfigMessage;
    if (!readCurrentConfig(*m_meta, u64ConfigRevision, strConfigDigest, jsConfig,
                           strConfigMessage)) {
        return applyResult(false, "ai_revision_conflict", strConfigMessage,
                           Json{{"current_revision",
                                 jsConfig.is_object()
                                     ? jsConfig.value("revision", uint64_t{0})
                                     : uint64_t{0}}});
    }
    std::string strProtocol;
    std::string strBaseUrl;
    std::string strModel;
    std::string strExpectedModel;
    if (!readString(jsConfig, "protocol", strProtocol) ||
        !readString(jsConfig, "base_url", strBaseUrl) ||
        !readString(jsConfig, "model", strModel) ||
        !readString(jsConfig, "expected_response_model", strExpectedModel) ||
        (strProtocol != ai::kOpenAiProtocol &&
          !((bProduction || bQcProduction || aiIsolatedEnabled(*m_meta, strProjectId)) &&
           strProtocol == ai::kOpenAiChatCompletionsProtocol)) ||
        strBaseUrl.empty() || strModel.empty() || strExpectedModel.empty()) {
        return applyStorageFailureResult("OpenAI 配置记录不完整");
    }

    const ai::AiTaskInputResult input =
        ai::readAiTaskInputWithPreviewEvidence(*m_meta, request, evidence);
    switch (input.m_eStatus) {
        case ai::AiTaskInputStatus::kOk:
            break;
        case ai::AiTaskInputStatus::kTransient:
        case ai::AiTaskInputStatus::kUnavailable:
            return applyStorageFailureResult("AI 任务输入暂时不可用");
        case ai::AiTaskInputStatus::kInvalidRequest:
            return applyResult(false, "invalid_request", input.m_strMessage, Json::object());
        case ai::AiTaskInputStatus::kNotFound:
        case ai::AiTaskInputStatus::kUnauthorized:
            return applyResult(false, "not_found", "任务输入不存在", Json::object());
        case ai::AiTaskInputStatus::kStale:
            return applyResult(false, "ai_stale", "任务输入已过期", Json::object());
        case ai::AiTaskInputStatus::kIncomplete:
            return applyResult(false, "ai_incomplete", "任务输入尚不完整", Json::object());
    }
    if (input.m_input.m_strInputDigest != strInputDigest) {
        return applyResult(false, "ai_stale", "冻结输入摘要不匹配", Json::object());
    }
    if (bQcProduction) {
        if (eKind != ai::AiTaskKind::kQcAdvisory ||
            input.m_input.m_eKind != ai::AiTaskKind::kQcAdvisory) {
            return applyResult(false, "ai_disabled", "QC 生产命令只接受 QC 任务",
                               Json::object());
        }
        if (input.m_input.m_strSubmissionId != qcBinding.m_strSubmissionId ||
            input.m_input.m_u64Round != qcBinding.m_u64Round ||
            input.m_input.m_strAnnotationDigest != qcBinding.m_strAnnotationDigest ||
            input.m_input.m_strQcReportSha256 != qcBinding.m_strQcRefSha256) {
            return applyResult(false, "ai_stale", "QC 目标与冻结输入不一致",
                               Json::object());
        }
        if (bQcWholeEpisode &&
            (u64StartUs != 0 ||
             u64EndUs != input.m_input.m_u64EpisodeDurationUs)) {
            return applyResult(false, "invalid_request",
                               bQcSyncEpisode
                                   ? "同步整集 QC 必须覆盖 start_us=0 且 end_us=集时长"
                                   : "整段 QC 必须覆盖 start_us=0 且 end_us=集时长",
                               Json::object());
        }
        if (bQcSyncEpisode && input.m_input.m_u64EpisodeDurationUs >
                                  ai::kAiProjectActivationQcEpisodeMaxWindowUs) {
            return applyResult(false, "invalid_request",
                               "同步整集时长超过 20 秒批准上限", Json::object());
        }
    }

    std::string strQcAnnotationBlobId;
    std::string strQcAnnotationPath;
    std::string strQcAnnotationSha256;
    std::vector<ai::AiQcSegment> vQcSegments;
    const auto iterQcAnnotation = jsCmd.find("qc_annotation");
    const auto iterQcSegments = jsCmd.find("qc_segments");
    if (iterQcSegments == jsCmd.end() || !iterQcSegments->is_array() ||
        iterQcAnnotation == jsCmd.end()) {
        return applyResult(false, "invalid_request", "缺少 QC 工件/segment 字段",
                           Json::object());
    }
    if (!iterQcAnnotation->is_null()) {
        if (!iterQcAnnotation->is_object() ||
            !readString(*iterQcAnnotation, "blob_id", strQcAnnotationBlobId) ||
            !readString(*iterQcAnnotation, "path", strQcAnnotationPath) ||
            !readString(*iterQcAnnotation, "sha256", strQcAnnotationSha256)) {
            return applyResult(false, "invalid_request", "QC 标注工件字段非法",
                               Json::object());
        }
    }
    for (const Json &jsSegment : *iterQcSegments) {
        ai::AiQcSegment segment;
        if (!jsSegment.is_object() ||
            !readString(jsSegment, "event_id", segment.m_strEventId) ||
            !readUint64(jsSegment, "start_us", segment.m_u64StartUs) ||
            !readUint64(jsSegment, "end_us", segment.m_u64EndUs)) {
            return applyResult(false, "invalid_request", "QC segment 字段非法",
                               Json::object());
        }
        vQcSegments.push_back(std::move(segment));
    }
    const bool bHasQcArtifact = !strQcAnnotationBlobId.empty() ||
                                !strQcAnnotationPath.empty() ||
                                !strQcAnnotationSha256.empty();
    if (eKind == ai::AiTaskKind::kAnnotationCandidate) {
        if (bHasQcArtifact || !vQcSegments.empty()) {
            return applyResult(false, "invalid_request", "标注任务不得携带 QC 工件",
                               Json::object());
        }
        if (bQcProduction) {
            return applyResult(false, "invalid_request", "QC 命令不得创建标注任务",
                               Json::object());
        }
    } else {
        // 新的 1..3 segment / 必须有标注工件限制只作用于 cv35 生产 QC；历史 provisional /
        // cv27 / cv29 QC 命令保持原接受语义（允许空 segment 且无工件，或有工件时核验）。
        if (bQcProduction) {
            const std::size_t nMaxSegments = bQcWholeEpisode
                                                 ? ai::kAiTaskStoreMaxQcSegments
                                                 : ai::kAiProjectActivationQcMaxSegments;
            if (vQcSegments.empty() || vQcSegments.size() > nMaxSegments) {
                return applyResult(false, "invalid_request",
                                   bQcWholeEpisode
                                       ? "整集 QC 必须包含非空完整标注且满足任务协议容量"
                                       : "QC 窗口必须包含 1..3 条冻结 segment",
                                   Json::object());
            }
            if (!bHasQcArtifact) {
                return applyResult(false, "invalid_request",
                                   "QC segment 缺少标注工件引用", Json::object());
            }
        }
        if (bHasQcArtifact) {
            if (strQcAnnotationSha256 != input.m_input.m_strAnnotationDigest) {
                return applyResult(false, "ai_stale",
                                   "QC 标注工件摘要与冻结目标不一致", Json::object());
            }
            const ai::AiTaskInputResult verified = ai::verifyAiQcAnnotationRef(
                *m_meta, strProjectId, source, strQcAnnotationPath,
                strQcAnnotationBlobId, strQcAnnotationSha256);
            switch (verified.m_eStatus) {
                case ai::AiTaskInputStatus::kOk:
                    break;
                case ai::AiTaskInputStatus::kTransient:
                case ai::AiTaskInputStatus::kUnavailable:
                    return applyStorageFailureResult("QC 标注工件引用暂时不可用");
                case ai::AiTaskInputStatus::kNotFound:
                case ai::AiTaskInputStatus::kUnauthorized:
                    return applyResult(false, "not_found", "QC 标注工件不存在",
                                       Json::object());
                case ai::AiTaskInputStatus::kStale:
                    return applyResult(false, "ai_stale", verified.m_strMessage,
                                       Json::object());
                case ai::AiTaskInputStatus::kInvalidRequest:
                    return applyResult(false, "invalid_request", verified.m_strMessage,
                                       Json::object());
                case ai::AiTaskInputStatus::kIncomplete:
                    return applyResult(false, "ai_incomplete", verified.m_strMessage,
                                       Json::object());
            }
        } else if (!vQcSegments.empty()) {
            return applyResult(false, "invalid_request",
                               "QC segment 缺少标注工件引用", Json::object());
        }
    }

    ai::AiTargetCommand target;
    target.m_eKind = input.m_input.m_eKind;
    if (eKind == ai::AiTaskKind::kAnnotationCandidate) {
        target.m_annotation.m_u64LabelRevision = input.m_input.m_u64LabelRevision;
        target.m_annotation.m_optBaseSubmissionId = input.m_input.m_optBaseSubmissionId;
        target.m_annotation.m_optBaseAnnotationDigest =
            input.m_input.m_optBaseAnnotationDigest;
    } else {
        target.m_quality.m_strSubmissionId = input.m_input.m_strSubmissionId;
        target.m_quality.m_strAnnotationDigest = input.m_input.m_strAnnotationDigest;
        target.m_quality.m_u64Round = input.m_input.m_u64Round;
        target.m_quality.m_qcRef = input.m_input.m_qcRef;
        target.m_quality.m_qcRef.m_strReportSha256 =
            input.m_input.m_strQcReportSha256;
    }

    ai::AiTaskCreateCommand command;
    command.m_strProjectId = strProjectId;
    command.m_strTaskId = strTaskId;
    command.m_strWindowId = strWindowId;
    command.m_strCreatedBy = strUser;
    command.m_i64CreatedAtMs = i64CreatedAtMs;
    command.m_eKind = eKind;
    command.m_source = input.m_input.m_source;
    command.m_strInputManifestDigest = input.m_input.m_strInputDigest;
    command.m_strPreviewPackageId = evidence.m_strPreviewPackageId;
    command.m_u64PreviewVersion = evidence.m_u64PreviewVersion;
    command.m_strPreviewManifestDigest = evidence.m_strPreviewManifestDigest;
    command.m_strEpisodeId = strEpisodeId;
    command.m_u64EpisodeDurationUs = input.m_input.m_u64EpisodeDurationUs;
    command.m_u64StartUs = u64StartUs;
    command.m_u64EndUs = u64EndUs;
    command.m_target = target;
    command.m_strConsentDigest = strConsentDigest;
    command.m_strQcAnnotationBlobId = strQcAnnotationBlobId;
    command.m_strQcAnnotationPath = strQcAnnotationPath;
    command.m_strQcAnnotationSha256 = strQcAnnotationSha256;
    command.m_vQcSegments = std::move(vQcSegments);

    ai::AiProjectActivationEvaluation productionEvaluation;
    ai::AiProjectActivationEvaluation qcEvaluation;
    const bool bV2 = stringOrEmpty(jsCmd, "op") == cmd::kAiTaskCreateV2;
    if (bProduction) {
        productionEvaluation =
            ai::evaluateProjectAiActivation(*m_meta, strProjectId, i64NowMs);
        if (!productionEvaluation.m_bAllowed ||
            eKind != ai::AiTaskKind::kAnnotationCandidate) {
            // 生产首批只开放标注建议；QC 在项目激活记录里也不被接受。
            return applyResult(false, "ai_disabled", "项目生产 AI 外发未批准或类型未开放",
                               Json::object());
        }
        if (productionBinding.m_strPolicyDigest != productionEvaluation.m_strPolicyDigest ||
            productionBinding.m_strAuthorizationGeneration !=
                productionEvaluation.m_record.m_strAuthorizationGeneration) {
            return applyResult(false, "ai_stale", "批准策略或授权代际已变化",
                               Json::object());
        }
        if (u64ConfigRevision != productionEvaluation.m_record.m_config.m_u64Revision) {
            return applyResult(false, "ai_stale", "配置 revision 与批准记录不一致",
                               Json::object());
        }
        // 用冻结配置记录的 typed 解析器取回全部契约字段；新增的显式推理/窗口
        // 元数据也参与 aiProjectConfigDigest，手工拼装会漏字段并误判过期。
        ai::AiProjectConfigSnapshot configSnapshot;
        std::string strSnapshotMessage;
        if (!ai::parseAiProjectConfigRecord(canonicalJson(jsConfig), configSnapshot,
                                            strSnapshotMessage) ||
            configSnapshot.m_u64Revision != u64ConfigRevision) {
            return applyResult(false, "ai_disabled", "当前配置无法按批准契约解析",
                               Json::object());
        }
        const ai::AiProjectActivationConfigBinding &configBinding =
            productionEvaluation.m_record.m_config;
        if (ai::aiProjectConfigDigest(configSnapshot) != configBinding.m_strSha256 ||
            configSnapshot.m_strBaseUrl != configBinding.m_strBaseUrl ||
            configSnapshot.m_strProtocol != configBinding.m_strProtocol ||
            configSnapshot.m_strModel != configBinding.m_strModel ||
            configSnapshot.m_strExpectedResponseModel !=
                configBinding.m_strExpectedResponseModel ||
            configSnapshot.m_strOutputMode != configBinding.m_strOutputMode ||
            configSnapshot.m_strChatTokenField != configBinding.m_strChatTokenField) {
            return applyResult(false, "ai_disabled", "当前配置不再匹配批准契约",
                               Json::object());
        }
        const auto iterDescriptor = jsCmd.find("frozen_descriptor");
        const auto iterDigest = jsCmd.find("frozen_descriptor_digest");
        ai::AiFrozenExecutionDescriptor descriptor;
        if (iterDescriptor == jsCmd.end() || iterDigest == jsCmd.end() ||
            !iterDigest->is_string() ||
            !ai::parseAiFrozenDescriptorJson(*iterDescriptor, descriptor) ||
            iterDigest->get<std::string>() != ai::aiFrozenDescriptorDigest(descriptor) ||
            !describeDescriptorMatchesTask(command, descriptor) ||
            !productionDescriptorMatchesActivation(
                descriptor, productionEvaluation.m_record,
                command.m_u64EpisodeDurationUs)) {
            return applyResult(false, "invalid_request", "生产冻结描述符非法或越出批准范围",
                               Json::object());
        }
        command.m_optFrozenDescriptor = std::move(descriptor);
    } else if (bQcProduction) {
        qcEvaluation = ai::evaluateProjectAiActivation(
            *m_meta, strProjectId, i64NowMs, ai::AiProjectActivationPurpose::kQc,
            /*bAllowQcEpisode=*/bQcWholeEpisode,
            /*bAllowQcSyncEpisode=*/bQcSyncEpisode);
        if (!qcEvaluation.m_bAllowed ||
            eKind != ai::AiTaskKind::kQcAdvisory) {
            return applyResult(false, "ai_disabled", "项目 QC 激活未批准或类型不匹配",
                               Json::object());
        }
        if (qcBinding.m_strScope != qcPolicyScope(qcEvaluation.m_record)) {
            return applyResult(false, "ai_stale", "QC 命令与激活策略 scope 不一致",
                               Json::object());
        }
        if (qcBinding.m_strPolicyDigest != qcEvaluation.m_strPolicyDigest ||
            qcBinding.m_strAuthorizationGeneration !=
                qcEvaluation.m_record.m_strAuthorizationGeneration) {
            return applyResult(false, "ai_stale", "QC 批准策略或授权代际已变化",
                               Json::object());
        }
        if (u64ConfigRevision != qcEvaluation.m_record.m_config.m_u64Revision) {
            return applyResult(false, "ai_stale", "配置 revision 与 QC 批准记录不一致",
                               Json::object());
        }
        ai::AiProjectConfigSnapshot configSnapshot;
        std::string strSnapshotMessage;
        if (!ai::parseAiProjectConfigRecord(canonicalJson(jsConfig), configSnapshot,
                                            strSnapshotMessage) ||
            configSnapshot.m_u64Revision != u64ConfigRevision) {
            return applyResult(false, "ai_disabled", "当前配置无法按 QC 批准契约解析",
                               Json::object());
        }
        const ai::AiProjectActivationConfigBinding &configBinding =
            qcEvaluation.m_record.m_config;
        if (ai::aiProjectConfigDigest(configSnapshot) != configBinding.m_strSha256 ||
            configSnapshot.m_strBaseUrl != configBinding.m_strBaseUrl ||
            configSnapshot.m_strProtocol != configBinding.m_strProtocol ||
            configSnapshot.m_strModel != configBinding.m_strModel ||
            configSnapshot.m_strExpectedResponseModel !=
                configBinding.m_strExpectedResponseModel ||
            configSnapshot.m_strOutputMode != configBinding.m_strOutputMode ||
            configSnapshot.m_strChatTokenField != configBinding.m_strChatTokenField) {
            return applyResult(false, "ai_disabled", "当前配置不再匹配 QC 批准契约",
                               Json::object());
        }
        if (vModalities.size() != 1 ||
            vModalities[0] != ai::kAiProjectActivationInputModeImage) {
            return applyResult(false, "invalid_request", "QC 首批只接受图像输入",
                               Json::object());
        }
        if (u64EndUs <= u64StartUs ||
            u64EndUs - u64StartUs >
                qcEvaluation.m_record.m_window.m_u64WindowUs) {
            return applyResult(false, "invalid_request", "QC 窗口超过批准上限",
                               Json::object());
        }
        std::string strHoldCode;
        if (!verifyQcReviewHold(*m_meta, strProjectId,
                                input.m_input.m_source.m_strPackageId,
                                input.m_input.m_u64EpisodeIndex, strUser,
                                qcBinding.m_strLeaseDigest,
                                qcBinding.m_strCreatorSessionDigest, i64NowMs,
                                strHoldCode)) {
            return applyResult(false, strHoldCode, "QC 审核租约/会话已失效",
                               Json::object());
        }
        const auto iterDescriptor = jsCmd.find("frozen_descriptor");
        const auto iterDigest = jsCmd.find("frozen_descriptor_digest");
        ai::AiFrozenExecutionDescriptor descriptor;
        if (iterDescriptor == jsCmd.end() || iterDigest == jsCmd.end() ||
            !iterDigest->is_string() ||
            !ai::parseAiFrozenDescriptorJson(*iterDescriptor, descriptor) ||
            iterDigest->get<std::string>() != ai::aiFrozenDescriptorDigest(descriptor) ||
            !describeDescriptorMatchesTask(command, descriptor) ||
            !qcDescriptorMatchesActivation(descriptor, qcEvaluation.m_record) ||
            (bQcWholeEpisode && !qcCommandMatchesFrozenDescriptor(command, descriptor))) {
            return applyResult(false, "invalid_request",
                               "QC 冻结描述符非法或越出批准范围", Json::object());
        }
        {
            std::string strCameraCode;
            std::string strCameraMessage;
            if (!verifyFrozenCameraRefs(*m_meta, strProjectId, descriptor,
                                        strCameraCode, strCameraMessage)) {
                return applyResult(false, strCameraCode, strCameraMessage, Json::object());
            }
        }
        if (bQcWholeEpisode &&
            (descriptor.m_u64StartUs != 0 ||
             descriptor.m_u64EndUs != input.m_input.m_u64EpisodeDurationUs ||
             descriptor.m_previewIndex.m_strBlobId != evidence.m_strIndexBlobId ||
             descriptor.m_previewIndex.m_strSha256 != evidence.m_strIndexSha256)) {
            return applyResult(false, "invalid_request",
                               "整段 QC 必须绑定完整集时长与冻结索引摘要",
                               Json::object());
        }
        command.m_optFrozenDescriptor = std::move(descriptor);
    } else if (bV2) {
        const auto iterDescriptor = jsCmd.find("frozen_descriptor");
        const auto iterDigest = jsCmd.find("frozen_descriptor_digest");
        ai::AiFrozenExecutionDescriptor descriptor;
        if (iterDescriptor == jsCmd.end() || iterDigest == jsCmd.end() ||
            !iterDigest->is_string() ||
            !ai::parseAiFrozenDescriptorJson(*iterDescriptor, descriptor) ||
            iterDigest->get<std::string>() != ai::aiFrozenDescriptorDigest(descriptor)) {
            return applyResult(false, "invalid_request", "冻结描述符非法或摘要不符",
                               Json::object());
        }
        if (!aiIsolatedEnabled(*m_meta, strProjectId) ||
            !describeDescriptorMatchesTask(command, descriptor)) {
            return applyResult(false, "ai_disabled", "隔离执行未开启或描述符与任务不一致",
                               Json::object());
        }
        command.m_optFrozenDescriptor = std::move(descriptor);
    }
    command.m_strModelProfileId = kAiTaskModelProfileId;
    command.m_u64ModelProfileRevision = u64ConfigRevision;
    command.m_strPromptId = kAiTaskPromptId;
    command.m_u64PromptRevision =
        (bV2 || bProduction || bQcProduction) ? kPilotPromptRevision : 1;
    command.m_strServiceConfigDigest = strConfigDigest;
    command.m_strRequestParametersDigest =
        requestParametersDigest(command, u64ConfigRevision, strConfigDigest, vModalities);

    Json jsResponse = {{"task_id", strTaskId},
                       {"window_id", strWindowId},
                       {"revision", 1},
                       {"state", ai::aiTaskStateCode(ai::AiTaskState::kQueued)},
                       {"replayed", false},
                       {"execution_supported",
                        (bV2 || bProduction || bQcProduction) &&
                            command.m_optFrozenDescriptor.has_value()}};
    Json jsReceipt = {{"schema", kAiTaskReceiptSchema},
                      {"project_id", strProjectId},
                      {"task_id", strTaskId},
                      {"fingerprint", strIntentFingerprint},
                      {"request_fingerprint", strRequestFingerprint},
                      {"response", jsResponse}};
    std::vector<MetaState::RawWrite> vExtraWrites;
    vExtraWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), strReceiptKey,
                                             canonicalJson(jsReceipt)));
    if (bProduction) {
        vExtraWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(), productionBindingKey(strProjectId, strTaskId),
            canonicalJson(productionBindingJson(strProjectId, strTaskId,
                                                productionEvaluation))));
    }
    if (bQcProduction) {
        vExtraWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(), qcBindingKey(strProjectId, strTaskId),
            canonicalJson(qcBindingJson(strProjectId, strTaskId, qcEvaluation,
                                        qcBinding))));
    }
    ai::MetaStateAiTaskStoreIo io(*m_meta);
    const ai::AiTaskCreateResult created = ai::createAiTask(io, command, vExtraWrites);
    if (created.m_eStatus == ai::AiStoreStatus::kStorageFailure) {
        return applyStorageFailureResult("AI 任务创建落盘失败");
    }
    if (created.m_eStatus == ai::AiStoreStatus::kInvalidRequest) {
        return applyResult(false, "invalid_request", created.m_strMessage, Json::object());
    }
    if (created.m_eStatus == ai::AiStoreStatus::kConflict) {
        return applyResult(false, "idempotency_conflict",
                           "同幂等键的任务内容不同", Json::object());
    }
    if (created.m_eStatus == ai::AiStoreStatus::kCapacityExceeded) {
        return applyResult(false, "ai_capacity_exceeded", "任务 pin 引用数超限",
                           Json::object());
    }
    if (created.m_eStatus != ai::AiStoreStatus::kApplied &&
        created.m_eStatus != ai::AiStoreStatus::kReplayed) {
        return applyStorageFailureResult("AI 任务创建未确认成功");
    }
    jsResponse["task_id"] = created.m_strTaskId;
    jsResponse["window_id"] = created.m_strWindowId;
    jsResponse["revision"] = created.m_u64Revision;
    jsResponse["replayed"] = created.m_eStatus == ai::AiStoreStatus::kReplayed;
    if (created.m_eStatus == ai::AiStoreStatus::kReplayed) {
        jsResponse["execution_supported"] = bV2 || bProduction || bQcProduction;
        jsReceipt["response"] = jsResponse;
        if (!io.writeBatch({MetaState::rawPut(MetaState::cfMeta(), strReceiptKey,
                                             canonicalJson(jsReceipt))})) {
            return applyStorageFailureResult("AI 任务回执补写失败");
        }
    }
    return applyResult(true, std::string(), std::string(), jsResponse);
}

bool DistributedEngine::enableAiAdmissionForTest(const std::string &strProjectId) {
    if (!isBoundedProject(strProjectId) || m_meta == nullptr) return false;
    const Json jsGate = {{"schema", "sp_ai_admission_v1"},
                         {"enabled", true},
                         {"fixture", "provisional"},
                         {"revision", 1}};
    return m_meta->applyBatch({MetaState::rawPut(
        MetaState::cfMeta(), aiAdmissionKey(strProjectId), canonicalJson(jsGate))});
}

bool DistributedEngine::enableAiIsolatedExecutionForTest(const std::string &strProjectId) {
    if (!isBoundedProject(strProjectId) || m_meta == nullptr) return false;
    const Json jsGate = {{"schema", "sp_ai_isolated_v1"},
                         {"enabled", true},
                         {"fixture", "isolated"},
                         {"revision", 1}};
    return m_meta->applyBatch({MetaState::rawPut(
        MetaState::cfMeta(), aiIsolatedKey(strProjectId), canonicalJson(jsGate))});
}

EngineResult DistributedEngine::aiCreateTaskAdmission(const std::string &strProjectId,
                                                      const Json &jsRequest,
                                                      const std::string &strUserId,
                                                      const std::string &strSessionDigest,
                                                      const std::string &strIdempotencyKey) {
    // 运行时闸门：项目 AI 能力（开关+端点/Profile+已登记 Worker+只读授权）未开启即拒绝。
    // 历史 provisional 夹具（仅单测直写）在下面单独识别，不进入生产语义。
    const bool bFixtureGate = aiAdmissionEnabled(*m_meta, strProjectId);
    if (!isBoundedProject(strProjectId) || strUserId.empty() || strSessionDigest.empty()) {
        return {401, {{"error", {{"code", "unauthorized"},
                                 {"message", "需要项目会话"}}}}};
    }
    if (!isIdempotencyKeyShape(strIdempotencyKey)) {
        return {400, {{"error", {{"code", "invalid_request"},
                                 {"message", "Idempotency-Key 必须是 1–128 个可打印 ASCII"}}}}};
    }
    std::vector<std::string> vAllowed = {
        "package_id", "source_version", "source_manifest_digest", "episode_index",
        "task_kind", "start_us", "end_us", "modalities", "config_revision",
        "outbound_consent"};
    const bool bProductionConsent = jsRequest.contains("activation_policy_digest") ||
                                    jsRequest.contains("activation_generation");
    const bool bQcConsent = jsRequest.contains("qc_target") ||
                            jsRequest.contains("lease_token");
    if (bProductionConsent) {
        vAllowed.push_back("activation_policy_digest");
        vAllowed.push_back("activation_generation");
    }
    if (bQcConsent) {
        if (!bProductionConsent) {
            // 生产 QC 必须同时携带批准摘要与代际；缺失直接按白名单拒绝。
            vAllowed.push_back("activation_policy_digest");
            vAllowed.push_back("activation_generation");
        }
        vAllowed.push_back("qc_target");
        vAllowed.push_back("lease_token");
    }
    if (jsRequest.contains("qc_scope")) vAllowed.push_back("qc_scope");
    if (!exactKeys(jsRequest, vAllowed)) {
        return {400, {{"error", {{"code", "invalid_request"},
                                 {"message", "创建请求字段不在白名单内"}}}}};
    }
    std::string strPackageId;
    std::string strManifestDigest;
    std::string strKind;
    std::uint64_t u64SourceVersion = 0;
    std::uint64_t u64EpisodeIndex = 0;
    std::uint64_t u64StartUs = 0;
    std::uint64_t u64EndUs = 0;
    std::uint64_t u64ConfigRevision = 0;
    bool bOutboundConsent = false;
    std::vector<std::string> vModalities;
    const auto iterModalities = jsRequest.find("modalities");
    if (!readString(jsRequest, "package_id", strPackageId) ||
        !isBoundedPackage(strPackageId) ||
        !readUint64(jsRequest, "source_version", u64SourceVersion) ||
        u64SourceVersion == 0 ||
        !readString(jsRequest, "source_manifest_digest", strManifestDigest) ||
        !ai::isAiStoreDigest(strManifestDigest) ||
        !readUint64(jsRequest, "episode_index", u64EpisodeIndex) ||
        !readString(jsRequest, "task_kind", strKind) ||
        !readUint64(jsRequest, "start_us", u64StartUs) ||
        !readUint64(jsRequest, "end_us", u64EndUs) ||
        !readUint64(jsRequest, "config_revision", u64ConfigRevision) ||
        u64ConfigRevision == 0 || !readBool(jsRequest, "outbound_consent", bOutboundConsent) ||
        iterModalities == jsRequest.end() || !ai::aiNormalizeModalities(*iterModalities,
                                                                       vModalities)) {
        return {400, {{"error", {{"code", "invalid_request"},
                                 {"message", "创建请求字段类型或范围非法"}}}}};
    }
    if (!bOutboundConsent) {
        return {400, {{"error", {{"code", "ai_consent_required"},
                                 {"message", "需要显式外发同意"}}}}};
    }
    if (u64StartUs >= u64EndUs ||
        u64EndUs - u64StartUs > ai::kAiTaskStoreMaxWindowDurationUs) {
        return {400, {{"error", {{"code", "invalid_request"},
                                 {"message", "窗口必须非空且不超过 60 秒"}}}}};
    }
    ai::AiTaskKind eKind = ai::AiTaskKind::kAnnotationCandidate;
    if (!parseKind(strKind, eKind)) {
        return {400, {{"error", {{"code", "invalid_request"},
                                 {"message", "未知任务类型"}}}}};
    }
    QcActivationBinding qcBinding;
    std::string strLeaseToken;
    if (bQcConsent) {
        if (eKind != ai::AiTaskKind::kQcAdvisory ||
            !readString(jsRequest, "lease_token", strLeaseToken) ||
            strLeaseToken.empty() || strLeaseToken.size() > 256 ||
            !readQcTarget(jsRequest, qcBinding)) {
            return {400, {{"error", {{"code", "invalid_request"},
                                     {"message", "QC 目标/审核租约形状非法"}}}}};
        }
        qcBinding.m_strLeaseDigest = tokenDigest(strLeaseToken);
        qcBinding.m_strCreatorSessionDigest = strSessionDigest;
    }
    const int64_t i64NowMs = epochMsNow();
    const ai::AiProjectActivationEvaluation productionEvaluation =
        ai::evaluateProjectAiActivation(*m_meta, strProjectId, i64NowMs);
    const ai::AiProjectActivationEvaluation qcEvaluation =
        ai::evaluateProjectAiActivation(*m_meta, strProjectId, i64NowMs,
                                        ai::AiProjectActivationPurpose::kQc,
                                        /*bAllowQcEpisode=*/true,
                                        /*bAllowQcSyncEpisode=*/true);
    const bool bProduction = eKind == ai::AiTaskKind::kAnnotationCandidate &&
                             productionEvaluation.m_bAllowed;
    const bool bQcProduction = eKind == ai::AiTaskKind::kQcAdvisory &&
                               qcEvaluation.m_bAllowed;
    const bool bQcSyncEpisode =
        bQcProduction && ai::aiProjectActivationQcIsSyncPolicy(qcEvaluation.m_record);
    const bool bQcEpisode =
        bQcProduction && !bQcSyncEpisode &&
        ai::aiProjectActivationQcIsEpisodePolicy(qcEvaluation.m_record);
    const bool bQcWholeEpisode = bQcEpisode || bQcSyncEpisode;
    // 三路同步是显式 opt-in：旧 Web/旧客户端可能把未知 scope 当 legacy 发送完整窗口，
    // 因此必须在创建请求里逐字确认 episode_sync；旧/标注路径不得携带该键。
    {
        const auto iterQcScope = jsRequest.find("qc_scope");
        std::string strQcScope;
        if (iterQcScope != jsRequest.end() &&
            !readString(jsRequest, "qc_scope", strQcScope)) {
            return {400, {{"error", {{"code", "invalid_request"},
                                     {"message", "qc_scope 必须是字符串"}}}}};
        }
        if (bQcSyncEpisode) {
            if (iterQcScope == jsRequest.end() ||
                strQcScope != ai::kAiProjectActivationQcScopeEpisodeSync) {
                return {400, {{"error", {{"code", "invalid_request"},
                                         {"message", "三路同步整集创建必须显式携带 "
                                                     "qc_scope=episode_sync"}}}}};
            }
        } else if (iterQcScope != jsRequest.end()) {
            return {400, {{"error", {{"code", "invalid_request"},
                                     {"message", "qc_scope 只允许三路同步整集创建"}}}}};
        }
    }
    std::string strApprovedDigest;
    std::string strApprovedGeneration;
    if (bQcConsent) {
        // 生产 QC 只走独立 QC 激活；未批准时不得回退 isolated/provisional 路径。
        if (!bQcProduction) {
            return {409, {{"error", {{"code", "ai_disabled"},
                                     {"message", "项目 QC 外发未批准"}}}}};
        }
        if (!readString(jsRequest, "activation_policy_digest", strApprovedDigest) ||
            !readString(jsRequest, "activation_generation", strApprovedGeneration) ||
            strApprovedDigest != qcEvaluation.m_strPolicyDigest ||
            strApprovedGeneration !=
                qcEvaluation.m_record.m_strAuthorizationGeneration) {
            return {409, {{"error", {{"code", "ai_consent_conflict"},
                                     {"message", "QC 外发范围已变化，请刷新后重新确认"}}}}};
        }
        qcBinding.m_strPolicyDigest = strApprovedDigest;
        qcBinding.m_strAuthorizationGeneration = strApprovedGeneration;
        qcBinding.m_strScope =
            bQcSyncEpisode
                ? ai::kAiProjectActivationQcScopeEpisodeSync
                : (bQcEpisode ? ai::kAiProjectActivationQcScopeEpisode
                              : ai::kAiProjectActivationQcScopeSegment);
        if (bQcWholeEpisode && u64StartUs != 0) {
            return {400, {{"error", {{"code", "invalid_request"},
                                     {"message", bQcSyncEpisode
                                                     ? "三路同步整集 QC 必须从 start_us=0 开始"
                                                     : "整段 QC 必须从 start_us=0 开始"}}}}};
        }
        if (qcEvaluation.m_record.m_config.m_strModel !=
                ai::kAiProjectActivationQcModel ||
            qcEvaluation.m_record.m_config.m_strExpectedResponseModel !=
                ai::kAiProjectActivationQcModel) {
            return {409, {{"error", {{"code", "ai_disabled"},
                                     {"message", "QC 首批仍使用已验收的 R4 模型"}}}}};
        }
        if (u64ConfigRevision != qcEvaluation.m_record.m_config.m_u64Revision) {
            return {409, {{"error", {{"code", "ai_revision_conflict"},
                                     {"message", "配置版本与 QC 批准记录不一致"}}}}};
        }
        if (vModalities.size() != 1 ||
            vModalities[0] != ai::kAiProjectActivationInputModeImage) {
            return {400, {{"error", {{"code", "ai_disabled"},
                                     {"message", "QC 只接受图像输入"}}}}};
        }
        if (u64EndUs <= u64StartUs ||
            u64EndUs - u64StartUs >
                qcEvaluation.m_record.m_window.m_u64WindowUs) {
            return {400, {{"error", {{"code", "invalid_request"},
                                     {"message", "QC 窗口超过批准上限"}}}}};
        }
    } else if (bProduction || bProductionConsent) {
        if ((!bProduction || !bProductionConsent ||
             !readString(jsRequest, "activation_policy_digest", strApprovedDigest) ||
             !readString(jsRequest, "activation_generation", strApprovedGeneration) ||
             strApprovedDigest != productionEvaluation.m_strPolicyDigest ||
             strApprovedGeneration !=
                 productionEvaluation.m_record.m_strAuthorizationGeneration)) {
            return {409, {{"error", {{"code", "ai_consent_conflict"},
                                     {"message", "项目外发范围已变化，请刷新后重新确认"}}}}};
        }
        if (productionEvaluation.m_record.m_config.m_strModel != kPilotModel ||
            productionEvaluation.m_record.m_config.m_strExpectedResponseModel != kPilotModel) {
            return {409, {{"error", {{"code", "ai_disabled"},
                                     {"message", "生产标注首批仍使用已验收的 R4 模型"}}}}};
        }
        if (u64ConfigRevision != productionEvaluation.m_record.m_config.m_u64Revision) {
            return {409, {{"error", {{"code", "ai_revision_conflict"},
                                     {"message", "配置版本与批准记录不一致"}}}}};
        }
        if (vModalities.size() != 1 ||
            vModalities[0] != ai::kAiProjectActivationInputModeImage) {
            return {400, {{"error", {{"code", "ai_disabled"},
                                     {"message", "生产只接受图像输入"}}}}};
        }
        if (u64EndUs - u64StartUs >
            productionEvaluation.m_record.m_window.m_u64WindowUs) {
            return {400, {{"error", {{"code", "invalid_request"},
                                     {"message", "窗口超过批准上限"}}}}};
        }
    }
    if (!bFixtureGate && !bProduction && !bQcProduction) {
        const Json jsCapability = aiCapabilityRecord(strProjectId);
        const char *szKindFlag =
            eKind == ai::AiTaskKind::kAnnotationCandidate ? "annotation_enabled"
                                                          : "qc_enabled";
        if (!jsCapability.value(szKindFlag, false)) {
            Json jsError = {{"code", "ai_disabled"},
                            {"message", "AI 能力未对当前项目开启"},
                            {"details",
                             Json{{"execution_blocker",
                                   jsCapability.value("execution_blocker",
                                                      Json("ai_disabled"))},
                                  {"feature_revision",
                                   jsCapability.value("feature_revision", uint64_t{0})}}}};
            return {409, Json{{"error", std::move(jsError)}}};
        }
    }
    const char *szRequiredPermission =
        eKind == ai::AiTaskKind::kAnnotationCandidate ? "annotation.edit" : "quality.review";
    if (!workflowActorAllowed(strProjectId, strUserId, strSessionDigest,
                              szRequiredPermission, i64NowMs)) {
        return {403, {{"error", {{"code", "forbidden"},
                                 {"message", "需要当前有效的项目会话与权限"}}}}};
    }

    const ai::AiSourceRef source{strPackageId, u64SourceVersion, strManifestDigest};
    const std::string strTaskId =
        ai::aiTaskCreateId(strProjectId, strUserId, strIdempotencyKey);
    const ProductionActivationBinding productionBinding{strApprovedDigest, strApprovedGeneration};
    std::string strRequestFingerprint = requestIntentFingerprint(
        strProjectId, strUserId, eKind, source, u64EpisodeIndex, u64StartUs, u64EndUs,
        u64ConfigRevision, vModalities);
    if (bProduction) strRequestFingerprint = bindProductionApproval(strRequestFingerprint, productionBinding);
    if (bQcProduction) strRequestFingerprint = bindQcApproval(strRequestFingerprint, qcBinding);
    const std::string strReceiptKey = ai::aiTaskReceiptKey(strProjectId, strTaskId);
    const auto optReceipt = m_meta->getGeneric(MetaState::cfMeta(), strReceiptKey);
    if (optReceipt.has_value()) {
        Json jsReceipt;
        try {
            jsReceipt = parseJsonStrict(*optReceipt, "ai task receipt");
        } catch (const std::exception &) {
            return {503, {{"error", {{"code", "database_unavailable"},
                                     {"message", "AI 任务回执不可解析"}}}}};
        }
        std::string strReceiptProject;
        std::string strReceiptTask;
        std::string strReceiptRequestFingerprint;
        if (jsReceipt.value("schema", std::string()) != kAiTaskReceiptSchema ||
            !readString(jsReceipt, "project_id", strReceiptProject) ||
            !readString(jsReceipt, "task_id", strReceiptTask) ||
            !readString(jsReceipt, "request_fingerprint",
                        strReceiptRequestFingerprint) ||
            strReceiptProject != strProjectId || strReceiptTask != strTaskId) {
            return {503, {{"error", {{"code", "database_unavailable"},
                                     {"message", "AI 任务回执损坏"}}}}};
        }
        if (strReceiptRequestFingerprint != strRequestFingerprint) {
            return {409, {{"error", {{"code", "idempotency_conflict"},
                                     {"message", "同幂等键的任务意图不同"}}}}};
        }
        Json jsResponse = jsReceipt.value("response", Json::object());
        jsResponse["replayed"] = true;
        jsResponse["admission"] =
            (bProduction || bQcProduction)
                ? "production"
                : (bFixtureGate ? "provisional_fixture" : "feature_gate");
        return {201, jsResponse};
    }

    Json jsConfig;
    std::string strConfigDigest;
    std::string strConfigMessage;
    if (!readCurrentConfigForAdmission(*m_meta, u64ConfigRevision, jsConfig,
                                       strConfigDigest, strConfigMessage)) {
        return {409, {{"error", {{"code", "ai_revision_conflict"},
                                 {"message", strConfigMessage}}}}};
    }
    std::string strProtocol;
    std::string strBaseUrl;
    std::string strModel;
    std::string strExpectedModel;
    if (!readString(jsConfig, "protocol", strProtocol) ||
        !readString(jsConfig, "base_url", strBaseUrl) ||
        !readString(jsConfig, "model", strModel) ||
        !readString(jsConfig, "expected_response_model", strExpectedModel) ||
        (strProtocol != ai::kOpenAiProtocol &&
         !((bProduction || bQcProduction || aiIsolatedEnabled(*m_meta, strProjectId)) &&
           strProtocol == ai::kOpenAiChatCompletionsProtocol)) ||
        strBaseUrl.empty() || strModel.empty() || strExpectedModel.empty()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "OpenAI 配置记录不完整"}}}}};
    }
    if (bProduction) {
        // 与 apply 路径一致：从同一份冻结记录 typed 解析全部契约字段，确保
        // 含推理/窗口元数据的配置摘要与批准绑定一致。
        ai::AiProjectConfigSnapshot configSnapshot;
        std::string strSnapshotMessage;
        if (!ai::parseAiProjectConfigRecord(canonicalJson(jsConfig), configSnapshot,
                                            strSnapshotMessage) ||
            configSnapshot.m_u64Revision != u64ConfigRevision) {
            return {409, {{"error", {{"code", "ai_disabled"},
                                     {"message", "当前配置无法按批准契约解析"}}}}};
        }
        const ai::AiProjectActivationConfigBinding &configBinding =
            productionEvaluation.m_record.m_config;
        if (ai::aiProjectConfigDigest(configSnapshot) != configBinding.m_strSha256 ||
            configSnapshot.m_strBaseUrl != configBinding.m_strBaseUrl ||
            configSnapshot.m_strProtocol != configBinding.m_strProtocol ||
            configSnapshot.m_strModel != configBinding.m_strModel ||
            configSnapshot.m_strExpectedResponseModel !=
                configBinding.m_strExpectedResponseModel ||
            configSnapshot.m_strOutputMode != configBinding.m_strOutputMode ||
            configSnapshot.m_strChatTokenField != configBinding.m_strChatTokenField) {
            return {409, {{"error", {{"code", "ai_disabled"},
                                     {"message", "当前配置不再匹配批准契约"}}}}};
        }
    } else if (bQcProduction) {
        ai::AiProjectConfigSnapshot configSnapshot;
        std::string strSnapshotMessage;
        if (!ai::parseAiProjectConfigRecord(canonicalJson(jsConfig), configSnapshot,
                                            strSnapshotMessage) ||
            configSnapshot.m_u64Revision != u64ConfigRevision) {
            return {409, {{"error", {{"code", "ai_disabled"},
                                     {"message", "当前配置无法按 QC 批准契约解析"}}}}};
        }
        const ai::AiProjectActivationConfigBinding &configBinding =
            qcEvaluation.m_record.m_config;
        if (ai::aiProjectConfigDigest(configSnapshot) != configBinding.m_strSha256 ||
            configSnapshot.m_strBaseUrl != configBinding.m_strBaseUrl ||
            configSnapshot.m_strProtocol != configBinding.m_strProtocol ||
            configSnapshot.m_strModel != configBinding.m_strModel ||
            configSnapshot.m_strExpectedResponseModel !=
                configBinding.m_strExpectedResponseModel ||
            configSnapshot.m_strOutputMode != configBinding.m_strOutputMode ||
            configSnapshot.m_strChatTokenField != configBinding.m_strChatTokenField) {
            return {409, {{"error", {{"code", "ai_disabled"},
                                     {"message", "当前配置不再匹配 QC 批准契约"}}}}};
        }
    }

    ai::AiTaskInputRequest inputRequest;
    inputRequest.m_strProjectId = strProjectId;
    inputRequest.m_strPackageId = strPackageId;
    inputRequest.m_u64SourceVersion = u64SourceVersion;
    inputRequest.m_strSourceManifestDigest = strManifestDigest;
    inputRequest.m_u64EpisodeIndex = u64EpisodeIndex;
    inputRequest.m_eKind = eKind;
    ai::AiTaskInputResult input = prepareAiTaskInput(inputRequest);
    switch (input.m_eStatus) {
        case ai::AiTaskInputStatus::kOk:
            break;
        case ai::AiTaskInputStatus::kTransient:
            return {503, {{"error", {{"code", "ai_input_transient"},
                                     {"message", input.m_strMessage}}}}};
        case ai::AiTaskInputStatus::kUnavailable:
            return {503, {{"error", {{"code", "database_unavailable"},
                                     {"message", input.m_strMessage}}}}};
        case ai::AiTaskInputStatus::kInvalidRequest:
            return {400, {{"error", {{"code", "invalid_request"},
                                     {"message", input.m_strMessage}}}}};
        case ai::AiTaskInputStatus::kNotFound:
        case ai::AiTaskInputStatus::kUnauthorized:
            return {404, {{"error", {{"code", "not_found"},
                                     {"message", "任务输入不存在"}}}}};
        case ai::AiTaskInputStatus::kStale:
            return {409, {{"error", {{"code", "ai_stale"},
                                     {"message", input.m_strMessage}}}}};
        case ai::AiTaskInputStatus::kIncomplete:
            return {409, {{"error", {{"code", "ai_incomplete"},
                                     {"message", input.m_strMessage}}}}};
    }
    if (u64StartUs >= u64EndUs ||
        u64EndUs > input.m_input.m_u64EpisodeDurationUs ||
        u64EndUs - u64StartUs > ai::kAiTaskStoreMaxWindowDurationUs) {
        return {400, {{"error", {{"code", "invalid_request"},
                                 {"message", "窗口必须非空且有界"}}}}};
    }
    if (eKind == ai::AiTaskKind::kQcAdvisory) {
        std::vector<ai::AiQcSegment> vSegments;
        const ai::AiTaskInputResult segmented = ai::readAiQcSegmentsForWindow(
            *m_meta, input.m_input, u64StartUs, u64EndUs,
            [this, &strProjectId](const std::string &strBlobId, std::string &strOut,
                                  std::uint64_t u64MaxBytes, bool *pbTooLarge) {
                return readBlobFromMetadata(strProjectId, strBlobId, strOut,
                                            u64MaxBytes, pbTooLarge);
            },
            vSegments, /*bRequireAllEvents=*/bQcWholeEpisode,
            /*bQcSyncEpisode=*/bQcSyncEpisode);
        switch (segmented.m_eStatus) {
            case ai::AiTaskInputStatus::kOk:
                break;
            case ai::AiTaskInputStatus::kTransient:
                return {503, {{"error", {{"code", "ai_input_transient"},
                                         {"message", segmented.m_strMessage}}}}};
            case ai::AiTaskInputStatus::kUnavailable:
                return {503, {{"error", {{"code", "database_unavailable"},
                                         {"message", segmented.m_strMessage}}}}};
            case ai::AiTaskInputStatus::kInvalidRequest:
                return {400, {{"error", {{"code", "invalid_request"},
                                         {"message", segmented.m_strMessage}}}}};
            case ai::AiTaskInputStatus::kNotFound:
            case ai::AiTaskInputStatus::kUnauthorized:
                return {404, {{"error", {{"code", "not_found"},
                                         {"message", "QC 标注工件不存在"}}}}};
            case ai::AiTaskInputStatus::kStale:
                return {409, {{"error", {{"code", "ai_stale"},
                                         {"message", segmented.m_strMessage}}}}};
            case ai::AiTaskInputStatus::kIncomplete:
                return {409, {{"error", {{"code", "ai_incomplete"},
                                         {"message", segmented.m_strMessage}}}}};
        }
        input.m_input.m_vQcSegments = std::move(vSegments);
        if (bQcProduction) {
            const std::size_t nMaxSegments = bQcWholeEpisode
                                                 ? ai::kAiTaskStoreMaxQcSegments
                                                 : ai::kAiProjectActivationQcMaxSegments;
            if (input.m_input.m_vQcSegments.empty() ||
                input.m_input.m_vQcSegments.size() > nMaxSegments) {
                return {400, {{"error", {{"code", "invalid_request"},
                                         {"message", bQcWholeEpisode
                                                         ? "整集 QC 必须包含非空完整标注且满足任务协议容量"
                                                         : "QC 窗口必须包含 1..3 条冻结 segment"}}}}};
            }
        }
    }
    if (bQcProduction) {
        if (bQcWholeEpisode &&
            u64EndUs != input.m_input.m_u64EpisodeDurationUs) {
            return {400, {{"error", {{"code", "invalid_request"},
                                     {"message", bQcSyncEpisode
                                                     ? "三路同步整集 QC 必须覆盖到集时长"
                                                     : "整段 QC 必须覆盖到集时长"}}}}};
        }
        if (bQcSyncEpisode && input.m_input.m_u64EpisodeDurationUs >
                                  ai::kAiProjectActivationQcEpisodeMaxWindowUs) {
            return {400, {{"error", {{"code", "invalid_request"},
                                     {"message", "三路同步整集时长超过 20 秒批准上限"}}}}};
        }
        if (input.m_input.m_strSubmissionId != qcBinding.m_strSubmissionId ||
            input.m_input.m_u64Round != qcBinding.m_u64Round ||
            input.m_input.m_strAnnotationDigest != qcBinding.m_strAnnotationDigest ||
            input.m_input.m_strQcReportSha256 != qcBinding.m_strQcRefSha256) {
            return {409, {{"error", {{"code", "ai_stale"},
                                     {"message", "QC 目标与当前提交/轮次不一致"}}}}};
        }
        std::string strHoldCode;
        if (!verifyQcReviewHold(*m_meta, strProjectId,
                                input.m_input.m_source.m_strPackageId,
                                input.m_input.m_u64EpisodeIndex, strUserId,
                                qcBinding.m_strLeaseDigest,
                                qcBinding.m_strCreatorSessionDigest, i64NowMs,
                                strHoldCode)) {
            return {409, {{"error", {{"code", strHoldCode},
                                     {"message", "QC 审核租约/会话已失效，请重新领取并确认"}}}}};
        }
    }
    const std::string strEpisodeId = std::to_string(input.m_input.m_u64EpisodeIndex);
    const std::string strWindowId =
        ai::aiWindowId(strTaskId, strEpisodeId, u64StartUs, u64EndUs);
    std::string strConsentDigest = ai::aiTaskConsentDigest(
        strProjectId, strUserId, u64ConfigRevision, strConfigDigest, input.m_input.m_source,
        input.m_input.m_u64EpisodeIndex, u64StartUs, u64EndUs, eKind, vModalities);
    if (bProduction) strConsentDigest = bindProductionApproval(strConsentDigest, productionBinding);
    if (bQcProduction) strConsentDigest = bindQcApproval(strConsentDigest, qcBinding);
    const Json jsPreviewEvidence = {
        {"preview_package_id", input.m_input.m_strPreviewPackageId},
        {"preview_version", input.m_input.m_u64PreviewVersion},
        {"preview_manifest_digest", input.m_input.m_strPreviewManifestDigest},
        {"index_blob_id", input.m_input.m_strPreviewIndexBlobId},
        {"index_sha256", input.m_input.m_strPreviewIndexSha256},
        {"episode_index", input.m_input.m_u64EpisodeIndex},
        {"episode_duration_us", input.m_input.m_u64EpisodeDurationUs}};
    // 隔离 pilot 与生产标注共用同一条冻结描述符构建路径：pilot 用固定常量，生产用
    // 项目激活记录中的相机/标签/窗口/预算与精确 R4 Chat 契约（不含 pilot 常量）。
    bool bFrozenV2 = false;
    ai::AiFrozenExecutionDescriptor frozenDescriptor;
    if (bProduction || bQcProduction ||
        (aiIsolatedEnabled(*m_meta, strProjectId) && !bFixtureGate)) {
        if (!bProduction && !bQcProduction) {
            const bool bPilotKind = eKind == ai::AiTaskKind::kAnnotationCandidate ||
                                    eKind == ai::AiTaskKind::kQcAdvisory;
            const bool bPilotShape = bPilotKind && u64EpisodeIndex == 0 &&
                                     u64StartUs == 0 && u64EndUs == 5000000 &&
                                     vModalities.size() == 1 && vModalities[0] == "image";
            const bool bPilotConfig =
                jsConfig.value("protocol", std::string()) == "chat_completions" &&
                jsConfig.value("base_url", std::string()) == ai::kOpenAiNamedBaseUrl &&
                jsConfig.value("model", std::string()) == kPilotModel &&
                jsConfig.value("expected_response_model", std::string()) == kPilotModel &&
                jsConfig.value("output_mode", std::string()) == "prompt_json" &&
                jsConfig.value("chat_token_field", std::string()) == "max_tokens";
            if (!bPilotShape || !bPilotConfig) {
                return {409, {{"error", {{"code", "ai_disabled"},
                                         {"message", "隔离 pilot 仅接受 staged episode0 [0,5s)、"
                                                     "image-only 与精确 R4 Chat 配置"},
                                         {"details", Json{{"pilot_shape", bPilotShape},
                                                          {"pilot_config", bPilotConfig}}}}}}};
            }
        }
        ai::AiFrozenDescriptorRequest descriptorRequest;
        descriptorRequest.m_input = inputRequest;
        descriptorRequest.m_bQcWholeEpisode = bQcWholeEpisode;
        descriptorRequest.m_bQcSyncEpisode = bQcSyncEpisode;
        descriptorRequest.m_evidence.m_strPreviewPackageId =
            jsPreviewEvidence.value("preview_package_id", std::string());
        descriptorRequest.m_evidence.m_u64PreviewVersion =
            jsPreviewEvidence.value("preview_version", uint64_t{0});
        descriptorRequest.m_evidence.m_strPreviewManifestDigest =
            jsPreviewEvidence.value("preview_manifest_digest", std::string());
        descriptorRequest.m_evidence.m_strIndexBlobId =
            jsPreviewEvidence.value("index_blob_id", std::string());
        descriptorRequest.m_evidence.m_strIndexSha256 =
            jsPreviewEvidence.value("index_sha256", std::string());
        descriptorRequest.m_evidence.m_u64EpisodeIndex =
            jsPreviewEvidence.value("episode_index", uint64_t{0});
        descriptorRequest.m_evidence.m_u64EpisodeDurationUs =
            jsPreviewEvidence.value("episode_duration_us", uint64_t{0});
        descriptorRequest.m_strTaskId = strTaskId;
        descriptorRequest.m_strWindowId = strWindowId;
        descriptorRequest.m_u64StartUs = u64StartUs;
        descriptorRequest.m_u64EndUs = u64EndUs;
        if (bProduction || bQcProduction) {
            const ai::AiProjectActivationRecord &record =
                bQcProduction ? qcEvaluation.m_record : productionEvaluation.m_record;
            if (bQcSyncEpisode) {
                descriptorRequest.m_vCameraKeys = record.m_vCameraKeys;
            } else {
                descriptorRequest.m_strCameraKey = record.m_strCamera;
            }
            descriptorRequest.m_strProtocol = ai::kOpenAiChatCompletionsProtocol;
            descriptorRequest.m_strOutputMode = ai::kOpenAiOutputModePromptJson;
            descriptorRequest.m_strBaseUrl = record.m_config.m_strBaseUrl;
            descriptorRequest.m_strModel = record.m_config.m_strModel;
            descriptorRequest.m_strExpectedResponseModel =
                record.m_config.m_strExpectedResponseModel;
            descriptorRequest.m_u64MaxOutputTokens =
                record.m_window.m_u64MaxOutputTokens;
            descriptorRequest.m_optTemperature = std::nullopt;
            descriptorRequest.m_strChatTokenField = record.m_config.m_strChatTokenField;
            if (bQcProduction) {
                // QC 不使用标签/arms；语义 segment 来自冻结标注工件与窗口。
                descriptorRequest.m_vIntervalLabelIds.clear();
                descriptorRequest.m_vPointLabelIds.clear();
                descriptorRequest.m_vArms.clear();
            } else {
                descriptorRequest.m_vArms = {"both", "left", "right"};
                for (const ai::AiProjectActivationLabel &label : record.m_vLabels) {
                    if (label.m_strKind == ai::kAiProjectActivationLabelKindInterval) {
                        descriptorRequest.m_vIntervalLabelIds.push_back(label.m_strLabelId);
                    } else {
                        descriptorRequest.m_vPointLabelIds.push_back(label.m_strLabelId);
                    }
                }
            }
        } else {
            descriptorRequest.m_strCameraKey = kPilotCamera;
            descriptorRequest.m_strProtocol = "chat_completions";
            descriptorRequest.m_strOutputMode = "prompt_json";
            descriptorRequest.m_strBaseUrl = ai::kOpenAiNamedBaseUrl;
            descriptorRequest.m_strModel = kPilotModel;
            descriptorRequest.m_strExpectedResponseModel = kPilotModel;
            descriptorRequest.m_u64MaxOutputTokens = kPilotMaxOutputTokens;
            descriptorRequest.m_optTemperature = std::nullopt;
            descriptorRequest.m_strChatTokenField = "max_tokens";
            if (eKind == ai::AiTaskKind::kAnnotationCandidate) {
                descriptorRequest.m_vIntervalLabelIds = kPilotIntervalLabels;
                descriptorRequest.m_vPointLabelIds.clear();
                descriptorRequest.m_vArms = {"left"};
            } else {
                // QC：标签/arms 为空；完整语义 segment 由冻结标注工件读取后随描述符落盘。
                descriptorRequest.m_vIntervalLabelIds.clear();
                descriptorRequest.m_vPointLabelIds.clear();
                descriptorRequest.m_vArms.clear();
            }
        }
        const ai::AiTaskInputBlobReader fnReadBlob =
            [this, &strProjectId](const std::string &strBlobId, std::string &strOut,
                                  std::uint64_t u64MaxBytes, bool *pbTooLarge) {
                return readBlobFromMetadata(strProjectId, strBlobId, strOut, u64MaxBytes,
                                            pbTooLarge);
            };
        const ai::AiTaskInputResult built = ai::buildAiFrozenExecutionDescriptor(
            *m_meta, descriptorRequest, fnReadBlob, frozenDescriptor);
        if (built.m_eStatus != ai::AiTaskInputStatus::kOk) {
            int nStatus = 503;
            std::string strCode = "ai_input_unavailable";
            switch (built.m_eStatus) {
                case ai::AiTaskInputStatus::kInvalidRequest:
                    nStatus = 400; strCode = "invalid_request"; break;
                case ai::AiTaskInputStatus::kNotFound:
                case ai::AiTaskInputStatus::kUnauthorized:
                    nStatus = 404; strCode = "not_found"; break;
                case ai::AiTaskInputStatus::kStale:
                    nStatus = 409; strCode = "ai_stale"; break;
                case ai::AiTaskInputStatus::kIncomplete:
                    nStatus = 409; strCode = "ai_incomplete"; break;
                case ai::AiTaskInputStatus::kTransient:
                    nStatus = 503; strCode = "ai_input_transient"; break;
                case ai::AiTaskInputStatus::kUnavailable:
                    nStatus = 503; strCode = "database_unavailable"; break;
                case ai::AiTaskInputStatus::kOk:
                    break;
            }
            return {nStatus, {{"error", {{"code", strCode},
                                         {"message", built.m_strMessage}}}}};
        }
        bFrozenV2 = true;
    }
    Json jsCommand = {
        {"op", bQcProduction
                   ? (bQcSyncEpisode
                          ? cmd::kAiTaskCreateQcSyncEpisodeV1
                          : (bQcEpisode ? cmd::kAiTaskCreateQcEpisodeV1
                                        : cmd::kAiTaskCreateQcV1))
                   : (bProduction ? kAiTaskCreateProductionV1 : cmd::kAiTaskCreateV1)},
        {"cv", bQcProduction
                   ? (bQcSyncEpisode
                          ? cmd::kAiQcSyncEpisodeCommandVersion
                          : (bQcEpisode ? cmd::kAiQcEpisodeCommandVersion
                                        : cmd::kAiQcActivationCommandVersion))
                   : (bProduction ? kAiProductionCommandVersion
                                  : cmd::kAiOpenAiCommandVersion)},
        {"project_id", strProjectId},
        {"task_id", strTaskId},
        {"window_id", strWindowId},
        {"created_at_ms", i64NowMs},
        {"kind", ai::aiTaskKindCode(eKind)},
        {"source", ai::aiSourceRefJson(input.m_input.m_source)},
        {"episode_index", input.m_input.m_u64EpisodeIndex},
        {"input_digest", input.m_input.m_strInputDigest},
        {"start_us", u64StartUs},
        {"end_us", u64EndUs},
        {"qc_annotation", input.m_input.m_strQcAnnotationBlobId.empty()
                              ? Json(nullptr)
                              : Json{{"blob_id", input.m_input.m_strQcAnnotationBlobId},
                                     {"path", input.m_input.m_strAnnotationPath},
                                     {"sha256", input.m_input.m_strQcAnnotationSha256}}},
        {"qc_segments", [&input]() {
             Json js = Json::array();
             for (const ai::AiQcSegment &segment : input.m_input.m_vQcSegments) {
                 js.push_back(Json{{"event_id", segment.m_strEventId},
                                   {"start_us", segment.m_u64StartUs},
                                   {"end_us", segment.m_u64EndUs}});
             }
             return js;
         }()},
        {"preview_evidence", jsPreviewEvidence},
        {"modalities", vModalities},
        {"config_revision", u64ConfigRevision},
        {"config_digest", strConfigDigest},
        {"consent_digest", strConsentDigest},
        {"idempotency_key", strIdempotencyKey},
        {"request_authorization", Json{{"project_id", strProjectId},
                                       {"user_id", strUserId},
                                       {"session_digest", strSessionDigest},
                                       {"permission", szRequiredPermission},
                                       {"purpose", "ai.task.create"},
                                       {"now_ms", i64NowMs}}}};
    if (bQcSyncEpisode) {
        jsCommand["qc_scope"] = ai::kAiProjectActivationQcScopeEpisodeSync;
    }
    if (bFrozenV2) {
        jsCommand["op"] = bQcProduction
                              ? (bQcSyncEpisode
                                     ? cmd::kAiTaskCreateQcSyncEpisodeV1
                                     : (bQcEpisode ? cmd::kAiTaskCreateQcEpisodeV1
                                                   : cmd::kAiTaskCreateQcV1))
                              : (bProduction ? kAiTaskCreateProductionV1
                                             : cmd::kAiTaskCreateV2);
        jsCommand["cv"] = bQcProduction
                              ? (bQcSyncEpisode
                                     ? cmd::kAiQcSyncEpisodeCommandVersion
                                     : (bQcEpisode ? cmd::kAiQcEpisodeCommandVersion
                                                   : cmd::kAiQcActivationCommandVersion))
                              : (bProduction ? kAiProductionCommandVersion
                                             : cmd::kAiFrozenTaskCommandVersion);
        jsCommand["frozen_descriptor"] = ai::aiFrozenDescriptorJson(frozenDescriptor);
        jsCommand["frozen_descriptor_digest"] =
            ai::aiFrozenDescriptorDigest(frozenDescriptor);
    }
    if (bProduction) {
        jsCommand[kAiProductionActivationField] =
            Json{{"policy_digest", productionEvaluation.m_strPolicyDigest},
                 {"authorization_generation",
                  productionEvaluation.m_record.m_strAuthorizationGeneration}};
    }
    if (bQcProduction) {
        jsCommand[kAiQcActivationField] =
            Json{{"policy_digest", qcEvaluation.m_strPolicyDigest},
                 {"authorization_generation",
                  qcEvaluation.m_record.m_strAuthorizationGeneration}};
        jsCommand[kAiQcTargetField] =
            Json{{"submission_id", qcBinding.m_strSubmissionId},
                 {"round", qcBinding.m_u64Round},
                 {"annotation_digest", qcBinding.m_strAnnotationDigest},
                 {"qc_ref_sha256", qcBinding.m_strQcRefSha256}};
        jsCommand["lease_digest"] = qcBinding.m_strLeaseDigest;
        jsCommand["creator_session_digest"] = strSessionDigest;
    }
    return translateAiTaskAdmissionCommit(
        commit(dumpJson(jsCommand)),
        (bProduction || bQcProduction)
            ? "production"
            : (bFixtureGate ? "provisional_fixture" : "feature_gate"));
}

std::string DistributedEngine::applyAiWindowResultV1(const Json &jsCmd) {
    const auto iterAuth = jsCmd.find("worker_authorization");
    if (iterAuth == jsCmd.end() || !iterAuth->is_object()) {
        return applyResult(false, "forbidden", "缺少执行身份上下文", Json::object());
    }
    const Json &jsAuth = *iterAuth;
    std::string strAuthProject;
    std::string strProjectId;
    std::string strTaskId;
    std::string strWindowId;
    std::string strUser;
    std::string strSession;
    std::string strPermission;
    std::int64_t i64NowMs = 0;
    if (!readString(jsAuth, "project_id", strAuthProject) ||
        !readString(jsAuth, "user_id", strUser) ||
        !readString(jsAuth, "session_digest", strSession) ||
        !readString(jsAuth, "permission", strPermission) ||
        !readInt64(jsAuth, "now_ms", i64NowMs) || !isBoundedProject(strAuthProject) ||
        strPermission != "ai.execute" ||
        !readString(jsCmd, "project_id", strProjectId) ||
        strProjectId != strAuthProject ||
        !readString(jsCmd, "task_id", strTaskId) ||
        !readString(jsCmd, "window_id", strWindowId) ||
        !ai::isAiStoreId(strTaskId) || !ai::isAiStoreId(strWindowId)) {
        return applyResult(false, "forbidden", "需要专用项目 AI 执行身份", Json::object());
    }
    const bool bProduction = isProductionCommand(jsCmd);
    const bool bQcProduction = isQcCommandVersion(jsCmd);
    const bool bQcEpisode = isQcEpisodeCommandVersion(jsCmd);
    const bool bQcSyncEpisode = isQcSyncEpisodeCommandVersion(jsCmd);
    ai::AiProjectActivationEvaluation productionEvaluation;
    ai::AiProjectActivationEvaluation qcEvaluation;
    ProductionActivationBinding productionBinding;
    QcActivationBinding qcBinding;
    bool bIdentityOk = false;
    if (bProduction) {
        if (!readProductionActivationField(jsCmd, productionBinding)) {
            return applyResult(false, "invalid_request", "缺少生产批准绑定", Json::object());
        }
        productionEvaluation =
            ai::evaluateProjectAiActivation(*m_meta, strProjectId, i64NowMs);
        bIdentityOk = productionWorkerMatches(*m_meta, productionEvaluation, strProjectId,
                                              strUser, strSession, i64NowMs);
    } else if (bQcProduction) {
        if (!readQcActivationField(jsCmd, qcBinding)) {
            return applyResult(false, "invalid_request", "缺少 QC 批准绑定", Json::object());
        }
        qcBinding.m_strScope =
            bQcSyncEpisode
                ? ai::kAiProjectActivationQcScopeEpisodeSync
                : (bQcEpisode ? ai::kAiProjectActivationQcScopeEpisode
                              : ai::kAiProjectActivationQcScopeSegment);
        qcEvaluation = ai::evaluateProjectAiActivation(
            *m_meta, strProjectId, i64NowMs, ai::AiProjectActivationPurpose::kQc,
            /*bAllowQcEpisode=*/bQcEpisode || bQcSyncEpisode,
            /*bAllowQcSyncEpisode=*/bQcSyncEpisode);
        bIdentityOk = productionWorkerMatches(*m_meta, qcEvaluation, strProjectId, strUser,
                                              strSession, i64NowMs);
    } else {
        bIdentityOk =
            aiWorkerIdentityAllowed(strProjectId, strUser, strSession, i64NowMs);
    }
    if (!bIdentityOk) {
        return applyResult(false, "forbidden", "需要专用项目 AI 执行身份", Json::object());
    }
    std::string strOutcome;
    if (!readString(jsCmd, "outcome", strOutcome)) {
        return applyResult(false, "invalid_request", "结果字段类型非法", Json::object());
    }
    ai::AiWindowOutcome eOutcome = ai::AiWindowOutcome::kInvalid;
    if (!parseWindowOutcome(strOutcome, eOutcome)) {
        return applyResult(false, "invalid_request", "未知结果类型", Json::object());
    }
    const bool bSucceeded = eOutcome == ai::AiWindowOutcome::kSucceeded;
    std::vector<std::string> vAllowed = {
        "op", "cv", "project_id", "task_id", "window_id", "attempt",
        "lease_digest", "call_key", "outcome", "worker_authorization"};
    if (bProduction) vAllowed.push_back(kAiProductionActivationField);
    if (bQcProduction) vAllowed.push_back(kAiQcActivationField);
    if (bSucceeded) {
        vAllowed.push_back("request_digest");
        vAllowed.push_back("evidence_digest");
        vAllowed.push_back("result");
        if (jsCmd.contains("error_code")) vAllowed.push_back("error_code");
    } else {
        vAllowed.push_back("error_code");
    }
    if (!exactKeys(jsCmd, vAllowed)) {
        return applyResult(false, "invalid_request", "结果字段不在白名单内", Json::object());
    }
    std::uint64_t u64Attempt = 0;
    std::string strLeaseDigest;
    std::string strCallKey;
    std::string strErrorCode;
    std::string strRequestDigest;
    std::string strEvidenceDigest;
    Json jsResult = Json::object();
    if (!readUint64(jsCmd, "attempt", u64Attempt) || u64Attempt == 0 ||
        !readString(jsCmd, "lease_digest", strLeaseDigest) ||
        !ai::isAiStoreDigest(strLeaseDigest) ||
        !readString(jsCmd, "call_key", strCallKey) || !ai::isAiStoreId(strCallKey)) {
        return applyResult(false, "invalid_request", "结果字段类型非法", Json::object());
    }
    if (bSucceeded) {
        const auto iterResult = jsCmd.find("result");
        if (!readString(jsCmd, "request_digest", strRequestDigest) ||
            !ai::isAiStoreDigest(strRequestDigest) ||
            !readString(jsCmd, "evidence_digest", strEvidenceDigest) ||
            !ai::isAiStoreDigest(strEvidenceDigest) || iterResult == jsCmd.end() ||
            !iterResult->is_object()) {
            return applyResult(false, "invalid_request", "成功结果字段类型非法",
                               Json::object());
        }
        jsResult = *iterResult;
        const auto iterError = jsCmd.find("error_code");
        if (iterError != jsCmd.end() && !iterError->is_null() &&
            (!iterError->is_string() || !iterError->get<std::string>().empty())) {
            return applyResult(false, "invalid_request", "成功结果不得携带 error_code",
                               Json::object());
        }
    } else {
        if (!readString(jsCmd, "error_code", strErrorCode) ||
            !isKnownResultErrorCode(strErrorCode)) {
            return applyResult(false, "invalid_request", "error_code 不在有限集合内",
                               Json::object());
        }
    }

    ai::MetaStateAiTaskStoreIo io(*m_meta);
    const ai::AiTaskReadResult task = ai::getAiTask(io, strProjectId, strTaskId);
    if (!task.m_bOk) {
        return applyStorageFailureResult("冻结任务读取失败");
    }
    if (!task.m_bFound) {
        return applyResult(false, "not_found", "任务不存在", Json::object());
    }
    if (task.m_task.m_strWindowId != strWindowId ||
        task.m_task.m_u64Attempt != u64Attempt ||
        task.m_task.m_strOwnerUserId != strUser) {
        return applyResult(false, "ai_lease_conflict", "任务/窗口/attempt/worker 不匹配",
                           Json::object());
    }
    {
        QcActivationBinding markerBinding;
        const QcMarkerStatus markerStatus =
            readQcMarker(*m_meta, strProjectId, strTaskId, markerBinding);
        if (markerStatus == QcMarkerStatus::kCorrupt ||
            (markerStatus == QcMarkerStatus::kOk) != bQcProduction ||
            (markerStatus == QcMarkerStatus::kOk &&
             !qcScopeMatchesCommand(markerBinding.m_strScope, bQcSyncEpisode,
                                    bQcEpisode))) {
            return applyResult(false, "ai_stale", "QC 任务绑定标记与命令不匹配",
                               Json::object());
        }
    }
    if (bProduction) {
        if (task.m_task.m_eKind != ai::AiTaskKind::kAnnotationCandidate) {
            return applyResult(false, "ai_disabled", "生产只开放标注任务", Json::object());
        }
        std::string strBindingCode;
        if (!productionTaskBindingMatches(*m_meta, productionEvaluation, strProjectId,
                                          strTaskId, task.m_task, productionBinding,
                                          strBindingCode)) {
            return applyResult(false, strBindingCode, "生产批准绑定已失效", Json::object());
        }
    } else if (bQcProduction) {
        if (task.m_task.m_eKind != ai::AiTaskKind::kQcAdvisory) {
            return applyResult(false, "ai_disabled", "QC 命令只记录 QC 任务", Json::object());
        }
        QcActivationBinding stored;
        if (readQcMarker(*m_meta, strProjectId, strTaskId, stored) !=
            QcMarkerStatus::kOk) {
            return applyResult(false, "ai_stale", "QC 任务绑定缺失或损坏",
                               Json::object());
        }
        // 结果已获 begin-call 授权后，审核 hold/目标变化不阻止结构化结果落盘；读取侧
        // 会按当前流程标记 STALE。这里仍要求命令/持久/当前批准三者一致（撤销/换代拒绝）。
        std::string strBindingCode;
        if (!qcTaskBindingMatches(*m_meta, qcEvaluation, strProjectId, strTaskId,
                                  task.m_task, qcBinding, strBindingCode)) {
            return applyResult(false, strBindingCode, "QC 批准绑定已失效", Json::object());
        }
    }
    // 隔离/生产执行：结果提交（含重放）前必须证明仍是“同一次领取的同一会话”。
    if ((bProduction || bQcProduction || aiIsolatedEnabled(*m_meta, strProjectId)) &&
        task.m_task.m_optFrozenDescriptor.has_value()) {
        const ai::AiTaskLeaseReadResult lease = ai::checkAiTaskLease(
            io, strProjectId, strTaskId, strUser, strLeaseDigest, strSession, i64NowMs,
            /*bRequireRunning=*/false);
        if (lease.m_eStatus != ai::AiStoreStatus::kFound) {
            return applyResult(false, "forbidden", "领取会话或租约不匹配", Json::object());
        }
    }
    if (bSucceeded && task.m_task.m_eState == ai::AiTaskState::kSucceeded) {
        const ai::AiWindowResultRead storedResult =
            ai::getAiWindowResult(io, strProjectId, strTaskId, strWindowId);
        const ai::AiWindowReadResult window =
            ai::getAiWindow(io, strProjectId, strTaskId, strWindowId);
        if (!storedResult.m_bOk || !window.m_bOk) {
            return applyStorageFailureResult("既有成功结果读取失败");
        }
        if (!storedResult.m_bFound || !window.m_bFound ||
            window.m_window.m_strCallId != strCallKey ||
            storedResult.m_result.m_strRequestDigest != strRequestDigest ||
            storedResult.m_result.m_strEvidenceDigest != strEvidenceDigest) {
            return applyResult(false, "ai_result_conflict",
                               "任务已成功但结果身份/摘要不匹配", Json::object());
        }
        std::string strSubmittedDigest;
        try {
            strSubmittedDigest = jsonDigest(jsResult);
        } catch (const std::exception &) {
            return applyResult(false, "ai_invalid_result", "重放结果不是合法对象",
                               Json::object());
        }
        if (strSubmittedDigest != jsonDigest(storedResult.m_result.m_jsResult)) {
            return applyResult(false, "ai_result_conflict",
                               "任务已成功但结果内容不同", Json::object());
        }
        return applyResult(true, std::string(), std::string(),
                           Json{{"task_id", strTaskId},
                                {"window_id", strWindowId},
                                {"outcome", "SUCCEEDED"},
                                {"window_state", ai::aiWindowStateCode(
                                                     ai::AiWindowState::kSucceeded)},
                                {"task_state", ai::aiTaskStateCode(
                                                   ai::AiTaskState::kSucceeded)},
                                {"revision", task.m_task.m_u64Revision},
                                {"replayed", true},
                                {"result_digest",
                                 storedResult.m_result.m_strResultDigest}});
    }
    if (!bSucceeded && task.m_task.m_eState == ai::AiTaskState::kFailed) {
        // 结果已落盘但终结批次丢失：仅当窗口/call/outcome/error 与本命令一致时回放。
        const ai::AiWindowReadResult window =
            ai::getAiWindow(io, strProjectId, strTaskId, strWindowId);
        if (!window.m_bOk || !window.m_bFound || window.m_window.m_strCallId != strCallKey ||
            window.m_window.m_eState != windowStateForOutcome(eOutcome) ||
            window.m_window.m_strErrorCode != strErrorCode) {
            return applyResult(false, "ai_invalid_state", "任务已终结但结果不匹配",
                               Json::object());
        }
        return applyResult(true, std::string(), std::string(),
                           Json{{"task_id", strTaskId},
                                {"window_id", strWindowId},
                                {"window_state", ai::aiWindowStateCode(window.m_window.m_eState)},
                                {"task_state", ai::aiTaskStateCode(ai::AiTaskState::kFailed)},
                                {"revision", task.m_task.m_u64Revision},
                                {"replayed", true},
                                {"error_code", strErrorCode}});
    }
    if (task.m_task.m_eState != ai::AiTaskState::kRunning) {
        return applyResult(false, "ai_invalid_state", "任务不在运行态", Json::object());
    }
    std::string strCode;
    std::string strMessage;
    if (!verifyFrozenTaskContext(*m_meta, task.m_task, strCode, strMessage) &&
        !(bQcProduction && strCode == "ai_stale")) {
        // QC 已获授的结果允许在目标/流程变化后落盘（GET 会标记 STALE），但其它
        // 上下文缺失/损坏仍拒绝，避免把未知输入当成功。
        return applyResult(false, strCode, strMessage, Json::object());
    }

    if (bSucceeded) {
        const bool bQcTask = task.m_task.m_eKind == ai::AiTaskKind::kQcAdvisory;
        if (bQcTask && task.m_task.m_vQcSegments.empty()) {
            return applyResult(false, "ai_result_semantics_unavailable",
                               "QC 成功结果尚未开放（缺少冻结 segment）",
                               Json::object());
        }
        const ai::AiWindowCallRead call =
            ai::getAiWindowCall(io, strProjectId, strTaskId, strCallKey);
        if (!call.m_bOk) {
            return applyStorageFailureResult("已授权 call 读取失败");
        }
        if (!call.m_bFound) {
            return applyResult(false, "ai_invalid_state", "call 未经授权", Json::object());
        }
        if (call.m_call.m_strRequestDigest != strRequestDigest ||
            call.m_call.m_strEvidenceManifestDigest != strEvidenceDigest) {
            return applyResult(false, "ai_result_conflict",
                               "结果摘要与已授权 call 不一致", Json::object());
        }
        Json jsAnchor;
        try {
            jsAnchor = parseJsonStrict(call.m_call.m_strEvidenceManifestJson,
                                       "frozen evidence manifest");
        } catch (const std::exception &) {
            return applyStorageFailureResult("冻结证据锚损坏");
        }
        ai::AiResultValidation validation;
        std::map<std::string, std::string> mapLabelNames;
        EvidenceManifest manifest;
        const bool bValidated =
            bQcTask ? validateQcSuccessResult(*m_meta, task.m_task, jsAnchor, jsResult,
                                              validation, manifest, strCode, strMessage)
                    : validateAnnotationSuccessResult(*m_meta, task.m_task, jsAnchor,
                                                      jsResult, validation, mapLabelNames,
                                                      manifest, strCode, strMessage);
        if (!bValidated) {
            return applyResult(false, strCode, strMessage, Json::object());
        }
        Json jsProjection;
        try {
            jsProjection = bQcTask
                               ? buildQcResultProjection(
                                     validation, task.m_task, manifest.m_strCameraKey,
                                     task.m_task.m_source, validation.m_strDigest)
                               : buildAnnotationResultProjection(
                                     validation, task.m_task, mapLabelNames,
                                     manifest.m_strCameraKey, task.m_task.m_source,
                                     validation.m_strDigest);
        } catch (const std::exception &) {
            return applyResult(false, "ai_invalid_result", "结果投影失败",
                               Json::object());
        }
        ai::AiWindowResultCommand command;
        command.m_strProjectId = strProjectId;
        command.m_strTaskId = strTaskId;
        command.m_strWindowId = strWindowId;
        command.m_strOwnerUserId = strUser;
        command.m_u64Attempt = u64Attempt;
        command.m_strLeaseDigest = strLeaseDigest;
        command.m_strCallKey = strCallKey;
        command.m_i64NowMs = i64NowMs;
        command.m_eOutcome = eOutcome;
        command.m_strRequestDigest = strRequestDigest;
        command.m_strEvidenceManifestDigest = strEvidenceDigest;
        command.m_strResultJson = validation.m_strCanonicalJson;
        command.m_strResultDigest = validation.m_strDigest;
        command.m_strProjectionJson = canonicalJson(jsProjection);
        const ai::AiWindowSuccessResult finished =
            ai::recordAiWindowSuccessAndFinalize(io, command);
        if (finished.m_eStatus == ai::AiStoreStatus::kStorageFailure) {
            return applyStorageFailureResult("AI 成功结果落盘失败");
        }
        if (finished.m_eStatus == ai::AiStoreStatus::kLeaseExpired) {
            return applyResult(false, "ai_lease_expired", "lease 已过期", Json::object());
        }
        if (finished.m_eStatus == ai::AiStoreStatus::kLeaseConflict) {
            return applyResult(false, "ai_lease_conflict", "lease/attempt/worker 不匹配",
                               Json::object());
        }
        if (finished.m_eStatus == ai::AiStoreStatus::kResultConflict) {
            return applyResult(false, "ai_result_conflict", "同窗口已有不同结果",
                               Json::object());
        }
        if (finished.m_eStatus == ai::AiStoreStatus::kStateConflict ||
            finished.m_eStatus == ai::AiStoreStatus::kConflict) {
            return applyResult(false, "ai_invalid_state", "窗口/call 状态不匹配",
                               Json::object());
        }
        if (finished.m_eStatus == ai::AiStoreStatus::kInvalidRequest) {
            return applyResult(false, "invalid_request", finished.m_strMessage,
                               Json::object());
        }
        if (finished.m_eStatus != ai::AiStoreStatus::kApplied &&
            finished.m_eStatus != ai::AiStoreStatus::kReplayed) {
            return applyStorageFailureResult("AI 成功结果未确认成功");
        }
        return applyResult(true, std::string(), std::string(),
                           Json{{"task_id", strTaskId},
                                {"window_id", strWindowId},
                                {"outcome", "SUCCEEDED"},
                                {"window_state", ai::aiWindowStateCode(
                                                     ai::AiWindowState::kSucceeded)},
                                {"task_state", ai::aiTaskStateCode(
                                                   ai::AiTaskState::kSucceeded)},
                                {"revision", finished.m_u64Revision},
                                {"replayed",
                                 finished.m_eStatus == ai::AiStoreStatus::kReplayed},
                                {"result_digest", validation.m_strDigest},
                                {"result_ref",
                                 Json{{"task_id", strTaskId},
                                      {"window_id", strWindowId},
                                      {"result_digest", validation.m_strDigest},
                                      {"result_key", ai::aiWindowResultKey(
                                                         strProjectId, strTaskId,
                                                         strWindowId)}}},
                                {"limitations", validation.m_jsNormalized["limitations"]}});
    }

    ai::AiWindowResultCommand command;
    command.m_strProjectId = strProjectId;
    command.m_strTaskId = strTaskId;
    command.m_strWindowId = strWindowId;
    command.m_strOwnerUserId = strUser;
    command.m_u64Attempt = u64Attempt;
    command.m_strLeaseDigest = strLeaseDigest;
    command.m_strCallKey = strCallKey;
    command.m_i64NowMs = i64NowMs;
    command.m_eOutcome = eOutcome;
    command.m_strErrorCode = strErrorCode;
    const ai::AiWindowResultResult recorded = ai::recordAiWindowResult(io, command);
    if (recorded.m_eStatus == ai::AiStoreStatus::kStorageFailure) {
        return applyStorageFailureResult("AI 窗口结果落盘失败");
    }
    if (recorded.m_eStatus == ai::AiStoreStatus::kLeaseExpired) {
        return applyResult(false, "ai_lease_expired", "lease 已过期", Json::object());
    }
    if (recorded.m_eStatus == ai::AiStoreStatus::kLeaseConflict) {
        return applyResult(false, "ai_lease_conflict", "lease/attempt/worker 不匹配",
                           Json::object());
    }
    if (recorded.m_eStatus == ai::AiStoreStatus::kResultConflict) {
        return applyResult(false, "ai_result_conflict", "同窗口已有不同结果",
                           Json::object());
    }
    if (recorded.m_eStatus == ai::AiStoreStatus::kStateConflict ||
        recorded.m_eStatus == ai::AiStoreStatus::kConflict) {
        return applyResult(false, "ai_invalid_state", "窗口/call 状态不匹配",
                           Json::object());
    }
    if (recorded.m_eStatus == ai::AiStoreStatus::kInvalidRequest) {
        return applyResult(false, "invalid_request", recorded.m_strMessage, Json::object());
    }
    if (recorded.m_eStatus != ai::AiStoreStatus::kApplied &&
        recorded.m_eStatus != ai::AiStoreStatus::kReplayed) {
        return applyStorageFailureResult("AI 窗口结果未确认成功");
    }

    ai::AiTaskFinalizeCommand finalize;
    finalize.m_strProjectId = strProjectId;
    finalize.m_strTaskId = strTaskId;
    finalize.m_strOwnerUserId = strUser;
    finalize.m_u64Attempt = u64Attempt;
    finalize.m_strLeaseDigest = strLeaseDigest;
    finalize.m_i64NowMs = i64NowMs;
    finalize.m_eOutcome = ai::AiTaskOutcome::kFailed;
    const ai::AiTaskFinalizeResult finished = ai::finalizeAiTask(io, finalize);
    if (finished.m_eStatus == ai::AiStoreStatus::kStorageFailure) {
        return applyStorageFailureResult("AI 任务终结落盘失败（结果已落盘，可重试）");
    }
    if (finished.m_eStatus == ai::AiStoreStatus::kLeaseExpired) {
        return applyResult(false, "ai_lease_expired", "终结时 lease 已过期", Json::object());
    }
    if (finished.m_eStatus == ai::AiStoreStatus::kLeaseConflict) {
        return applyResult(false, "ai_lease_conflict", "终结身份不匹配", Json::object());
    }
    if (finished.m_eStatus == ai::AiStoreStatus::kStateConflict) {
        return applyResult(false, "ai_invalid_state", "任务终结状态不匹配", Json::object());
    }
    if (finished.m_eStatus != ai::AiStoreStatus::kApplied &&
        finished.m_eStatus != ai::AiStoreStatus::kReplayed) {
        return applyStorageFailureResult("AI 任务终结未确认成功");
    }
    return applyResult(true, std::string(), std::string(),
                       Json{{"task_id", strTaskId},
                            {"window_id", strWindowId},
                            {"window_state", ai::aiWindowStateCode(recorded.m_eWindowState)},
                            {"task_state", ai::aiTaskStateCode(finished.m_eTaskState)},
                            {"revision", finished.m_u64Revision},
                            {"replayed",
                             recorded.m_eStatus == ai::AiStoreStatus::kReplayed &&
                                 finished.m_eStatus == ai::AiStoreStatus::kReplayed},
                            {"error_code", strErrorCode}});
}

bool DistributedEngine::registerAiWorkerForTest(const std::string &strProjectId,
                                                 const std::string &strUserId,
                                                 const std::string &strSessionDigest) {
    if (!isBoundedProject(strProjectId) || strUserId.empty() || strSessionDigest.empty() ||
        m_meta == nullptr) {
        return false;
    }
    const Json jsWorker = {{"schema", "sp_ai_worker_v1"},
                           {"project_id", strProjectId},
                           {"user_id", strUserId},
                           {"session_digest", strSessionDigest},
                           {"enabled", true},
                           {"revision", 1}};
    return m_meta->applyBatch({MetaState::rawPut(
        MetaState::cfMeta(), aiWorkerKey(strProjectId, strUserId), canonicalJson(jsWorker))});
}

std::string DistributedEngine::applyAiTaskClaimV1(const Json &jsCmd) {
    const bool bProduction = isProductionCommand(jsCmd);
    const bool bQcProduction = isQcCommandVersion(jsCmd);
    const bool bQcEpisode = isQcEpisodeCommandVersion(jsCmd);
    const bool bQcSyncEpisode = isQcSyncEpisodeCommandVersion(jsCmd);
    // 生产（cv33/cv35/cv36/cv37）走项目激活记录 + 专用凭据；历史 provisional/isolated 语义不变。
    {
        const std::string strGateProject = stringOrEmpty(jsCmd, "project_id");
        if (!bProduction && !bQcProduction &&
            !aiAdmissionEnabled(*m_meta, strGateProject) &&
            !aiIsolatedEnabled(*m_meta, strGateProject)) {
            return applyResult(false, "ai_execution_unavailable",
                               "AI 执行快照尚未冻结，本阶段不领取真实任务",
                               Json{{"blocker", "ai_execution_descriptor_unimplemented"}});
        }
    }
    const auto iterAuth = jsCmd.find("worker_authorization");
    if (iterAuth == jsCmd.end() || !iterAuth->is_object()) {
        return applyResult(false, "forbidden", "缺少执行身份上下文", Json::object());
    }
    const Json &jsAuth = *iterAuth;
    std::string strAuthProject;
    std::string strProjectId;
    std::string strTaskId;
    std::string strUser;
    std::string strSession;
    std::string strPermission;
    std::int64_t i64NowMs = 0;
    if (!readString(jsAuth, "project_id", strAuthProject) ||
        !readString(jsAuth, "user_id", strUser) ||
        !readString(jsAuth, "session_digest", strSession) ||
        !readString(jsAuth, "permission", strPermission) ||
        !readInt64(jsAuth, "now_ms", i64NowMs) || !isBoundedProject(strAuthProject) ||
        strPermission != "ai.execute" ||
        !readString(jsCmd, "project_id", strProjectId) ||
        strProjectId != strAuthProject ||
        !readString(jsCmd, "task_id", strTaskId) || !ai::isAiStoreId(strTaskId) ||
        i64NowMs <= 0) {
        return applyResult(false, "forbidden", "需要专用项目 AI 执行身份", Json::object());
    }
    ai::AiProjectActivationEvaluation productionEvaluation;
    ai::AiProjectActivationEvaluation qcEvaluation;
    ProductionActivationBinding productionBinding;
    QcActivationBinding qcBinding;
    bool bIdentityOk = false;
    if (bProduction) {
        if (!readProductionActivationField(jsCmd, productionBinding)) {
            return applyResult(false, "invalid_request", "缺少生产批准绑定", Json::object());
        }
        productionEvaluation =
            ai::evaluateProjectAiActivation(*m_meta, strProjectId, i64NowMs);
        bIdentityOk = productionWorkerMatches(*m_meta, productionEvaluation, strProjectId,
                                              strUser, strSession, i64NowMs);
    } else if (bQcProduction) {
        if (!readQcActivationField(jsCmd, qcBinding)) {
            return applyResult(false, "invalid_request", "缺少 QC 批准绑定", Json::object());
        }
        qcBinding.m_strScope =
            bQcSyncEpisode
                ? ai::kAiProjectActivationQcScopeEpisodeSync
                : (bQcEpisode ? ai::kAiProjectActivationQcScopeEpisode
                              : ai::kAiProjectActivationQcScopeSegment);
        qcEvaluation = ai::evaluateProjectAiActivation(
            *m_meta, strProjectId, i64NowMs, ai::AiProjectActivationPurpose::kQc,
            /*bAllowQcEpisode=*/bQcEpisode || bQcSyncEpisode,
            /*bAllowQcSyncEpisode=*/bQcSyncEpisode);
        bIdentityOk = productionWorkerMatches(*m_meta, qcEvaluation, strProjectId, strUser,
                                              strSession, i64NowMs);
    } else {
        bIdentityOk =
            aiWorkerIdentityAllowed(strProjectId, strUser, strSession, i64NowMs);
    }
    if (!bIdentityOk) {
        return applyResult(false, "forbidden", "需要专用项目 AI 执行身份", Json::object());
    }
    std::vector<std::string> vAllowedClaim = {
        "op", "cv", "project_id", "task_id", "expected_attempt", "lease_digest",
        "lease_expires_ms", "production_activation", "worker_authorization"};
    if (bQcProduction) vAllowedClaim.push_back(kAiQcActivationField);
    if (!allowedKeys(jsCmd, vAllowedClaim)) {
        return applyResult(false, "invalid_request", "领取字段不在白名单内", Json::object());
    }
    std::uint64_t u64ExpectedAttempt = 0;
    const auto iterExpectedAttempt = jsCmd.find("expected_attempt");
    if (iterExpectedAttempt != jsCmd.end() &&
        !readUint64(jsCmd, "expected_attempt", u64ExpectedAttempt)) {
        return applyResult(false, "invalid_request", "expected_attempt 类型非法",
                           Json::object());
    }
    std::uint64_t u64LeaseExpiresMs = 0;
    std::string strLeaseDigest;
    if (!readString(jsCmd, "lease_digest", strLeaseDigest) ||
        !ai::isAiStoreDigest(strLeaseDigest) ||
        !readUint64(jsCmd, "lease_expires_ms", u64LeaseExpiresMs) ||
        u64LeaseExpiresMs == 0) {
        return applyResult(false, "invalid_request", "领取字段类型非法", Json::object());
    }
    ai::MetaStateAiTaskStoreIo io(*m_meta);
    const ai::AiTaskReadResult task = ai::getAiTask(io, strProjectId, strTaskId);
    if (!task.m_bOk) {
        return applyStorageFailureResult("AI 任务读取失败");
    }
    if (!task.m_bFound) {
        return applyResult(false, "not_found", "任务不存在", Json::object());
    }
    // 本地不可变 VFR 预览重绑：只有仍可新领取（QUEUED）的冻结任务要求当前
    // READY 工作区预览与描述符一致；已 RUNNING/终结的命令保持 store 的
    // replay/lease 判定，避免历史 cv27..cv37 命令重放回归。
    if (task.m_task.m_eState == ai::AiTaskState::kQueued) {
        std::string strPreviewCode;
        std::string strPreviewMessage;
        if (!verifyFrozenPreviewBinding(*m_meta, task.m_task, strPreviewCode,
                                        strPreviewMessage)) {
            return applyResult(false, strPreviewCode, strPreviewMessage, Json::object());
        }
    }
    if (bProduction || bQcProduction) {
        QcActivationBinding markerBinding;
        const QcMarkerStatus markerStatus =
            readQcMarker(*m_meta, strProjectId, strTaskId, markerBinding);
        if (markerStatus == QcMarkerStatus::kCorrupt ||
            (markerStatus == QcMarkerStatus::kOk) != bQcProduction ||
            (markerStatus == QcMarkerStatus::kOk &&
             !qcScopeMatchesCommand(markerBinding.m_strScope, bQcSyncEpisode,
                                    bQcEpisode))) {
            return applyResult(false, "ai_stale", "QC 任务绑定标记与命令不匹配",
                               Json::object());
        }
        if (bProduction) {
            if (task.m_task.m_eKind != ai::AiTaskKind::kAnnotationCandidate) {
                return applyResult(false, "ai_disabled", "生产只开放标注任务",
                                   Json::object());
            }
            std::string strCode;
            if (!productionTaskBindingMatches(*m_meta, productionEvaluation, strProjectId,
                                              strTaskId, task.m_task, productionBinding,
                                              strCode)) {
                return applyResult(false, strCode, "生产批准绑定已失效", Json::object());
            }
        } else {
            if (task.m_task.m_eKind != ai::AiTaskKind::kQcAdvisory) {
                return applyResult(false, "ai_disabled", "QC 命令只领取 QC 任务",
                                   Json::object());
            }
            QcActivationBinding stored;
            if (readQcMarker(*m_meta, strProjectId, strTaskId, stored) !=
                QcMarkerStatus::kOk) {
                return applyResult(false, "ai_stale", "QC 任务绑定缺失或损坏",
                                   Json::object());
            }
            std::string strCode;
            if (!qcTaskBindingMatches(*m_meta, qcEvaluation, strProjectId, strTaskId,
                                      task.m_task, qcBinding, strCode)) {
                return applyResult(false, strCode, "QC 批准绑定已失效", Json::object());
            }
            std::string strHoldCode;
            if (!verifyQcReviewHold(*m_meta, strProjectId,
                                    task.m_task.m_source.m_strPackageId,
                                    [&task]() {
                                        std::uint64_t u64Index = 0;
                                        std::from_chars(task.m_task.m_strEpisodeId.data(),
                                                        task.m_task.m_strEpisodeId.data() +
                                                            task.m_task.m_strEpisodeId.size(),
                                                        u64Index);
                                        return u64Index;
                                    }(),
                                    task.m_task.m_strCreatedBy,
                                    stored.m_strLeaseDigest,
                                    stored.m_strCreatorSessionDigest, i64NowMs,
                                    strHoldCode)) {
                return applyResult(false, strHoldCode, "QC 审核租约/会话已失效",
                                   Json::object());
            }
        }
    }
    ai::AiTaskClaimCommand command;
    command.m_strProjectId = strProjectId;
    command.m_strTaskId = strTaskId;
    command.m_strOwnerUserId = strUser;
    command.m_u64ExpectedAttempt = u64ExpectedAttempt;
    command.m_strLeaseDigest = strLeaseDigest;
    command.m_strSessionDigest = strSession;
    command.m_i64LeaseExpiresMs = static_cast<std::int64_t>(u64LeaseExpiresMs);
    command.m_i64NowMs = i64NowMs;
    const ai::AiTaskClaimResult claimed = ai::claimAiTask(io, command);
    if (claimed.m_eStatus == ai::AiStoreStatus::kStorageFailure) {
        return applyStorageFailureResult("AI 任务领取落盘失败");
    }
    if (claimed.m_eStatus == ai::AiStoreStatus::kNotFound) {
        return applyResult(false, "not_found", "任务不存在", Json::object());
    }
    if (claimed.m_eStatus == ai::AiStoreStatus::kLeaseConflict) {
        return applyResult(false, "ai_lease_conflict", "领取身份或 attempt 不匹配",
                           Json::object());
    }
    if (claimed.m_eStatus == ai::AiStoreStatus::kStateConflict) {
        return applyResult(false, "ai_invalid_state", "任务不在可领取状态",
                           Json::object());
    }
    if (claimed.m_eStatus == ai::AiStoreStatus::kInvalidRequest) {
        return applyResult(false, "invalid_request", claimed.m_strMessage, Json::object());
    }
    if (claimed.m_eStatus != ai::AiStoreStatus::kApplied &&
        claimed.m_eStatus != ai::AiStoreStatus::kReplayed) {
        return applyStorageFailureResult("AI 任务领取未确认成功");
    }
    return applyResult(true, std::string(), std::string(),
                       Json{{"task_id", strTaskId},
                            {"attempt", claimed.m_u64Attempt},
                            {"revision", claimed.m_u64Revision},
                            {"lease_expires_ms", u64LeaseExpiresMs},
                            {"state", "RUNNING"},
                            {"replayed",
                             claimed.m_eStatus == ai::AiStoreStatus::kReplayed}});
}

std::string DistributedEngine::applyAiWindowBeginCallV1(const Json &jsCmd) {
    const auto iterAuth = jsCmd.find("worker_authorization");
    if (iterAuth == jsCmd.end() || !iterAuth->is_object()) {
        return applyResult(false, "forbidden", "缺少执行身份上下文", Json::object());
    }
    const Json &jsAuth = *iterAuth;
    std::string strAuthProject;
    std::string strProjectId;
    std::string strTaskId;
    std::string strWindowId;
    std::string strUser;
    std::string strSession;
    std::string strPermission;
    std::int64_t i64NowMs = 0;
    if (!readString(jsAuth, "project_id", strAuthProject) ||
        !readString(jsAuth, "user_id", strUser) ||
        !readString(jsAuth, "session_digest", strSession) ||
        !readString(jsAuth, "permission", strPermission) ||
        !readInt64(jsAuth, "now_ms", i64NowMs) || !isBoundedProject(strAuthProject) ||
        strPermission != "ai.execute" ||
        !readString(jsCmd, "project_id", strProjectId) ||
        strProjectId != strAuthProject ||
        !readString(jsCmd, "task_id", strTaskId) ||
        !readString(jsCmd, "window_id", strWindowId) ||
        !ai::isAiStoreId(strTaskId) || !ai::isAiStoreId(strWindowId)) {
        return applyResult(false, "forbidden", "需要专用项目 AI 执行身份", Json::object());
    }
    const bool bProduction = isProductionCommand(jsCmd);
    const bool bQcProduction = isQcCommandVersion(jsCmd);
    const bool bQcEpisode = isQcEpisodeCommandVersion(jsCmd);
    const bool bQcSyncEpisode = isQcSyncEpisodeCommandVersion(jsCmd);
    ai::AiProjectActivationEvaluation productionEvaluation;
    ai::AiProjectActivationEvaluation qcEvaluation;
    ProductionActivationBinding productionBinding;
    QcActivationBinding qcBinding;
    bool bIdentityOk = false;
    if (bProduction) {
        if (!readProductionActivationField(jsCmd, productionBinding)) {
            return applyResult(false, "invalid_request", "缺少生产批准绑定", Json::object());
        }
        productionEvaluation =
            ai::evaluateProjectAiActivation(*m_meta, strProjectId, i64NowMs);
        bIdentityOk = productionWorkerMatches(*m_meta, productionEvaluation, strProjectId,
                                              strUser, strSession, i64NowMs);
    } else if (bQcProduction) {
        if (!readQcActivationField(jsCmd, qcBinding)) {
            return applyResult(false, "invalid_request", "缺少 QC 批准绑定", Json::object());
        }
        qcBinding.m_strScope =
            bQcSyncEpisode
                ? ai::kAiProjectActivationQcScopeEpisodeSync
                : (bQcEpisode ? ai::kAiProjectActivationQcScopeEpisode
                              : ai::kAiProjectActivationQcScopeSegment);
        qcEvaluation = ai::evaluateProjectAiActivation(
            *m_meta, strProjectId, i64NowMs, ai::AiProjectActivationPurpose::kQc,
            /*bAllowQcEpisode=*/bQcEpisode || bQcSyncEpisode,
            /*bAllowQcSyncEpisode=*/bQcSyncEpisode);
        bIdentityOk = productionWorkerMatches(*m_meta, qcEvaluation, strProjectId, strUser,
                                              strSession, i64NowMs);
    } else {
        bIdentityOk =
            aiWorkerIdentityAllowed(strProjectId, strUser, strSession, i64NowMs);
    }
    if (!bIdentityOk) {
        return applyResult(false, "forbidden", "需要专用项目 AI 执行身份", Json::object());
    }
    std::vector<std::string> vAllowedFields = {
        "op", "cv", "project_id", "task_id", "window_id", "attempt",
        "lease_digest", "call_key", "request_digest", "evidence_digest",
        "evidence_manifest", "worker_authorization"};
    if (bProduction) vAllowedFields.push_back(kAiProductionActivationField);
    if (bQcProduction) vAllowedFields.push_back(kAiQcActivationField);
    if (!exactKeys(jsCmd, vAllowedFields)) {
        return applyResult(false, "invalid_request", "begin-call 字段不在白名单内",
                           Json::object());
    }
    std::uint64_t u64Attempt = 0;
    std::string strLeaseDigest;
    std::string strCallKey;
    std::string strRequestDigest;
    std::string strEvidenceManifestDigest;
    if (!readUint64(jsCmd, "attempt", u64Attempt) || u64Attempt == 0 ||
        !readString(jsCmd, "lease_digest", strLeaseDigest) ||
        !ai::isAiStoreDigest(strLeaseDigest) ||
        !readString(jsCmd, "call_key", strCallKey) || !ai::isAiStoreId(strCallKey) ||
        !readString(jsCmd, "request_digest", strRequestDigest) ||
        !ai::isAiStoreDigest(strRequestDigest) ||
        !readString(jsCmd, "evidence_digest", strEvidenceManifestDigest) ||
        !ai::isAiStoreDigest(strEvidenceManifestDigest) || i64NowMs <= 0) {
        return applyResult(false, "invalid_request", "begin-call 字段类型非法",
                           Json::object());
    }
    const auto iterEvidence = jsCmd.find("evidence_manifest");
    if (iterEvidence == jsCmd.end() || !iterEvidence->is_object() ||
        jsonDigest(*iterEvidence) != strEvidenceManifestDigest) {
        return applyResult(false, "invalid_request", "证据清单摘要不匹配",
                           Json::object());
    }
    EvidenceManifest evidenceManifest;
    std::string strEvidenceMessage;
    if (!parseEvidenceManifest(*iterEvidence, evidenceManifest, strEvidenceMessage)) {
        return applyResult(false, "invalid_request", strEvidenceMessage, Json::object());
    }
    const std::string strEvidenceManifestJson = canonicalJson(*iterEvidence);

    ai::MetaStateAiTaskStoreIo io(*m_meta);
    const ai::AiTaskReadResult task = ai::getAiTask(io, strProjectId, strTaskId);
    if (!task.m_bOk) {
        return applyStorageFailureResult("冻结任务读取失败");
    }
    if (!task.m_bFound) {
        return applyResult(false, "not_found", "任务不存在", Json::object());
    }
    if (task.m_task.m_strWindowId != strWindowId ||
        task.m_task.m_u64Attempt != u64Attempt ||
        task.m_task.m_strOwnerUserId != strUser) {
        return applyResult(false, "ai_lease_conflict", "任务/窗口/attempt/worker 不匹配",
                           Json::object());
    }
    {
        QcActivationBinding markerBinding;
        const QcMarkerStatus markerStatus =
            readQcMarker(*m_meta, strProjectId, strTaskId, markerBinding);
        if (markerStatus == QcMarkerStatus::kCorrupt ||
            (markerStatus == QcMarkerStatus::kOk) != bQcProduction ||
            (markerStatus == QcMarkerStatus::kOk &&
             !qcScopeMatchesCommand(markerBinding.m_strScope, bQcSyncEpisode,
                                    bQcEpisode))) {
            return applyResult(false, "ai_stale", "QC 任务绑定标记与命令不匹配",
                               Json::object());
        }
    }
    // 隔离/生产执行：begin-call 前必须证明仍是“同一次领取的同一会话”。
    if (bProduction) {
        if (task.m_task.m_eKind != ai::AiTaskKind::kAnnotationCandidate) {
            return applyResult(false, "ai_disabled", "生产只开放标注任务", Json::object());
        }
        std::string strBindingCode;
        if (!productionTaskBindingMatches(*m_meta, productionEvaluation, strProjectId,
                                          strTaskId, task.m_task, productionBinding,
                                          strBindingCode)) {
            return applyResult(false, strBindingCode, "生产批准绑定已失效", Json::object());
        }
    } else if (bQcProduction) {
        if (task.m_task.m_eKind != ai::AiTaskKind::kQcAdvisory) {
            return applyResult(false, "ai_disabled", "QC 命令只执行 QC 任务", Json::object());
        }
        QcActivationBinding stored;
        if (readQcMarker(*m_meta, strProjectId, strTaskId, stored) !=
            QcMarkerStatus::kOk) {
            return applyResult(false, "ai_stale", "QC 任务绑定缺失或损坏",
                               Json::object());
        }
        std::string strBindingCode;
        if (!qcTaskBindingMatches(*m_meta, qcEvaluation, strProjectId, strTaskId,
                                  task.m_task, qcBinding, strBindingCode)) {
            return applyResult(false, strBindingCode, "QC 批准绑定已失效", Json::object());
        }
        std::uint64_t u64EpisodeIndex = 0;
        const auto parsedEpisode =
            std::from_chars(task.m_task.m_strEpisodeId.data(),
                            task.m_task.m_strEpisodeId.data() +
                                task.m_task.m_strEpisodeId.size(),
                            u64EpisodeIndex);
        std::string strHoldCode;
        if (parsedEpisode.ec != std::errc() ||
            !verifyQcReviewHold(*m_meta, strProjectId,
                                task.m_task.m_source.m_strPackageId, u64EpisodeIndex,
                                task.m_task.m_strCreatedBy, stored.m_strLeaseDigest,
                                stored.m_strCreatorSessionDigest, i64NowMs,
                                strHoldCode)) {
            return applyResult(false,
                               strHoldCode.empty() ? "ai_lease_conflict" : strHoldCode,
                               "QC 审核租约/会话已失效，拒绝新的模型调用",
                               Json::object());
        }
    }
    if ((bProduction || bQcProduction || aiIsolatedEnabled(*m_meta, strProjectId)) &&
        task.m_task.m_optFrozenDescriptor.has_value()) {
        const ai::AiTaskLeaseReadResult lease = ai::checkAiTaskLease(
            io, strProjectId, strTaskId, strUser, strLeaseDigest, strSession, i64NowMs,
            /*bRequireRunning=*/true);
        if (lease.m_eStatus != ai::AiStoreStatus::kFound) {
            return applyResult(false, "forbidden", "领取会话或租约不匹配", Json::object());
        }
    }
    std::string strCode;
    std::string strMessage;
    if (!verifyFrozenTaskContext(*m_meta, task.m_task, strCode, strMessage) ||
        !verifyEvidenceManifest(*m_meta, task.m_task, evidenceManifest, strCode,
                                strMessage)) {
        return applyResult(false, strCode, strMessage, Json::object());
    }
    ai::AiWindowCallCommand command;
    command.m_strProjectId = strProjectId;
    command.m_strTaskId = strTaskId;
    command.m_strWindowId = strWindowId;
    command.m_strOwnerUserId = strUser;
    command.m_u64Attempt = u64Attempt;
    command.m_strLeaseDigest = strLeaseDigest;
    command.m_strCallKey = strCallKey;
    command.m_strRequestDigest = strRequestDigest;
    command.m_strEvidenceManifestDigest = strEvidenceManifestDigest;
    command.m_strEvidenceManifestJson = strEvidenceManifestJson;
    command.m_i64NowMs = i64NowMs;
    const ai::AiWindowCallResult called = ai::beginAiWindowCall(io, command);
    if (called.m_eStatus == ai::AiStoreStatus::kStorageFailure) {
        return applyStorageFailureResult("AI begin-call 落盘失败");
    }
    if (called.m_eStatus == ai::AiStoreStatus::kLeaseConflict) {
        return applyResult(false, "ai_lease_conflict", "lease/attempt/worker 不匹配",
                           Json::object());
    }
    if (called.m_eStatus == ai::AiStoreStatus::kLeaseExpired) {
        return applyResult(false, "ai_lease_expired", "lease 已过期", Json::object());
    }
    if (called.m_eStatus == ai::AiStoreStatus::kBudgetExhausted) {
        return applyResult(false, "ai_budget_exceeded", "模型调用预算已用完",
                           Json::object());
    }
    if (called.m_eStatus == ai::AiStoreStatus::kConflict ||
        called.m_eStatus == ai::AiStoreStatus::kStateConflict) {
        return applyResult(false, "ai_invalid_state", "call key/窗口状态不匹配",
                           Json::object());
    }
    if (called.m_eStatus == ai::AiStoreStatus::kInvalidRequest) {
        return applyResult(false, "invalid_request", called.m_strMessage, Json::object());
    }
    if (called.m_eStatus != ai::AiStoreStatus::kApplied &&
        called.m_eStatus != ai::AiStoreStatus::kReplayed) {
        return applyStorageFailureResult("AI begin-call 未确认成功");
    }
    return applyResult(true, std::string(), std::string(),
                       Json{{"task_id", strTaskId},
                            {"window_id", strWindowId},
                            {"call_id", called.m_strCallId},
                            {"call_number", called.m_u64CallNumber},
                            {"authorized", called.m_bAuthorized},
                            {"revision", called.m_u64Revision},
                            {"replayed",
                             called.m_eStatus == ai::AiStoreStatus::kReplayed}});
}

std::string DistributedEngine::applyAiTaskExpireV1(const Json &jsCmd) {
    if (!exactKeys(jsCmd, {"op", "cv", "project_id", "task_id", "expected_revision",
                           "deadline_ms", "now_ms"})) {
        return applyResult(false, "invalid_request", "过期字段不在白名单内",
                           Json::object());
    }
    std::string strProjectId;
    std::string strTaskId;
    std::uint64_t u64ExpectedRevision = 0;
    std::int64_t i64DeadlineMs = 0;
    std::int64_t i64NowMs = 0;
    if (!readString(jsCmd, "project_id", strProjectId) ||
        !readString(jsCmd, "task_id", strTaskId) ||
        !ai::isAiStoreId(strTaskId) ||
        !readUint64(jsCmd, "expected_revision", u64ExpectedRevision) ||
        u64ExpectedRevision == 0 || !readInt64(jsCmd, "deadline_ms", i64DeadlineMs) ||
        !readInt64(jsCmd, "now_ms", i64NowMs) || i64DeadlineMs <= 0 || i64NowMs <= 0) {
        return applyResult(false, "invalid_request", "过期命令字段非法", Json::object());
    }
    ai::MetaStateAiTaskStoreIo io(*m_meta);
    ai::AiTaskExpireCommand command;
    command.m_strProjectId = strProjectId;
    command.m_strTaskId = strTaskId;
    command.m_u64ExpectedRevision = u64ExpectedRevision;
    command.m_i64DeadlineMs = i64DeadlineMs;
    command.m_i64NowMs = i64NowMs;
    const ai::AiTaskExpireResult expired = ai::expireAiTask(io, command);
    if (expired.m_eStatus == ai::AiStoreStatus::kStorageFailure) {
        return applyStorageFailureResult("AI 任务过期释放落盘失败");
    }
    if (expired.m_eStatus == ai::AiStoreStatus::kNotFound) {
        return applyResult(false, "not_found", "任务不存在", Json::object());
    }
    if (expired.m_eStatus == ai::AiStoreStatus::kNotExpired) {
        return applyResult(false, "ai_not_expired", expired.m_strMessage, Json::object());
    }
    if (expired.m_eStatus == ai::AiStoreStatus::kResultRetained) {
        return applyResult(false, "ai_result_retained", expired.m_strMessage,
                           Json::object());
    }
    if (expired.m_eStatus == ai::AiStoreStatus::kConflict ||
        expired.m_eStatus == ai::AiStoreStatus::kStateConflict) {
        return applyResult(false, "ai_invalid_state", expired.m_strMessage,
                           Json::object());
    }
    if (expired.m_eStatus == ai::AiStoreStatus::kInvalidRequest) {
        return applyResult(false, "invalid_request", expired.m_strMessage,
                           Json::object());
    }
    if (expired.m_eStatus != ai::AiStoreStatus::kApplied &&
        expired.m_eStatus != ai::AiStoreStatus::kReplayed) {
        return applyStorageFailureResult("AI 任务过期释放未确认成功");
    }
    return applyResult(true, std::string(), std::string(),
                       Json{{"task_id", strTaskId},
                            {"task_state", ai::aiTaskStateCode(expired.m_eTaskState)},
                            {"revision", expired.m_u64Revision},
                            {"released_refs", expired.m_nReleasedRefs},
                            {"replayed",
                             expired.m_eStatus == ai::AiStoreStatus::kReplayed}});
}

EngineResult DistributedEngine::aiClaimTask(const std::string &strProjectId,
                                            const std::string &strTaskId,
                                            const Json &jsRequest,
                                            const std::string &strUserId,
                                            const std::string &strSessionDigest) {
    const int64_t i64NowMs = epochMsNow();
    if (!aiWorkerIdentityAllowed(strProjectId, strUserId, strSessionDigest, i64NowMs)) {
        return {501, {{"error", {{"code", "ai_execution_unavailable"},
                                 {"message", "AI 执行尚未开放"}}}}};
    }
    Json jsCommand = {{"op", cmd::kAiTaskClaimV1},
                      {"cv", cmd::kAiOpenAiCommandVersion},
                      {"project_id", strProjectId},
                      {"task_id", strTaskId},
                      {"worker_authorization",
                       Json{{"project_id", strProjectId},
                            {"user_id", strUserId},
                            {"session_digest", strSessionDigest},
                            {"permission", "ai.execute"},
                            {"purpose", "ai.execute"},
                            {"now_ms", i64NowMs}}}};
    const auto iterAttempt = jsRequest.find("expected_attempt");
    if (iterAttempt != jsRequest.end()) jsCommand["expected_attempt"] = *iterAttempt;
    const auto iterLease = jsRequest.find("lease_digest");
    if (iterLease != jsRequest.end()) jsCommand["lease_digest"] = *iterLease;
    const auto iterExpiry = jsRequest.find("lease_expires_ms");
    if (iterExpiry != jsRequest.end()) jsCommand["lease_expires_ms"] = *iterExpiry;
    return translateAiExecutionCommit(commit(dumpJson(jsCommand)));
}

EngineResult DistributedEngine::aiClaimTaskV2(const std::string &strProjectId,
                                              const std::string &strTaskId,
                                              const Json &jsRequest,
                                              const std::string &strUserId,
                                              const std::string &strSessionDigest) {
    const int64_t i64NowMs = epochMsNow();
    ai::MetaStateAiTaskStoreIo io(*m_meta);
    const ai::AiTaskReadResult task = ai::getAiTask(io, strProjectId, strTaskId);
    if (!task.m_bOk) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "任务读取失败"}}}}};
    }
    if (!task.m_bFound) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "任务不存在"}}}}};
    }
    const bool bQcTask = task.m_task.m_eKind == ai::AiTaskKind::kQcAdvisory;
    const ai::AiProjectActivationEvaluation productionEvaluation =
        ai::evaluateProjectAiActivation(
            *m_meta, strProjectId, i64NowMs,
            bQcTask ? ai::AiProjectActivationPurpose::kQc
                    : ai::AiProjectActivationPurpose::kAnnotation,
            /*bAllowQcEpisode=*/true, /*bAllowQcSyncEpisode=*/true);
    bool bProduction = productionEvaluation.m_bAllowed;
    QcActivationBinding markerBinding;
    const QcMarkerStatus markerStatus =
        readQcMarker(*m_meta, strProjectId, strTaskId, markerBinding);
    // 已持久 QC 标记的任务只能走生产 QC：损坏或标记在非 QC 任务上就拒绝；缺少标记的
    // QC 任务保留 isolated cv27 legacy 路径（bProduction 置假），绝不把无标记任务当生产。
    if (markerStatus == QcMarkerStatus::kCorrupt ||
        (markerStatus == QcMarkerStatus::kOk && (!bQcTask || !bProduction))) {
        return {409, {{"error", {{"code", "ai_stale"},
                                 {"message", "QC 任务绑定标记不完整"}}}}};
    }
    if (bQcTask && markerStatus == QcMarkerStatus::kAbsent) {
        bProduction = false;
    }
    const bool bQcEpisode =
        bQcTask && markerStatus == QcMarkerStatus::kOk &&
        isEpisodeScope(markerBinding.m_strScope);
    const bool bQcSyncEpisode =
        bQcTask && markerStatus == QcMarkerStatus::kOk &&
        isEpisodeSyncScope(markerBinding.m_strScope);
    if (!bProduction && !aiIsolatedEnabled(*m_meta, strProjectId)) {
        return {403, {{"error", {{"code", "forbidden"},
                                 {"message", "需要隔离执行授权"}}}}};
    }
    if (!(bProduction ? productionWorkerMatches(*m_meta, productionEvaluation, strProjectId,
                                                strUserId, strSessionDigest, i64NowMs)
                      : aiWorkerIdentityAllowed(strProjectId, strUserId, strSessionDigest,
                                                i64NowMs))) {
        return {403, {{"error", {{"code", "forbidden"},
                                 {"message", "执行身份或会话无效"}}}}};
    }
    std::uint64_t u64Schema = 0;
    if (!exactKeys(jsRequest, {"schema_version"}) ||
        !readUint64(jsRequest, "schema_version", u64Schema) ||
        (u64Schema != 2 && u64Schema != 3)) {
        return {400, {{"error", {{"code", "invalid_request"},
                                 {"message", "claim 只接受 {schema_version:2|3}"}}}}};
    }
    if (bQcSyncEpisode && u64Schema != 3) {
        return {400, {{"error", {{"code", "ai_claim_schema_mismatch"},
                                 {"message", "三路同步整集任务只接受 schema_version=3"}}}}};
    }
    if (!bQcSyncEpisode && u64Schema != 2) {
        return {400, {{"error", {{"code", "ai_claim_schema_mismatch"},
                                 {"message", "旧任务只接受 schema_version=2"}}}}};
    }
    if (!task.m_task.m_optFrozenDescriptor.has_value()) {
        return {409, {{"error", {{"code", "ai_execution_unavailable"},
                                 {"message", "任务缺少冻结执行描述符"}}}}};
    }
    if (bProduction) {
        if (bQcTask) {
            QcActivationBinding stored;
            if (!readQcBinding(*m_meta, strProjectId, strTaskId, stored)) {
                return {409, {{"error", {{"code", "ai_stale"},
                                         {"message", "QC 任务绑定缺失"}}}}};
            }
            std::string strBindingCode;
            if (!qcTaskBindingMatches(*m_meta, productionEvaluation, strProjectId,
                                      strTaskId, task.m_task, stored, strBindingCode)) {
                return {409, {{"error", {{"code", strBindingCode},
                                         {"message", "QC 批准绑定已失效"}}}}};
            }
            std::uint64_t u64EpisodeIndex = 0;
            const auto parsedEpisode =
                std::from_chars(task.m_task.m_strEpisodeId.data(),
                                task.m_task.m_strEpisodeId.data() +
                                    task.m_task.m_strEpisodeId.size(),
                                u64EpisodeIndex);
            std::string strHoldCode;
            if (parsedEpisode.ec != std::errc() ||
                !verifyQcReviewHold(*m_meta, strProjectId,
                                    task.m_task.m_source.m_strPackageId, u64EpisodeIndex,
                                    task.m_task.m_strCreatedBy, stored.m_strLeaseDigest,
                                    stored.m_strCreatorSessionDigest, i64NowMs,
                                    strHoldCode)) {
                return {409,
                        {{"error", {{"code", strHoldCode.empty() ? "ai_lease_conflict"
                                                                 : strHoldCode},
                                    {"message", "QC 审核租约/会话已失效"}}}}};
            }
        } else {
            if (task.m_task.m_eKind != ai::AiTaskKind::kAnnotationCandidate) {
                return {409, {{"error", {{"code", "ai_disabled"},
                                         {"message", "生产只开放标注任务"}}}}};
            }
            const ProductionActivationBinding binding{
                productionEvaluation.m_strPolicyDigest,
                productionEvaluation.m_record.m_strAuthorizationGeneration};
            std::string strBindingCode;
            if (!productionTaskBindingMatches(*m_meta, productionEvaluation, strProjectId,
                                              strTaskId, task.m_task, binding,
                                              strBindingCode)) {
                return {409, {{"error", {{"code", strBindingCode},
                                         {"message", "生产批准绑定已失效"}}}}};
            }
        }
    }
    std::string strCode;
    std::string strMessage;
    if (!verifyFrozenTaskContext(*m_meta, task.m_task, strCode, strMessage)) {
        std::string strErrCode = strCode.empty() ? "ai_stale" : strCode;
        return {409, {{"error", {{"code", strErrCode}, {"message", strMessage}}}}};
    }
    // 生产领取前先按任务冻结的精确 revision/digest 读取同一份配置记录，取出显式
    // 推理等级；缺失或 "default" 保持旧 wire 逐字节不变，绝不回读“当前”配置。
    std::optional<std::string> optReasoningEffort;
    if (bProduction) {
        Json jsConfig;
        std::string strConfigMessage;
        if (!readCurrentConfig(*m_meta, task.m_task.m_u64ModelProfileRevision,
                               task.m_task.m_strServiceConfigDigest, jsConfig,
                               strConfigMessage)) {
            return {409, {{"error", {{"code", "ai_stale"},
                                     {"message", strConfigMessage}}}}};
        }
        const auto iterReasoning = jsConfig.find("reasoning_effort");
        if (iterReasoning != jsConfig.end()) {
            if (!iterReasoning->is_string()) {
                return {409, {{"error", {{"code", "ai_stale"},
                                         {"message", "reasoning_effort 非法"}}}}};
            }
            const std::string strReasoningEffort = iterReasoning->get<std::string>();
            if (!strReasoningEffort.empty() && strReasoningEffort != "default") {
                if (strReasoningEffort != "none" && strReasoningEffort != "low" &&
                    strReasoningEffort != "medium" &&
                    strReasoningEffort != "high") {
                    return {409, {{"error", {{"code", "ai_stale"},
                                             {"message", "reasoning_effort 非法"}}}}};
                }
                optReasoningEffort = strReasoningEffort;
            }
        }
    }
    const std::string strLeaseToken = randomToken();
    const std::string strLeaseDigest = sha256Hex(strLeaseToken);
    const int64_t i64LeaseExpiresMs = i64NowMs + ai::kAiTaskStoreMaxLeaseMs;
    Json jsCommand = {{"op", cmd::kAiTaskClaimV1},
                      {"cv", qcExecutionCommandVersion(
                                 bQcSyncEpisode, bQcEpisode, bQcTask, bProduction,
                                 cmd::kAiOpenAiCommandVersion)},
                      {"project_id", strProjectId},
                      {"task_id", strTaskId},
                      {"expected_attempt", 0},
                      {"lease_digest", strLeaseDigest},
                      {"lease_expires_ms", i64LeaseExpiresMs},
                      {"worker_authorization",
                       Json{{"project_id", strProjectId},
                            {"user_id", strUserId},
                            {"session_digest", strSessionDigest},
                            {"permission", "ai.execute"},
                            {"purpose", "ai.execute"},
                            {"now_ms", i64NowMs}}}};
    if (bQcSyncEpisode || bQcEpisode || (bQcTask && bProduction)) {
        jsCommand[kAiQcActivationField] =
            Json{{"policy_digest", productionEvaluation.m_strPolicyDigest},
                 {"authorization_generation",
                  productionEvaluation.m_record.m_strAuthorizationGeneration}};
    } else if (bProduction) {
        jsCommand[kAiProductionActivationField] =
            Json{{"policy_digest", productionEvaluation.m_strPolicyDigest},
                 {"authorization_generation",
                  productionEvaluation.m_record.m_strAuthorizationGeneration}};
    }
    const auto optResult = commit(dumpJson(jsCommand));
    if (!optResult.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "领取提交失败"}}}}};
    }
    try {
        const Json jsResult = parseJsonStrict(*optResult, "ai claim v2 result");
        if (!jsResult.value("ok", false)) {
            const std::string strApplyCode =
                jsResult.value("code", std::string("ai_claim_failed"));
            int nStatus = 503;
            if (strApplyCode == "forbidden") nStatus = 403;
            else if (strApplyCode == "not_found") nStatus = 404;
            else if (strApplyCode == "ai_lease_conflict" ||
                     strApplyCode == "ai_invalid_state" ||
                     strApplyCode == "ai_stale") nStatus = 409;
            return {nStatus, {{"error", {{"code", strApplyCode},
                                         {"message", jsResult.value(
                                                         "message", std::string())}}}}};
        }
        const Json jsApplied = jsResult.value("response", Json::object());
        // 重放/歧义：绝不再次返回 token，按租约冲突关闭。
        if (jsApplied.value("replayed", false)) {
            return {409, {{"error", {{"code", "ai_lease_conflict"},
                                     {"message", "领取已存在，不重发令牌"}}}}};
        }
        Json jsExecution = ai::aiFrozenDescriptorJson(*task.m_task.m_optFrozenDescriptor);
        // The HTTP execution plan has no allowed labels for QC. Keep the
        // on-disk descriptor (and its digest) unchanged for existing records.
        if (task.m_task.m_eKind == ai::AiTaskKind::kQcAdvisory) {
            jsExecution["labels"] = Json::object();
        }
        // 仅在配置显式给出非 default 推理等级时追加可选字段；其它配置保持
        // 既有 execution wire 逐字节不变。
        if (bProduction && optReasoningEffort.has_value() &&
            jsExecution.contains("model_profile") &&
            jsExecution["model_profile"].is_object()) {
            jsExecution["model_profile"]["reasoning_effort"] = *optReasoningEffort;
        }
        return {200,
                Json{{"schema_version", bQcSyncEpisode ? 3 : 2},
                     {"task_id", strTaskId},
                     {"attempt", jsApplied.value("attempt", uint64_t{0})},
                     {"revision", jsApplied.value("revision", uint64_t{0})},
                     {"lease_expires_ms", i64LeaseExpiresMs},
                     {"server_now_ms", i64NowMs},
                     {"state", "RUNNING"},
                     {"replayed", false},
                      {"execution", std::move(jsExecution)},
                     {"lease_token", strLeaseToken}}};
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "领取结果不可解析"}}}}};
    }
}

EngineResult DistributedEngine::aiReadTaskScopedBlob(
    const std::string &strProjectId, const std::string &strTaskId,
    const std::string &strLeaseToken, const std::string &strBlobId,
    const std::string &strRangeHeader, const std::string &strIfNoneMatch,
    const std::string &strIfRange, bool bHead, const std::string &strUserId,
    const std::string &strSessionDigest) {
    const int64_t i64NowMs = epochMsNow();
    if (strLeaseToken.empty() || strUserId.empty() || strSessionDigest.empty()) {
        return {403, {{"error", {{"code", "forbidden"},
                                 {"message", "需要隔离执行授权"}}}}};
    }
    ai::MetaStateAiTaskStoreIo io(*m_meta);
    const ai::AiTaskLeaseReadResult lease = ai::checkAiTaskLease(
        io, strProjectId, strTaskId, strUserId, sha256Hex(strLeaseToken), strSessionDigest,
        i64NowMs, /*bRequireRunning=*/true);
    if (lease.m_eStatus == ai::AiStoreStatus::kStorageFailure) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "租约读取失败"}}}}};
    }
    if (lease.m_eStatus == ai::AiStoreStatus::kNotFound) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "任务不存在"}}}}};
    }
    if (lease.m_eStatus != ai::AiStoreStatus::kFound) {
        return {403, {{"error", {{"code", "forbidden"},
                                 {"message", "租约不匹配或已过期"}}}}};
    }
    if (!lease.m_task.m_optFrozenDescriptor.has_value()) {
        return {409, {{"error", {{"code", "ai_execution_unavailable"},
                                 {"message", "任务缺少冻结执行描述符"}}}}};
    }
    const bool bQcTask = lease.m_task.m_eKind == ai::AiTaskKind::kQcAdvisory;
    const ai::AiProjectActivationEvaluation productionEvaluation =
        ai::evaluateProjectAiActivation(
            *m_meta, strProjectId, i64NowMs,
            bQcTask ? ai::AiProjectActivationPurpose::kQc
                    : ai::AiProjectActivationPurpose::kAnnotation,
            /*bAllowQcEpisode=*/true, /*bAllowQcSyncEpisode=*/true);
    bool bProduction = productionEvaluation.m_bAllowed;
    QcActivationBinding markerBinding;
    const QcMarkerStatus markerStatus =
        readQcMarker(*m_meta, strProjectId, strTaskId, markerBinding);
    // marker 损坏或生产 QC 标记存在但当前审批已撤销/不匹配时拒绝，绝不回退 isolated；
    // 无 marker 的 QC 任务保持 legacy isolated 读取（bProduction 置假）。
    if (markerStatus == QcMarkerStatus::kCorrupt ||
        (markerStatus == QcMarkerStatus::kOk && (!bQcTask || !bProduction))) {
        return {409, {{"error", {{"code", "ai_stale"},
                                 {"message", "QC 任务绑定标记不完整"}}}}};
    }
    if (bQcTask && markerStatus == QcMarkerStatus::kAbsent) {
        bProduction = false;
    }
    if ((!bProduction && !aiIsolatedEnabled(*m_meta, strProjectId))) {
        return {403, {{"error", {{"code", "forbidden"},
                                 {"message", "需要隔离执行授权"}}}}};
    }
    if (!(bProduction ? productionWorkerMatches(*m_meta, productionEvaluation, strProjectId,
                                                strUserId, strSessionDigest, i64NowMs)
                      : aiWorkerIdentityAllowed(strProjectId, strUserId, strSessionDigest,
                                                i64NowMs))) {
        return {403, {{"error", {{"code", "forbidden"},
                                 {"message", "执行身份或会话无效"}}}}};
    }
    if (bProduction) {
        if (bQcTask) {
            QcActivationBinding stored;
            if (readQcMarker(*m_meta, strProjectId, strTaskId, stored) !=
                QcMarkerStatus::kOk) {
                return {409, {{"error", {{"code", "ai_stale"},
                                         {"message", "QC 任务绑定缺失或损坏"}}}}};
            }
            std::string strBindingCode;
            if (!qcTaskBindingMatches(*m_meta, productionEvaluation, strProjectId,
                                      strTaskId, lease.m_task, stored, strBindingCode)) {
                return {409, {{"error", {{"code", strBindingCode},
                                         {"message", "QC 批准绑定已失效"}}}}};
            }
            std::uint64_t u64EpisodeIndex = 0;
            const auto parsedEpisode =
                std::from_chars(lease.m_task.m_strEpisodeId.data(),
                                lease.m_task.m_strEpisodeId.data() +
                                    lease.m_task.m_strEpisodeId.size(),
                                u64EpisodeIndex);
            std::string strHoldCode;
            if (parsedEpisode.ec != std::errc() ||
                !verifyQcReviewHold(*m_meta, strProjectId,
                                    lease.m_task.m_source.m_strPackageId,
                                    u64EpisodeIndex, lease.m_task.m_strCreatedBy,
                                    stored.m_strLeaseDigest,
                                    stored.m_strCreatorSessionDigest, i64NowMs,
                                    strHoldCode)) {
                return {409,
                        {{"error", {{"code", strHoldCode.empty() ? "ai_lease_conflict"
                                                                 : strHoldCode},
                                    {"message", "QC 审核租约/会话已失效"}}}}};
            }
            std::string strContextCode;
            std::string strContextMessage;
            if (!verifyFrozenTaskContext(*m_meta, lease.m_task, strContextCode,
                                         strContextMessage)) {
                return {409, {{"error", {{"code",
                                          strContextCode.empty() ? "ai_stale"
                                                                 : strContextCode},
                                         {"message", strContextMessage}}}}};
            }
        } else {
            const ProductionActivationBinding binding{
                productionEvaluation.m_strPolicyDigest,
                productionEvaluation.m_record.m_strAuthorizationGeneration};
            std::string strBindingCode;
            if (!productionTaskBindingMatches(*m_meta, productionEvaluation, strProjectId,
                                              strTaskId, lease.m_task, binding,
                                              strBindingCode)) {
                return {409, {{"error", {{"code", strBindingCode},
                                         {"message", "生产批准绑定已失效"}}}}};
            }
        }
    }
    const ai::AiFrozenExecutionDescriptor &descriptor =
        *lease.m_task.m_optFrozenDescriptor;
    bool bBlobInScope = strBlobId == descriptor.m_previewIndex.m_strBlobId;
    if (!bBlobInScope && ai::aiFrozenDescriptorIsSync(descriptor)) {
        bBlobInScope = std::any_of(
            descriptor.m_vCameras.begin(), descriptor.m_vCameras.end(),
            [&strBlobId](const ai::AiFrozenCameraRef &camera) {
                return camera.m_strPreviewBlobId == strBlobId;
            });
    } else if (!bBlobInScope) {
        bBlobInScope = strBlobId == descriptor.m_camera.m_strPreviewBlobId;
    }
    if (!bBlobInScope) {
        return {403, {{"error", {{"code", "forbidden"},
                                 {"message", "Blob 不在该任务冻结范围"}}}}};
    }
    return readBlob(strProjectId, strBlobId, strRangeHeader, strIfNoneMatch,
                    strIfRange, bHead);
}

EngineResult DistributedEngine::aiBeginWindowCall(const std::string &strProjectId,
                                                  const std::string &strTaskId,
                                                  const std::string &strWindowId,
                                                  const Json &jsRequest,
                                                  const std::string &strUserId,
                                                  const std::string &strSessionDigest) {
    const int64_t i64NowMs = epochMsNow();
    ai::MetaStateAiTaskStoreIo io(*m_meta);
    const ai::AiTaskReadResult task = ai::getAiTask(io, strProjectId, strTaskId);
    if (!task.m_bOk) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "任务读取失败"}}}}};
    }
    if (!task.m_bFound) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "任务不存在"}}}}};
    }
    const bool bQcTask = task.m_task.m_eKind == ai::AiTaskKind::kQcAdvisory;
    const ai::AiProjectActivationEvaluation productionEvaluation =
        ai::evaluateProjectAiActivation(
            *m_meta, strProjectId, i64NowMs,
            bQcTask ? ai::AiProjectActivationPurpose::kQc
                    : ai::AiProjectActivationPurpose::kAnnotation,
            /*bAllowQcEpisode=*/true, /*bAllowQcSyncEpisode=*/true);
    bool bProduction = productionEvaluation.m_bAllowed;
    QcActivationBinding markerBinding;
    const QcMarkerStatus markerStatus =
        readQcMarker(*m_meta, strProjectId, strTaskId, markerBinding);
    // 已持久 QC 标记的任务只能走生产 QC：损坏或标记在非 QC 任务上就拒绝；缺少标记的
    // QC 任务保留 isolated cv27 legacy 路径（bProduction 置假），绝不把无标记任务当生产。
    if (markerStatus == QcMarkerStatus::kCorrupt ||
        (markerStatus == QcMarkerStatus::kOk && (!bQcTask || !bProduction))) {
        return {409, {{"error", {{"code", "ai_stale"},
                                 {"message", "QC 任务绑定标记不完整"}}}}};
    }
    if (bQcTask && markerStatus == QcMarkerStatus::kAbsent) {
        bProduction = false;
    }
    const bool bQcEpisode =
        bQcTask && markerStatus == QcMarkerStatus::kOk &&
        isEpisodeScope(markerBinding.m_strScope);
    const bool bQcSyncEpisode =
        bQcTask && markerStatus == QcMarkerStatus::kOk &&
        isEpisodeSyncScope(markerBinding.m_strScope);
    if (!(bProduction ? productionWorkerMatches(*m_meta, productionEvaluation, strProjectId,
                                                strUserId, strSessionDigest, i64NowMs)
                      : aiWorkerIdentityAllowed(strProjectId, strUserId, strSessionDigest,
                                                i64NowMs))) {
        return {501, {{"error", {{"code", "ai_execution_unavailable"},
                                 {"message", "AI 执行尚未开放"}}}}};
    }
    if (bProduction) {
        if (bQcTask) {
            QcActivationBinding stored;
            if (!readQcBinding(*m_meta, strProjectId, strTaskId, stored)) {
                return {409, {{"error", {{"code", "ai_stale"},
                                         {"message", "QC 任务绑定缺失"}}}}};
            }
            std::string strBindingCode;
            if (!qcTaskBindingMatches(*m_meta, productionEvaluation, strProjectId,
                                      strTaskId, task.m_task, stored, strBindingCode)) {
                return {409, {{"error", {{"code", strBindingCode},
                                         {"message", "QC 批准绑定已失效"}}}}};
            }
            std::uint64_t u64EpisodeIndex = 0;
            const auto parsedEpisode =
                std::from_chars(task.m_task.m_strEpisodeId.data(),
                                task.m_task.m_strEpisodeId.data() +
                                    task.m_task.m_strEpisodeId.size(),
                                u64EpisodeIndex);
            std::string strHoldCode;
            if (parsedEpisode.ec != std::errc() ||
                !verifyQcReviewHold(*m_meta, strProjectId,
                                    task.m_task.m_source.m_strPackageId, u64EpisodeIndex,
                                    task.m_task.m_strCreatedBy, stored.m_strLeaseDigest,
                                    stored.m_strCreatorSessionDigest, i64NowMs,
                                    strHoldCode)) {
                return {409,
                        {{"error", {{"code", strHoldCode.empty() ? "ai_lease_conflict"
                                                                 : strHoldCode},
                                    {"message", "QC 审核租约/会话已失效"}}}}};
            }
        } else {
            const ProductionActivationBinding binding{
                productionEvaluation.m_strPolicyDigest,
                productionEvaluation.m_record.m_strAuthorizationGeneration};
            std::string strBindingCode;
            if (!productionTaskBindingMatches(*m_meta, productionEvaluation, strProjectId,
                                              strTaskId, task.m_task, binding,
                                              strBindingCode)) {
                return {409, {{"error", {{"code", strBindingCode},
                                         {"message", "生产批准绑定已失效"}}}}};
            }
        }
    }
    // 同步整集证据体可至 32 KiB；旧 v1 begin-call 仍严格 16 KiB。路由层用
    // X-AI-Claim-Schema: 3 做同样分档，这里是 apply 侧的独立复核。
    {
        const std::size_t nMaxBodyBytes =
            bQcSyncEpisode ? 32768U : 16384U;
        if (dumpJson(jsRequest).size() > nMaxBodyBytes) {
            return {413, {{"error", {{"code", "invalid_request"},
                                     {"message", "begin-call 请求体超过该模式上限"}}}}};
        }
    }
    Json jsCommand = {{"op", cmd::kAiWindowBeginCallV1},
                      {"cv", qcExecutionCommandVersion(
                                 bQcSyncEpisode, bQcEpisode, bQcTask, bProduction,
                                 cmd::kAiOpenAiCommandVersion)},
                      {"project_id", strProjectId},
                      {"task_id", strTaskId},
                      {"window_id", strWindowId},
                      {"worker_authorization",
                       Json{{"project_id", strProjectId},
                            {"user_id", strUserId},
                            {"session_digest", strSessionDigest},
                            {"permission", "ai.execute"},
                            {"purpose", "ai.execute"},
                            {"now_ms", i64NowMs}}}};
    if (bQcSyncEpisode || bQcEpisode || (bQcTask && bProduction)) {
        jsCommand[kAiQcActivationField] =
            Json{{"policy_digest", productionEvaluation.m_strPolicyDigest},
                 {"authorization_generation",
                  productionEvaluation.m_record.m_strAuthorizationGeneration}};
    } else if (bProduction) {
        jsCommand[kAiProductionActivationField] =
            Json{{"policy_digest", productionEvaluation.m_strPolicyDigest},
                 {"authorization_generation",
                  productionEvaluation.m_record.m_strAuthorizationGeneration}};
    }
    for (const char *szField : {"attempt", "lease_digest", "call_key", "request_digest",
                                "evidence_digest", "evidence_manifest"}) {
        const auto iter = jsRequest.find(szField);
        if (iter != jsRequest.end()) jsCommand[szField] = *iter;
    }
    return translateAiExecutionCommit(commit(dumpJson(jsCommand)));
}

EngineResult DistributedEngine::aiRecordWindowResult(const std::string &strProjectId,
                                                      const std::string &strTaskId,
                                                      const std::string &strWindowId,
                                                      const Json &jsRequest,
                                                      const std::string &strUserId,
                                                      const std::string &strSessionDigest) {
    const int64_t i64NowMs = epochMsNow();
    ai::MetaStateAiTaskStoreIo io(*m_meta);
    const ai::AiTaskReadResult task = ai::getAiTask(io, strProjectId, strTaskId);
    if (!task.m_bOk) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "任务读取失败"}}}}};
    }
    if (!task.m_bFound) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "任务不存在"}}}}};
    }
    const bool bQcTask = task.m_task.m_eKind == ai::AiTaskKind::kQcAdvisory;
    const ai::AiProjectActivationEvaluation productionEvaluation =
        ai::evaluateProjectAiActivation(
            *m_meta, strProjectId, i64NowMs,
            bQcTask ? ai::AiProjectActivationPurpose::kQc
                    : ai::AiProjectActivationPurpose::kAnnotation,
            /*bAllowQcEpisode=*/true, /*bAllowQcSyncEpisode=*/true);
    bool bProduction = productionEvaluation.m_bAllowed;
    QcActivationBinding markerBinding;
    const QcMarkerStatus markerStatus =
        readQcMarker(*m_meta, strProjectId, strTaskId, markerBinding);
    // 已持久 QC 标记的任务只能走生产 QC：损坏或标记在非 QC 任务上就拒绝；缺少标记的
    // QC 任务保留 isolated cv27 legacy 路径（bProduction 置假），绝不把无标记任务当生产。
    if (markerStatus == QcMarkerStatus::kCorrupt ||
        (markerStatus == QcMarkerStatus::kOk && (!bQcTask || !bProduction))) {
        return {409, {{"error", {{"code", "ai_stale"},
                                 {"message", "QC 任务绑定标记不完整"}}}}};
    }
    if (bQcTask && markerStatus == QcMarkerStatus::kAbsent) {
        bProduction = false;
    }
    const bool bQcEpisode =
        bQcTask && markerStatus == QcMarkerStatus::kOk &&
        isEpisodeScope(markerBinding.m_strScope);
    const bool bQcSyncEpisode =
        bQcTask && markerStatus == QcMarkerStatus::kOk &&
        isEpisodeSyncScope(markerBinding.m_strScope);
    if (!(bProduction ? productionWorkerMatches(*m_meta, productionEvaluation, strProjectId,
                                                strUserId, strSessionDigest, i64NowMs)
                      : aiWorkerIdentityAllowed(strProjectId, strUserId, strSessionDigest,
                                                i64NowMs))) {
        return {501, {{"error", {{"code", "ai_execution_unavailable"},
                                 {"message", "AI 执行尚未开放"}}}}};
    }
    if (bProduction) {
        if (bQcTask) {
            QcActivationBinding stored;
            if (!readQcBinding(*m_meta, strProjectId, strTaskId, stored)) {
                return {409, {{"error", {{"code", "ai_stale"},
                                         {"message", "QC 任务绑定缺失"}}}}};
            }
            std::string strBindingCode;
            if (!qcTaskBindingMatches(*m_meta, productionEvaluation, strProjectId,
                                      strTaskId, task.m_task, stored, strBindingCode)) {
                return {409, {{"error", {{"code", strBindingCode},
                                         {"message", "QC 批准绑定已失效"}}}}};
            }
        } else {
            const ProductionActivationBinding binding{
                productionEvaluation.m_strPolicyDigest,
                productionEvaluation.m_record.m_strAuthorizationGeneration};
            std::string strBindingCode;
            if (!productionTaskBindingMatches(*m_meta, productionEvaluation, strProjectId,
                                              strTaskId, task.m_task, binding,
                                              strBindingCode)) {
                return {409, {{"error", {{"code", strBindingCode},
                                         {"message", "生产批准绑定已失效"}}}}};
            }
        }
    }
    int nPreflightStatus = 0;
    std::string strPreflightCode;
    std::string strPreflightMessage;
    if (!preflightAiSuccessResult(*m_meta, strProjectId, strTaskId, strWindowId,
                                  jsRequest, nPreflightStatus, strPreflightCode,
                                  strPreflightMessage)) {
        return {nPreflightStatus,
                {{"error", {{"code", strPreflightCode},
                            {"message", strPreflightMessage}}}}};
    }
    Json jsCommand = {{"op", cmd::kAiWindowResultV1},
                      {"cv", qcExecutionCommandVersion(
                                 bQcSyncEpisode, bQcEpisode, bQcTask, bProduction,
                                 cmd::kAiOpenAiCommandVersion)},
                      {"project_id", strProjectId},
                      {"task_id", strTaskId},
                      {"window_id", strWindowId},
                      {"worker_authorization",
                       Json{{"project_id", strProjectId},
                            {"user_id", strUserId},
                            {"session_digest", strSessionDigest},
                            {"permission", "ai.execute"},
                            {"purpose", "ai.execute"},
                            {"now_ms", i64NowMs}}}};
    if (bQcSyncEpisode || bQcEpisode || (bQcTask && bProduction)) {
        jsCommand[kAiQcActivationField] =
            Json{{"policy_digest", productionEvaluation.m_strPolicyDigest},
                 {"authorization_generation",
                  productionEvaluation.m_record.m_strAuthorizationGeneration}};
    } else if (bProduction) {
        jsCommand[kAiProductionActivationField] =
            Json{{"policy_digest", productionEvaluation.m_strPolicyDigest},
                 {"authorization_generation",
                  productionEvaluation.m_record.m_strAuthorizationGeneration}};
    }
    for (const char *szField : {"attempt", "lease_digest", "call_key", "outcome",
                                "error_code", "request_digest", "evidence_digest",
                                "result"}) {
        const auto iter = jsRequest.find(szField);
        if (iter != jsRequest.end()) jsCommand[szField] = *iter;
    }
    return translateAiExecutionCommit(commit(dumpJson(jsCommand)));
}

EngineResult DistributedEngine::aiGetTask(const std::string &strProjectId,
                                          const std::string &strTaskId) {
    if (!isBoundedProject(strProjectId)) {
        return {400, {{"error", {{"code", "invalid_request"},
                                 {"message", "项目或任务标识非法"}}}}};
    }
    if (!ai::isAiStoreId(strTaskId)) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "任务不存在"}}}}};
    }
    ai::MetaStateAiTaskStoreIo io(*m_meta);
    const ai::AiTaskReadResult task = ai::getAiTask(io, strProjectId, strTaskId);
    if (!task.m_bOk) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "AI 任务读取失败"}}}}};
    }
    if (!task.m_bFound) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "任务不存在"}}}}};
    }
    const ai::AiWindowReadResult window =
        ai::getAiWindow(io, strProjectId, strTaskId, task.m_task.m_strWindowId);
    if (!window.m_bOk || !window.m_bFound) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "AI 任务窗口读取失败"}}}}};
    }
    const ai::AiTaskSnapshot &snap = task.m_task;
    Json jsBody = {{"task_id", snap.m_strTaskId},
                   {"project_id", snap.m_strProjectId},
                   {"kind", ai::aiTaskKindCode(snap.m_eKind)},
                   {"state", ai::aiTaskStateCode(snap.m_eState)},
                   {"revision", snap.m_u64Revision},
                   {"source_package_id", snap.m_source.m_strPackageId},
                   {"source_version", snap.m_source.m_u64Version},
                   {"episode_id", snap.m_strEpisodeId},
                   {"start_us", snap.m_u64StartUs},
                   {"end_us", snap.m_u64EndUs},
                   {"window_id", snap.m_strWindowId},
                   {"window_state", ai::aiWindowStateCode(window.m_window.m_eState)},
                   {"attempt", snap.m_u64Attempt},
                   {"max_attempts", snap.m_u64MaxAttempts},
                   {"calls_used", snap.m_u64CallsUsed},
                   {"max_http_calls", snap.m_u64MaxHttpCalls},
                   {"created_at_ms", snap.m_i64CreatedAtMs}};
    if (snap.m_bHasStartedAt) jsBody["started_at_ms"] = snap.m_i64StartedAtMs;
    if (snap.m_bHasCompletedAt) jsBody["completed_at_ms"] = snap.m_i64CompletedAtMs;
    return {200, jsBody};
}

EngineResult DistributedEngine::aiGetTaskResult(const std::string &strProjectId,
                                                const std::string &strTaskId) {
    if (!isBoundedProject(strProjectId)) {
        return {400, {{"error", {{"code", "invalid_request"},
                                 {"message", "项目或任务标识非法"}}}}};
    }
    if (!ai::isAiStoreId(strTaskId)) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "任务不存在"}}}}};
    }
    ai::MetaStateAiTaskStoreIo io(*m_meta);
    const ai::AiTaskReadResult task = ai::getAiTask(io, strProjectId, strTaskId);
    if (!task.m_bOk) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "AI 任务读取失败"}}}}};
    }
    if (!task.m_bFound) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "任务不存在"}}}}};
    }
    const ai::AiTaskSnapshot &snap = task.m_task;
    const ai::AiWindowReadResult window =
        ai::getAiWindow(io, strProjectId, strTaskId, snap.m_strWindowId);
    if (!window.m_bOk) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "AI 任务窗口读取失败"}}}}};
    }
    Json jsBase = {{"task_id", snap.m_strTaskId},
                   {"project_id", snap.m_strProjectId},
                   {"window_id", snap.m_strWindowId},
                   {"kind", ai::aiTaskKindCode(snap.m_eKind)},
                   {"task_state", ai::aiTaskStateCode(snap.m_eState)},
                   {"window_state",
                    window.m_bFound ? Json(ai::aiWindowStateCode(window.m_window.m_eState))
                                    : Json(nullptr)}};
    const ai::AiWindowResultRead stored =
        ai::getAiWindowResult(io, strProjectId, strTaskId, snap.m_strWindowId);
    if (!stored.m_bOk) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "AI 成功结果读取失败"}}}}};
    }
    if (!stored.m_bFound) {
        jsBase["result"] = nullptr;
        jsBase["applicable"] = false;
        jsBase["stale"] = false;
        jsBase["stale_reason"] = nullptr;
        return {200, jsBase};
    }
    std::string strStaleCode;
    std::string strStaleMessage;
    bool bStale = !verifyFrozenTaskContext(*m_meta, snap, strStaleCode, strStaleMessage);
    if (bStale && strStaleCode == "database_unavailable") {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", strStaleMessage}}}}};
    }
    if (!bStale && snap.m_eKind == ai::AiTaskKind::kQcAdvisory &&
        !snap.m_vQcSegments.empty()) {
        const ai::AiTaskInputResult artifact = ai::verifyAiQcAnnotationRef(
            *m_meta, snap.m_strProjectId, snap.m_source, snap.m_strQcAnnotationPath,
            snap.m_strQcAnnotationBlobId, snap.m_strQcAnnotationSha256);
        if (artifact.m_eStatus == ai::AiTaskInputStatus::kUnavailable) {
            return {503, {{"error", {{"code", "database_unavailable"},
                                     {"message", artifact.m_strMessage}}}}};
        }
        if (artifact.m_eStatus != ai::AiTaskInputStatus::kOk) {
            bStale = true;
            strStaleMessage = artifact.m_strMessage;
        }
    }
    jsBase["result_ref"] =
        Json{{"task_id", snap.m_strTaskId},
             {"window_id", snap.m_strWindowId},
             {"result_digest", stored.m_result.m_strResultDigest},
             {"result_key", ai::aiWindowResultKey(strProjectId, strTaskId,
                                                  snap.m_strWindowId)}};
    jsBase["result_digest"] = stored.m_result.m_strResultDigest;
    jsBase["result"] = stored.m_result.m_jsResult;
    jsBase["items"] = stored.m_result.m_jsProjection;
    jsBase["limitations"] =
        stored.m_result.m_jsResult.value("limitations", Json::array());
    jsBase["applicable"] = !bStale && snap.m_eState == ai::AiTaskState::kSucceeded;
    jsBase["stale"] = bStale;
    jsBase["stale_reason"] = bStale ? Json(strStaleMessage) : Json(nullptr);
    return {200, jsBase};
}

EngineResult DistributedEngine::aiNextQcTask(const std::string &strProjectId,
                                             const std::string &strUserId,
                                             const std::string &strSessionDigest,
                                             const std::string &strAfterTaskId,
                                             bool bAllowSyncClaims) {
    if (!isBoundedProject(strProjectId) || strUserId.empty() ||
        strSessionDigest.empty()) {
        return {401, {{"error", {{"code", "unauthorized"},
                                 {"message", "需要专用 QC Worker 会话"}}}}};
    }
    if (!strAfterTaskId.empty() && !ai::isAiStoreId(strAfterTaskId)) {
        return {400, {{"error", {{"code", "invalid_request"},
                                 {"message", "QC 队列游标非法"}}}}};
    }
    const int64_t i64NowMs = epochMsNow();
    const ai::AiProjectActivationEvaluation qcEvaluation =
        ai::evaluateProjectAiActivation(
            *m_meta, strProjectId, i64NowMs,
            ai::AiProjectActivationPurpose::kQc,
            /*bAllowQcEpisode=*/true, /*bAllowQcSyncEpisode=*/true);
    if (!qcEvaluation.m_bAllowed) {
        return {403, {{"error", {{"code", "ai_disabled"},
                                 {"message", "项目 QC 外发未批准"}}}}};
    }
    if (!productionWorkerMatches(*m_meta, qcEvaluation, strProjectId, strUserId,
                                 strSessionDigest, i64NowMs)) {
        return {403, {{"error", {{"code", "forbidden"},
                                 {"message", "QC Worker 身份/绑定无效"}}}}};
    }
    const std::string strPrefix = ai::aiTaskProjectPrefix(strProjectId);
    std::string strAfterKey;
    if (!strAfterTaskId.empty()) {
        strAfterKey = strPrefix + encodeSegment(strAfterTaskId);
    }
    ai::MetaStateAiTaskStoreIo io(*m_meta);
    constexpr std::size_t kQueueMaxRows = 64;
    constexpr std::uint64_t kQueueMaxBytes = 256ULL * 1024ULL;
    const ai::AiTaskStoreScanPage page = io.scanPrefixFrom(
        strPrefix, strAfterKey, kQueueMaxRows, kQueueMaxBytes, /*bStrictByteBound=*/true);
    if (page.m_bOversizedFirst) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "QC 队列首条记录超过本页预算"}}}}};
    }
    if (!page.m_bOk) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "QC 队列读取失败"}}}}};
    }
    std::string strLastTaskId = strAfterTaskId;
    for (const ai::AiTaskStoreScanEntry &entry : page.m_vEntries) {
        if (entry.m_strKey.size() <= strPrefix.size() ||
            entry.m_strKey.rfind(strPrefix, 0) != 0) {
            continue;
        }
        const auto optTaskId = decodeSegment(entry.m_strKey.substr(strPrefix.size()));
        if (!optTaskId.has_value() || !ai::isAiStoreId(*optTaskId) ||
            strPrefix + encodeSegment(*optTaskId) != entry.m_strKey) {
            continue;
        }
        strLastTaskId = *optTaskId;
        const ai::AiTaskReadResult task =
            ai::getAiTask(io, strProjectId, *optTaskId);
        if (!task.m_bOk || !task.m_bFound ||
            task.m_task.m_eKind != ai::AiTaskKind::kQcAdvisory ||
            task.m_task.m_eState != ai::AiTaskState::kQueued ||
            !task.m_task.m_optFrozenDescriptor.has_value()) {
            continue;
        }
        if (task.m_task.m_i64ExpiresAtMs > 0 &&
            task.m_task.m_i64ExpiresAtMs <= i64NowMs) {
            // 已到期候选交给维护回收；队列不再返回，也不靠 claim 才暴露过期。
            continue;
        }
        QcActivationBinding stored;
        if (readQcMarker(*m_meta, strProjectId, *optTaskId, stored) !=
            QcMarkerStatus::kOk) {
            continue;
        }
        const bool bSyncCandidate = isEpisodeSyncScope(stored.m_strScope);
        // 旧发现（未显式 opt-in schema 3）绝不返回三路同步任务，避免旧 Worker
        // 把 cameras 描述符误当单相机任务执行。
        if (bSyncCandidate && !bAllowSyncClaims) {
            continue;
        }
        std::string strBindingCode;
        if (!qcTaskBindingMatches(*m_meta, qcEvaluation, strProjectId, *optTaskId,
                                  task.m_task, stored, strBindingCode)) {
            continue;
        }
        std::string strContextCode;
        std::string strContextMessage;
        if (!verifyFrozenTaskContext(*m_meta, task.m_task, strContextCode,
                                     strContextMessage)) {
            // 旧 submission/round/qc_ref 或工件不可用的任务不返回，避免把过期目标当当前。
            continue;
        }
        std::uint64_t u64EpisodeIndex = 0;
        const auto parsedEpisode =
            std::from_chars(task.m_task.m_strEpisodeId.data(),
                            task.m_task.m_strEpisodeId.data() +
                                task.m_task.m_strEpisodeId.size(),
                            u64EpisodeIndex);
        std::string strHoldCode;
        if (parsedEpisode.ec != std::errc() ||
            !verifyQcReviewHold(*m_meta, strProjectId,
                                task.m_task.m_source.m_strPackageId, u64EpisodeIndex,
                                task.m_task.m_strCreatedBy, stored.m_strLeaseDigest,
                                stored.m_strCreatorSessionDigest, i64NowMs,
                                strHoldCode)) {
            // 旧目标/失效 hold 不返回，但不阻塞后续候选；游标继续前进，避免饥饿。
            continue;
        }
        if (bSyncCandidate) {
            return {200, {{"task_id", *optTaskId}, {"claim_schema_version", 3}}};
        }
        return {200, {{"task_id", *optTaskId}}};
    }
    if (page.m_bTruncated && !strLastTaskId.empty()) {
        return {200, {{"next_cursor", strLastTaskId}}};
    }
    return {204, Json::object()};
}

}  // namespace sp::engine
