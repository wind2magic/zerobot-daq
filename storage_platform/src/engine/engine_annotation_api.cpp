/**
 * @file engine_annotation_api.cpp
 * @brief 时间标注 API：能力查询、租约、草稿、提交、审核与预览。
 *
 * 约束：
 *   - 本文件只做 Leader 侧读取与命令提交，apply 侧实现见 engine_annotation.cpp。
 *   - 租约校验（归属、用途、到期）在提交前完成，apply 侧再按当时状态复核。
 *   - 版本与序号只由 apply 分配，读路径不推进任何单调计数。
 */

#include "engine/distributed_engine.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "common/annotation.h"
#include "common/error.h"
#include "common/fsutil.h"
#include "common/jsonutil.h"
#include "common/log.h"
#include "common/metrics.h"
#include "common/range.h"
#include "common/timeutil.h"
#include "engine/annotationrec.h"
#include "engine/lineage.h"
#include "engine/lineage_adapters.h"
#include "engine/lineage_store.h"
#include "engine/workflow.h"
#include "engine/command.h"
#include "engine/engine_internal.h"
#include "engine/keycodec.h"
#include "engine/metastate.h"


namespace sp {
namespace engine {

namespace {

// 质检写命令的提交前故障注入：只在 SP_ENABLE_FAILPOINTS 构建里生效，命中时在
// commit() 之前退出。`quality_write_before_commit` 命中全部三类写操作，
// `quality_write_before_commit:<operation>` 只命中指定操作；生产构建为空实现。
void qualityWriteFailpointBeforeCommit(const char *szOperation) {
    if (!failpointEnabled()) return;
    const std::string strBase = "quality_write_before_commit";
    failpoint(strBase.c_str());
    const std::string strScoped = strBase + ":" + szOperation;
    failpoint(strScoped.c_str());
}

// 预览索引引用的每个相机文件都必须是预览 Manifest 的条目（lerobot-annotation-design
// §3.2 一一对应）；返回第一个缺失的路径，全部命中时返回空串。
std::string firstMissingPreviewPath(const Json &jsIndex, const Json &jsManifest) {
    std::vector<std::string> vPaths;
    const Json jsEntries =
        jsManifest.is_object() && jsManifest.contains("entries") ? jsManifest["entries"]
                                                                 : Json::array();
    for (const Json &jsEntry : jsEntries) {
        vPaths.push_back(jsEntry.value("path", std::string()));
    }
    for (const Json &jsEpisode : jsIndex.value("episodes", Json::array())) {
        const Json jsCameras = jsEpisode.value("cameras", Json::object());
        for (auto it = jsCameras.begin(); it != jsCameras.end(); ++it) {
            const std::string strPath =
                it.value().is_string() ? it.value().get<std::string>() : std::string();
            if (strPath.empty()) {
                return std::string("(空路径)");
            }
            bool bFound = false;
            for (const std::string &strKnown : vPaths) {
                if (strKnown == strPath) {
                    bFound = true;
                    break;
                }
            }
            if (!bFound) {
                return strPath;
            }
        }
    }
    return std::string();
}


// §4.3：标注 JSONL 命名空间（`{prefix}` 下）若已被非 annotation 角色的条目占用，
// 能力检查即报冲突，而不是等到提交那一刻才以 invalid_annotation 暴露。返回冲突路径。
std::string firstAnnotationNamespaceConflict(const Json &jsEntries, const std::string &strPrefix) {
    for (const Json &jsEntry : jsEntries) {
        const std::string strPath = jsEntry.value("path", std::string());
        if (strPath.rfind(strPrefix, 0) == 0 && strPath.size() > strPrefix.size() &&
            jsEntry.value("role", std::string()) != "annotation") {
            return strPath;
        }
    }
    return std::string();
}

// §4.3：`{root}meta/episodes//*.parquet` 的条目数。每个文件至少含 1 个 episode，因此它是
// "未出现过的 episode 数"的下界：用它做准备工作区前的容量/规模预判是可靠的（不会误拒），
// 精确值仍由 Worker 解析后的预览索引给出。
size_t countEpisodeParquetEntries(const Json &jsEntries, const std::string &strRoot) {
    const std::string strPrefix = strRoot + "meta/episodes/";
    size_t nCount = 0;
    for (const Json &jsEntry : jsEntries) {
        const std::string strPath = jsEntry.value("path", std::string());
        if (strPath.rfind(strPrefix, 0) != 0 || jsEntry.value("role", std::string()) != "raw") {
            continue;
        }
        if (strPath.size() >= 8 &&
            strPath.compare(strPath.size() - 8, std::string::npos, ".parquet") == 0) {
            ++nCount;
        }
    }
    return nCount;
}

// §5：episode 是否落在预览索引的 episode 集合内。返回 nullopt 表示索引不可用或没有
// episodes 列表（无从判定，不拒绝）；否则 true/false 表示是否命中。
std::optional<bool> indexHasEpisode(const Json &jsIndex, uint64_t u64EpisodeIndex) {
    if (!jsIndex.contains("episodes") || !jsIndex["episodes"].is_array()) {
        return std::nullopt;
    }
    for (const Json &jsEpisode : jsIndex["episodes"]) {
        if (jsEpisode.value("episode_index", 0ULL) == u64EpisodeIndex) {
            return true;
        }
    }
    return false;
}

}  // namespace


// ============================================================================
// 时间标注（docs/lerobot-annotation-design.md §3–§6）
//
// - 工作区、标签、episode 状态与草稿/租约存 meta CF（值 JSON，见 annotationrec.h）；提交在单个Raft
// apply 内合并 Manifest、分配并发布新版本、推进发布头、更新episode 发布版本、
// 清空草稿/租约并写幂等记录（§6 第 4 步），保证原子性与恢复。
// - 事件/标签/JSONL的校验与序列化共用 common/annotation.h，两后端一致（§7）。
// - ============================================================================

namespace {

// 由注释里"当前时间毫秒"统一入口：命令携带时间戳，apply 内不读时钟。
int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

}  // namespace

std::optional<AnnotationWorkspaceRecord> DistributedEngine::loadAnnotationWorkspace(
    const std::string &strProjectId, const std::string &strPackageId) {
    const auto optRaw =
        m_meta->getGeneric(MetaState::cfMeta(), keyAnnotationWorkspace(strProjectId, strPackageId));
    if (!optRaw.has_value()) {
        return std::nullopt;
    }
    return decodeAnnotationWorkspace(*optRaw);
}

std::optional<AnnotationLabelSetRecord> DistributedEngine::loadAnnotationLabels(
    const std::string &strProjectId) {
    const auto optRaw =
        m_meta->getGeneric(MetaState::cfMeta(), keyAnnotationLabels(strProjectId));
    if (!optRaw.has_value()) {
        return std::nullopt;
    }
    return decodeAnnotationLabels(*optRaw);
}

std::optional<AnnotationEpisodeRecord> DistributedEngine::loadAnnotationEpisode(
    const std::string &strProjectId, const std::string &strPackageId, uint64_t u64EpisodeIndex) {
    const auto optRaw = m_meta->getGeneric(
        MetaState::cfMeta(), keyAnnotationEpisode(strProjectId, strPackageId, u64EpisodeIndex));
    if (!optRaw.has_value()) {
        return std::nullopt;
    }
    return decodeAnnotationEpisode(*optRaw);
}

// 预览索引 Blob 定位：previews/index.json 条目在预览包 Manifest 里（role=auxiliary）。
// 返回空串表示该版本没有索引条目。
std::string DistributedEngine::findPreviewIndexBlobId(const std::string &strVersionJson) {
    const VersionStore version = versionFromJson(strVersionJson);
    if (!version.m_optManifest.has_value()) {
        return std::string();
    }
    for (const auto &jsEntry : (*version.m_optManifest)["entries"]) {
        if (stringOrEmpty(jsEntry, "path") == "previews/index.json") {
            return stringOrEmpty(jsEntry, "blob_id");
        }
    }
    return std::string();
}

// 预览索引读取：previews/index.json 在预览包 Manifest 里，role=auxiliary。
std::optional<Json> DistributedEngine::loadPreviewIndex(const AnnotationWorkspaceRecord &record) {
    if (record.m_strPreviewPackageId.empty() || record.m_u64PreviewVersion == 0) {
        return std::nullopt;
    }
    const auto optVersion = m_meta->getPackageVersion(record.m_strPreviewPackageId,
                                                      record.m_u64PreviewVersion);
    if (!optVersion.has_value()) {
        return std::nullopt;
    }
    // 优先用记录里的 ID；未记录时从 Manifest 现取（工作区升级/手工修复场景）。
    std::string strIndexBlobId = record.m_strIndexBlobId;
    if (strIndexBlobId.empty()) {
        strIndexBlobId = findPreviewIndexBlobId(*optVersion);
    }
    if (strIndexBlobId.empty()) {
        return std::nullopt;
    }
    std::string strData;
    bool bTooLarge = false;
    if (!readBlobFromMetadata(record.m_strProjectId, strIndexBlobId, strData,
                              m_config.m_u64AnnotationPreviewIndexMaxBytes, &bTooLarge)) {
        if (bTooLarge) {
            // 预览索引必须整读整解析且位于热路径，超限拒绝并留下可观测
            // 痕迹（否则只会静默退化成"没有预览"）。
            Metrics::instance().increment("sp_annotation_preview_index_rejected_total");
            logWarn("annotation.preview_index_too_large",
                    {{"project_id", record.m_strProjectId},
                     {"package_id", record.m_strPackageId},
                     {"blob_id", strIndexBlobId},
                     {"limit_bytes", m_config.m_u64AnnotationPreviewIndexMaxBytes}});
        }
        return std::nullopt;
    }
    try {
        return parseJsonStrict(strData, "previews/index.json");
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

// 懒状态机（§3.1/§3.2）：QUEUED/RUNNING 时看转换任务终态；SUCCEEDED 时校验预览
// Manifest 与索引一致性后才置 READY，否则 FAILED。状态推进也经 Raft。
std::string DistributedEngine::checkWorkspaceRawDigest(const AnnotationWorkspaceRecord &record) {
    const auto optPkg = readPackageMetaStrict(*m_meta, record.m_strPackageId);
    if (!optPkg.has_value()) {
        return "数据包不存在";
    }
    const uint64_t u64Latest = packageFromJson(*optPkg).m_u64LatestVersion;
    if (u64Latest == 0) {
        // 从未发布过版本：无从判定，不拒绝（与 claim/submit 的最新版本检查同一口径）。
        return std::string();
    }
    const auto optVer = m_meta->getPackageVersion(record.m_strPackageId, u64Latest);
    if (!optVer.has_value()) {
        return "源包最新版本不可读";
    }
    const VersionStore version = versionFromJson(*optVer);
    if (!version.m_optManifest.has_value()) {
        return "源包最新版本缺少 Manifest";
    }
    const Json &jsManifest = *version.m_optManifest;
    std::string strManifestError;
    if (!jsManifest.is_object() || !jsManifest.contains("entries") ||
        !validateAnnotationManifestEntries(jsManifest["entries"], strManifestError)) {
        return "源包 Manifest 损坏: " +
               (strManifestError.empty() ? "缺少 entries" : strManifestError);
    }
    const std::string strDigest = rawMappingDigest(jsManifest["entries"]);
    if (record.m_strRawDigest.empty() || strDigest != record.m_strRawDigest) {
        return "源包原始映射指纹与工作区不一致，请重新准备预览";
    }
    return std::string();
}

AnnotationWorkspaceRecord DistributedEngine::resolveWorkspaceState(
    AnnotationWorkspaceRecord record) {
    if (record.m_strPrepState != "QUEUED" && record.m_strPrepState != "RUNNING") {
        return record;
    }
    const auto optTask = m_meta->getConversion(record.m_strTaskId);
    if (!optTask.has_value()) {
        return record;
    }
    Json jsTask;
    try {
        jsTask = parseJsonStrict(*optTask, "task");
    } catch (const std::exception &) {
        return record;
    }
    const std::string strState = stringOrEmpty(jsTask, "state");
    AnnotationWorkspaceRecord updated = record;
    if (strState == "RUNNING") {
        updated.m_strPrepState = "RUNNING";
        updated.m_nProgress = jsTask.value("progress", 0);
    } else if (strState == "FAILED" || strState == "CANCELED") {
        updated.m_strPrepState = "FAILED";
        updated.m_strError = stringOrEmpty(jsTask, "error");
        if (updated.m_strError.empty()) {
            updated.m_strError = "预览转换失败";
        }
    } else if (strState == "SUCCEEDED") {
        const std::string strPreviewId = stringOrEmpty(jsTask, "result_package_id");
        const uint64_t u64PreviewVersion = jsTask.value("result_version", 0ULL);
        // 校验：结果属于同一项目、是已发布且未删除的预览包，且 Manifest 与索引一致。
        const auto optPkg = readPackageMetaStrict(*m_meta, strPreviewId);
        const auto optVer = m_meta->getPackageVersion(strPreviewId, u64PreviewVersion);
        std::string strFail;
        if (!optPkg.has_value() || !optVer.has_value()) {
            strFail = "预览包或版本不存在";
        } else if (packageFromJson(*optPkg).m_strProjectId != record.m_strProjectId) {
            strFail = "预览包不属于本项目";
        } else if (versionFromJson(*optVer).m_strState != "PUBLISHED") {
            strFail = "预览包未发布";
        }
        if (strFail.empty()) {
            updated.m_strPreviewPackageId = strPreviewId;
            updated.m_u64PreviewVersion = u64PreviewVersion;
            updated.m_nProgress = 100;
            // 索引 Blob 定位必须落进工作区记录
            //
            // - 能力响应与前端都靠 index_blob_id 取预览索引（episode 列表、帧时间戳、相机映射）
            // - 只校验读取成功而不记住该 ID 会让 READY的响应永远给不出索引地址。
            updated.m_strIndexBlobId = findPreviewIndexBlobId(*optVer);
            // - 索引内容复核：必须可读且含 episodes。
            const auto optIndex = loadPreviewIndex(updated);
            if (updated.m_strIndexBlobId.empty() || !optIndex.has_value() ||
                !(*optIndex).contains("episodes")) {
                strFail = "预览索引缺失或不可读";
                updated.m_strIndexBlobId.clear();
            }
            // - §3.2：索引必须绑定到工作区记录的源包/来源版本/原始映射指纹，
            // 且它引用的每个相机路径都要能在预览 Manifest 里找到。
            if (strFail.empty() && optIndex.has_value()) {
                const Json jsSource = optIndex->value("source", Json::object());
                const std::string strIndexRawDigest = stringOrEmpty(jsSource, "raw_digest");
                if (stringOrEmpty(jsSource, "package_id") != record.m_strPackageId) {
                    strFail = "预览索引的源包与工作区不一致";
                } else if (jsSource.value("version", 0ULL) != record.m_u64SourceVersion) {
                    strFail = "预览索引的来源版本与工作区不一致";
                } else if (!strIndexRawDigest.empty() &&
                           strIndexRawDigest != record.m_strRawDigest) {
                    // - 旧版 Worker 的索引不带指纹，缺字段时不判定（升级兼容）。
                    strFail = "预览索引的原始映射指纹与工作区不一致";
                } else if (!versionFromJson(*optVer).m_optManifest.has_value()) {
                    strFail = "预览版本缺少 Manifest";
                } else if (const std::string strMissing = firstMissingPreviewPath(
                               *optIndex, *versionFromJson(*optVer).m_optManifest);
                           !strMissing.empty()) {
                    strFail = "预览索引引用的文件不在预览包中: " + strMissing;
                }
            }
        }
        if (strFail.empty()) {
            updated.m_strPrepState = "READY";
            updated.m_strError.clear();
        } else {
            updated.m_strPrepState = "FAILED";
            updated.m_strError = strFail;
        }
    } else {
        return record;
    }
    if (updated.m_strPrepState == record.m_strPrepState &&
        updated.m_nProgress == record.m_nProgress &&
        updated.m_strError == record.m_strError &&
        updated.m_strPreviewPackageId == record.m_strPreviewPackageId) {
        return record;
    }
    updated.i64UpdatedAtMs = nowMs();
    // - 条件更新：带上读到的 prep_revision，apply 据此拒绝过期快照与状态回退
    // （并发 GET 触发的懒推进不得把 READY 写回 RUNNING/QUEUED）。
    commit(cmd::encodePutAnnotationWorkspace(record.m_strProjectId, record.m_strPackageId,
                                             encodeAnnotationWorkspace(updated),
                                             record.m_strRawDigest,
                                             record.m_u64PrepRevision));
    return updated;
}

// - 读取某历史版本 Manifest 中该 episode 已发布的 JSONL 事件；无条目返回空数组。
Json DistributedEngine::loadPublishedEvents(const std::string &strProjectId,
                                            const std::string &strPackageId, uint64_t u64Version,
                                            uint64_t u64EpisodeIndex, bool *pbFound,
                                            Json *pjsEpisode) {
    if (pbFound != nullptr) {
        *pbFound = false;
    }
    const auto optPackage = readPackageMetaStrict(*m_meta, strPackageId);
    if (!optPackage.has_value() || packageFromJson(*optPackage).m_strProjectId != strProjectId) {
        throw err::notFound("版本不存在");
    }
    if (u64Version == 0) {
        return Json::array();
    }
    const auto optVersion = m_meta->getPackageVersion(strPackageId, u64Version);
    if (!optVersion.has_value()) {
        throw err::notFound("版本不存在");
    }
    const VersionStore version = versionFromJson(*optVersion);
    if (version.m_strState == "DELETED" || version.m_strState == "PURGED") {
        throw err::versionDeleted("版本已删除");
    }
    if (!version.m_optManifest.has_value()) {
        return Json::array();
    }
    const Json &jsManifest = *version.m_optManifest;
    std::string strManifestError;
    if (!jsManifest.is_object() || !jsManifest.contains("entries") ||
        !validateAnnotationManifestEntries(jsManifest["entries"], strManifestError)) {
        throw err::internal("标注 Manifest 损坏: " +
                            (strManifestError.empty() ? "缺少 entries" : strManifestError));
    }
    // - 惰性迁移（§11.1）：读取优先 v2 条目；缺失时回退 v1 并上转换（不写回旧版本）。
    const std::string strTargetV2 = annotationJsonlPath(
        m_config.m_strAnnotationPathPrefixV2, u64EpisodeIndex);
    const std::string strTargetV1 =
        annotationJsonlPath(m_config.m_strAnnotationPathPrefix, u64EpisodeIndex);
    for (const std::string &strTarget : {strTargetV2, strTargetV1}) {
        for (const auto &jsEntry : (*version.m_optManifest)["entries"]) {
            if (stringOrEmpty(jsEntry, "path") != strTarget) {
                continue;
            }
            if (stringOrEmpty(jsEntry, "role") != kAnnotationRole) {
                throw err::internal("标注路径角色不是 annotation");
            }
            if (pbFound != nullptr) {
                *pbFound = true;
            }
            std::string strData;
            // v2 起首行恒为 episode 记录；v1 的"零字节 Blob = 已提交空集"仍读取成功
            //
            // - 读取失败说明清单里有该条目、Blob 此刻却取不到（对象未就绪/分片缺失），
            // 这不是空事件集：退化成空数组会让新领取者拿空草稿提交并覆盖旧标注。
            if (!readBlobFromMetadata(strProjectId, stringOrEmpty(jsEntry, "blob_id"), strData)) {
                throw err::blobUnavailable("已发布标注暂时不可读，请稍后重试");
            }
            const AnnotationJsonlDoc doc = parseAnnotationJsonl(strData);
            if (pjsEpisode != nullptr) {
                *pjsEpisode = doc.m_jsEpisode;
            }
            return doc.m_jsEvents;
        }
    }
    return Json::array();
}

std::string DistributedEngine::checkUpstreamDerivation(const Json &jsManifest,
                                                       const Json &jsSource,
                                                       const std::string &strProjectId) {
    // - 能力检查要读转换报告：给报告单独的上限，避免为判能力而整读超大对象。
    constexpr uint64_t kReportMaxBytes = 4ULL << 20;
    if (!jsManifest.is_object()) {
        return "版本缺少 Manifest";
    }
    // - 1) 转换器标记：Worker 的转换任务发布派生包时写入 metadata.tags.converted_by。
    const Json jsMetadata = jsManifest.value("metadata", Json::object());
    const Json jsTags = jsMetadata.value("tags", Json::object());
    const std::string strConvertedBy = stringOrEmpty(jsTags, "converted_by");
    if (strConvertedBy.rfind("hdf5-to-lerobot-v3@", 0) != 0) {
        return "候选数据集不是由 HDF5 内转产生（期望 converted_by=hdf5-to-lerobot-v3@<版本>，"
               "实际 " +
               (strConvertedBy.empty() ? std::string("缺失") : strConvertedBy) + "）";
    }
    // - 2) source 必须指向同一项目内的 HDF5 归档版本（§3.0：HDF5 不能被覆盖或替代）。
    const std::string strSourcePackage = stringOrEmpty(jsSource, "package_id");
    const uint64_t u64SourceVersion = jsSource.value("version", uint64_t{0});
    if (strSourcePackage.empty() || u64SourceVersion == 0) {
        return "派生包缺少 source（未指向 HDF5 归档版本）";
    }
    const auto optSourcePkg = readPackageMetaStrict(*m_meta, strSourcePackage);
    if (!optSourcePkg.has_value() ||
        packageFromJson(*optSourcePkg).m_strProjectId != strProjectId) {
        return "派生包 source 指向的 HDF5 归档包不存在或不属于本项目";
    }
    if (!m_meta->getPackageVersion(strSourcePackage, u64SourceVersion).has_value()) {
        return "派生包 source 指向的 HDF5 归档版本不存在";
    }
    // - 3) 读取转换报告并校验双摘要（§3.1：能力检查另须读取转换报告）。
    const std::string strReportPath = "conversion/report.json";
    std::string strReportBlobId;
    for (const Json &jsEntry : jsManifest.value("entries", Json::array())) {
        const std::string strPath = stringOrEmpty(jsEntry, "path");
        const bool bIsReport =
            strPath.size() >= strReportPath.size() &&
            strPath.compare(strPath.size() - strReportPath.size(), strReportPath.size(),
                            strReportPath) == 0;
        if (bIsReport) {
            strReportBlobId = stringOrEmpty(jsEntry, "blob_id");
            break;
        }
    }
    if (strReportBlobId.empty()) {
        return "派生包缺少转换报告（" + strReportPath + "）";
    }
    std::string strReport;
    bool bTooLarge = false;
    if (!readBlobFromMetadata(strProjectId, strReportBlobId, strReport, kReportMaxBytes,
                              &bTooLarge)) {
        return bTooLarge ? "转换报告超过大小上限，无法在能力检查中读取"
                         : "转换报告不可读（blob_unavailable）";
    }
    Json jsReport;
    try {
        jsReport = parseJsonStrict(strReport, "conversion/report.json");
    } catch (const std::exception &) {
        return "转换报告不是合法 JSON";
    }
    const Json jsProvenance = jsReport.value("provenance", Json::object());
    const std::string strHdf5Digest = stringOrEmpty(jsProvenance, "hdf5_digest");
    const std::string strLerobotDigest = stringOrEmpty(jsProvenance, "lerobot_digest");
    if (strHdf5Digest.empty() || strLerobotDigest.empty()) {
        return "转换报告缺少 hdf5_digest 或 lerobot_digest（未完成标准化）";
    }
    return std::string();
}

EngineResult DistributedEngine::annotationCapability(const std::string &strProjectId,
                                                     const std::string &strPackageId,
                                                     int nVersion, bool bCanWrite) {
    const auto optPackage = readPackageMetaStrict(*m_meta, strPackageId);
    if (!optPackage.has_value() || packageFromJson(*optPackage).m_strProjectId != strProjectId) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "版本不存在"}}}}};
    }
    if (nVersion < 1) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "版本不存在"}}}}};
    }
    const auto optVersion = m_meta->getPackageVersion(strPackageId,
                                                      static_cast<uint64_t>(nVersion));
    if (!optVersion.has_value()) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "版本不存在"}}}}};
    }
    const VersionStore version = versionFromJson(*optVersion);
    if (version.m_strState == "DELETED" || version.m_strState == "PURGED") {
        return {410, {{"error", {{"code", "version_deleted"}, {"message", "版本已删除"}}}}};
    }
    if (version.m_strState != "PUBLISHED") {
        // - 候选版本必须是当前项目可读的 PUBLISHED 版本（§3.1）。
        Json js = {{"enabled", false},
                   {"package_id", strPackageId},
                   {"version", nVersion},
                   {"reason", "候选版本不是已发布版本"}};
        return {200, js};
    }
    if (!version.m_optManifest.has_value()) {
        return {200, {{"enabled", false},
                      {"package_id", strPackageId},
                      {"version", nVersion},
                      {"reason", "版本缺少 Manifest"}}};
    }
    // - 格式识别：Manifest 必须能定位唯一的 LeRobot v3 数据集根（§3.1）。
    const Json jsEntries = (*version.m_optManifest).contains("entries")
                               ? (*version.m_optManifest)["entries"]
                               : Json();
    std::string strRoot;
    std::string strReason;
    if (!detectLeRobotV3DatasetRoot(jsEntries, strRoot, strReason)) {
        return {200, {{"enabled", false},
                      {"package_id", strPackageId},
                      {"version", nVersion},
                      {"reason", strReason}}};
    }
    // - 0-7 上游闸门：HDF5 不得直接送入标注；缺任一项即 enabled=false 并给出原因。
    if (const std::string strUpstream =
            checkUpstreamDerivation(*version.m_optManifest, version.m_optSource, strProjectId);
        !strUpstream.empty()) {
        return {200, {{"enabled", false},
                      {"package_id", strPackageId},
                      {"version", nVersion},
                      {"reason", strUpstream}}};
    }
    // - §4.3：标注命名空间被非 annotation 条目占用 → 能力检查即报冲突。
    if (const std::string strConflict = firstAnnotationNamespaceConflict(
            jsEntries, m_config.m_strAnnotationPathPrefix);
        !strConflict.empty()) {
        return {200, {{"enabled", false},
                      {"package_id", strPackageId},
                      {"version", nVersion},
                      {"reason", "标注命名空间已被非标注条目占用: " + strConflict}}};
    }
    // - 首期规模检查（§1）：episode 数由预览索引或工作区确定；准备前按索引数量。
    const PackageStore packageEntry = packageFromJson(*optPackage);
    const uint64_t u64Latest = packageEntry.m_u64LatestVersion;
    // - 已有工作区则复用其 source_version/状态；否则以访问版本作为首次来源。
    const auto optWorkspace = loadAnnotationWorkspace(strProjectId, strPackageId);
    Json jsPrep = {{"state", "UNPREPARED"},
                   {"task_id", nullptr},
                   {"progress", 0},
                   {"error", nullptr},
                   {"preview_package_id", nullptr},
                   {"preview_version", nullptr},
                   {"index_blob_id", nullptr}};
    uint64_t u64SourceVersion = static_cast<uint64_t>(nVersion);
    if (optWorkspace.has_value()) {
        AnnotationWorkspaceRecord workspace = resolveWorkspaceState(*optWorkspace);
        // - §3.1：源包最新版本的原始映射指纹必须与工作区一致，否则停止使用该工作区
        // （继续标注会把结果写到被替换/改写的原始数据上）。
        if (const std::string strMismatch = checkWorkspaceRawDigest(workspace);
            !strMismatch.empty()) {
            return {200, {{"enabled", false},
                          {"package_id", strPackageId},
                          {"version", nVersion},
                          {"reason", strMismatch}}};
        }
        // - 前端都靠它取索引）。此时从预览版本 Manifest 取回并持久化，避免这些
        // 工作区永远给不出索引地址。
        if (workspace.m_strPrepState == "READY" && workspace.m_strIndexBlobId.empty() &&
            !workspace.m_strPreviewPackageId.empty()) {
            const auto optPreviewVersion = m_meta->getPackageVersion(
                workspace.m_strPreviewPackageId, workspace.m_u64PreviewVersion);
            if (optPreviewVersion.has_value()) {
                const std::string strResolved = findPreviewIndexBlobId(*optPreviewVersion);
                if (!strResolved.empty()) {
                    workspace.m_strIndexBlobId = strResolved;
                    workspace.i64UpdatedAtMs = nowMs();
                    commit(cmd::encodePutAnnotationWorkspace(
                        strProjectId, strPackageId, encodeAnnotationWorkspace(workspace),
                        workspace.m_strRawDigest, workspace.m_u64PrepRevision));
                }
            }
        }
        u64SourceVersion = workspace.m_u64SourceVersion;
        jsPrep = {{"state", workspace.m_strPrepState},
                  {"task_id", workspace.m_strTaskId.empty() ? Json(nullptr)
                                                            : Json(workspace.m_strTaskId)},
                  {"progress", workspace.m_nProgress},
                  {"error", workspace.m_strError.empty() ? Json(nullptr)
                                                         : Json(workspace.m_strError)},
                  {"preview_package_id",
                   workspace.m_strPreviewPackageId.empty()
                       ? Json(nullptr)
                       : Json(workspace.m_strPreviewPackageId)},
                  {"preview_version", workspace.m_u64PreviewVersion == 0
                                          ? Json(nullptr)
                                          : Json(workspace.m_u64PreviewVersion)},
                  {"index_blob_id",
                   workspace.m_strIndexBlobId.empty() ? Json(nullptr)
                                                      : Json(workspace.m_strIndexBlobId)}};
    }
    // - episode 数（READY 时从索引取，否则按 0），用于规模提示。
    int nEpisodeCount = 0;
    if (optWorkspace.has_value() && optWorkspace->m_strPrepState == "READY") {
        const auto optIndex = loadPreviewIndex(*optWorkspace);
        if (optIndex.has_value() && (*optIndex).contains("episodes") &&
            (*optIndex)["episodes"].is_array()) {
            nEpisodeCount = static_cast<int>((*optIndex)["episodes"].size());
        }
    }
    if (nEpisodeCount > m_config.m_nAnnotationMaxEpisodes) {
        return {200, {{"enabled", false},
                      {"package_id", strPackageId},
                      {"version", nVersion},
                      {"reason", "数据集 episode 数超出首期规模上限"}}};
    }
    Json jsOut = {{"enabled", true},
                  {"reason", nullptr},
                  {"package_id", strPackageId},
                  {"version", nVersion},
                  {"source_version", u64SourceVersion},
                  {"latest_version", u64Latest},
                  {"can_edit", bCanWrite},
                  {"dataset_root", strRoot},
                  {"preparation", jsPrep}};
    return {200, jsOut};
}

EngineResult DistributedEngine::annotationPreviewSummary(const std::string &strProjectId,
                                                         const std::string &strPackageId,
                                                         int nVersion) {
    if (nVersion < 1) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "版本不存在"}}}}};
    }
    const auto optWorkspace = loadAnnotationWorkspace(strProjectId, strPackageId);
    if (!optWorkspace.has_value()) {
        return {409, {{"error", {{"code", "invalid_state"}, {"message", "工作区尚未准备"}}}}};
    }
    const AnnotationWorkspaceRecord workspace = resolveWorkspaceState(*optWorkspace);
    if (workspace.m_strPrepState != "READY") {
        return {409, {{"error", {{"code", "invalid_state"}, {"message", "预览尚未就绪"}}}}};
    }
    if (workspace.m_u64SourceVersion != static_cast<uint64_t>(nVersion)) {
        return {409, {{"error", {{"code", "invalid_state"},
                                 {"message", "预览索引属于另一来源版本"}}}}};
    }
    const auto optIndex = loadPreviewIndex(workspace);
    if (!optIndex.has_value()) {
        return {409, {{"error", {{"code", "invalid_state"}, {"message", "预览索引不可读"}}}}};
    }
    const Json &jsIndex = *optIndex;
    const Json jsEpisodes = jsIndex.value("episodes", Json::array());
    if (!jsEpisodes.is_array()) {
        return {409, {{"error", {{"code", "invalid_state"}, {"message", "预览索引缺少 episodes"}}}}};
    }
    Json jsOutEpisodes = Json::array();
    for (const Json &jsEpisode : jsEpisodes) {
        if (!jsEpisode.is_object()) continue;
        Json jsCopy = jsEpisode;
        // - 摘要接口刻意不传帧时间戳：这是整包索引里体积最大的部分，按集接口再取。
        jsCopy.erase("frame_timestamps_us");
        jsOutEpisodes.push_back(std::move(jsCopy));
    }
    Json jsOut = {
        {"schema_version", jsIndex.value("schema_version", 0)},
        {"package_id", strPackageId},
        {"version", nVersion},
        {"source_version", workspace.m_u64SourceVersion},
        {"cameras", jsIndex.value("cameras", Json::array())},
        {"fps", jsIndex.value("fps", 0.0)},
        {"tasks", jsIndex.value("tasks", Json::array())},
        {"task_pending", jsIndex.value("task_pending", true)},
        {"episodes", std::move(jsOutEpisodes)},
    };
    return {200, std::move(jsOut)};
}

EngineResult DistributedEngine::annotationPreviewEpisode(const std::string &strProjectId,
                                                         const std::string &strPackageId,
                                                         int nVersion,
                                                         uint64_t u64EpisodeIndex) {
    if (nVersion < 1) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "版本不存在"}}}}};
    }
    const auto optWorkspace = loadAnnotationWorkspace(strProjectId, strPackageId);
    if (!optWorkspace.has_value()) {
        return {409, {{"error", {{"code", "invalid_state"}, {"message", "工作区尚未准备"}}}}};
    }
    const AnnotationWorkspaceRecord workspace = resolveWorkspaceState(*optWorkspace);
    if (workspace.m_strPrepState != "READY") {
        return {409, {{"error", {{"code", "invalid_state"}, {"message", "预览尚未就绪"}}}}};
    }
    if (workspace.m_u64SourceVersion != static_cast<uint64_t>(nVersion)) {
        return {409, {{"error", {{"code", "invalid_state"},
                                 {"message", "预览索引属于另一来源版本"}}}}};
    }
    const auto optIndex = loadPreviewIndex(workspace);
    if (!optIndex.has_value()) {
        return {409, {{"error", {{"code", "invalid_state"}, {"message", "预览索引不可读"}}}}};
    }
    const Json jsEpisodes = optIndex->value("episodes", Json::array());
    if (!jsEpisodes.is_array()) {
        return {409, {{"error", {{"code", "invalid_state"}, {"message", "预览索引缺少 episodes"}}}}};
    }
    for (const Json &jsEpisode : jsEpisodes) {
        if (!jsEpisode.is_object() || !jsEpisode.contains("episode_index")) continue;
        if (jsEpisode.value("episode_index", 0ULL) != u64EpisodeIndex) continue;
        return {200, {{"package_id", strPackageId},
                      {"version", nVersion},
                      {"source_version", workspace.m_u64SourceVersion},
                      {"episode", jsEpisode}}};
    }
    return {404, {{"error", {{"code", "not_found"},
                             {"message", "episode 不在该数据集的索引范围内"}}}}};
}

EngineResult DistributedEngine::annotationPrepare(const std::string &strProjectId,
                                                  const std::string &strPackageId, int nVersion,
                                                  const std::string &strIdempotencyKey) {
    if (strIdempotencyKey.empty()) {
        return {400, {{"error", {{"code", "invalid_request"},
                                 {"message", "准备接口必须携带 Idempotency-Key"}}}}};
    }
    // §3.1：幂等键由客户端给（Web 用 `web-annot-prep-<包>-<版本>` 这样的固定串）
    //
    // - 但每次转换尝试必须换 key；FAILED 之后重试若复用同一个 key 会命中上一次的缓存响应，
    // "重试准备"于是永不生效。
    // - 这里把工作区下一次尝试的序号并进有效键：同一次尝试内的并发准备仍共享（只拿到同一个任务），
    // FAILED 后的重试拿到新 key。
    uint64_t u64NextAttempt = 1;
    if (const auto optWorkspaceNow = loadAnnotationWorkspace(strProjectId, strPackageId);
        optWorkspaceNow.has_value() && optWorkspaceNow->m_u64PrepRevision > 0) {
        u64NextAttempt = optWorkspaceNow->m_u64PrepRevision + 1;
    }
    // - 幂等键分域 + 尝试序号（§3.1）：不同端点/资源不互相回放；同一次尝试内的并发准备共享。
    const std::string strEffectiveKey = scopeIdempotencyKey(
        "prepare", strPackageId + "|" + std::to_string(nVersion),
        strIdempotencyKey + "|attempt-" + std::to_string(u64NextAttempt));
    const std::string strFingerprint = idempotencyFingerprint(
        Json{{"project_id", strProjectId}, {"package_id", strPackageId}, {"version", nVersion}});
    // - 快路径：本地已有幂等记录直接返回（权威裁决仍在 apply 内串行化）；记录里的指纹与本次
    // 不一致时 409 idempotency_conflict（同键异内容不得静默回放旧结果）。
    if (const auto optCached = m_meta->getIdempotencyRecord(strProjectId, strEffectiveKey);
        optCached.has_value()) {
        const std::string strStored = optCached->value("fingerprint", std::string());
        if (!strStored.empty() && strStored != strFingerprint) {
            return {409, {{"error", {{"code", "idempotency_conflict"},
                                     {"message", "同一幂等键的请求内容不同"}}}}};
        }
        EngineResult resReplay;
        resReplay.m_nStatus = optCached->value("status", 0);
        resReplay.m_jsBody =
            parseJsonStrict(optCached->value("response", std::string("{}")), "replay");
        return resReplay;
    }
    const auto optPackage = readPackageMetaStrict(*m_meta, strPackageId);
    if (!optPackage.has_value() || packageFromJson(*optPackage).m_strProjectId != strProjectId) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "版本不存在"}}}}};
    }
    const auto optVersion = m_meta->getPackageVersion(strPackageId,
                                                      static_cast<uint64_t>(nVersion));
    if (!optVersion.has_value() || versionFromJson(*optVersion).m_strState != "PUBLISHED") {
        return {409, {{"error", {{"code", "invalid_state"},
                                 {"message", "候选版本不是已发布版本"}}}}};
    }
    const VersionStore version = versionFromJson(*optVersion);
    if (!version.m_optManifest.has_value()) {
        return {409, {{"error", {{"code", "invalid_state"}, {"message", "版本缺少 Manifest"}}}}};
    }
    const Json jsEntries = version.m_optManifest->contains("entries")
                               ? (*version.m_optManifest)["entries"] : Json();
    std::string strRoot;
    std::string strReason;
    if (!detectLeRobotV3DatasetRoot(jsEntries, strRoot, strReason)) {
        return {409, {{"error", {{"code", "invalid_state"}, {"message", strReason}}}}};
    }
    // - §4.3：标注命名空间被非 annotation 条目占用 → 准备阶段即拒绝（不必等到提交）。
    if (const std::string strConflict = firstAnnotationNamespaceConflict(
            jsEntries, m_config.m_strAnnotationPathPrefix);
        !strConflict.empty()) {
        return {409, {{"error", {{"code", "invalid_state"},
                                 {"message", "标注命名空间已被非标注条目占用: " + strConflict}}}}};
    }
    // §4.3：创建工作区前检查"当前条目数 + 未出现过的 episode 数 ≤ 上限"
    //
    // - 此时还没有预览索引，用 `meta/episodes/` 文件数作为 episode 数的下界，
    // 先拦住明显超限的数据集；精确判定仍由 READY 后的索引与每次提交复查。
    const size_t nCurrentEntries = jsEntries.size();
    const size_t nEpisodeLowerBound = countEpisodeParquetEntries(jsEntries, strRoot);
    if (nCurrentEntries + nEpisodeLowerBound >
        static_cast<size_t>(m_config.m_nMaxManifestEntries)) {
        return {413,
                {{"error", {{"code", "manifest_capacity_exceeded"},
                            {"message", "Manifest 条目数将超过上限"}}},
                 {"current_entries", nCurrentEntries},
                 {"required_entries", nCurrentEntries + nEpisodeLowerBound},
                 {"limit", m_config.m_nMaxManifestEntries}}};
    }
    // - §3.2：准备前估算预览产物与临时磁盘用量并做容量检查（视频重编码后通常更小，
    // 这里用源包 raw 视频的字节数作上界估计；索引与本机 staging 与之同量级）。
    uint64_t u64EstimatedBytes = 0;
    for (const Json &jsEntry : jsEntries) {
        if (jsEntry.value("role", std::string()) != "raw") {
            continue;
        }
        const std::string strPath = jsEntry.value("path", std::string());
        if (strPath.size() < 4 ||
            strPath.compare(strPath.size() - 4, std::string::npos, ".mp4") != 0) {
            continue;
        }
        if (const auto optObj = m_meta->getObject(jsEntry.value("blob_id", std::string()));
            optObj.has_value()) {
            u64EstimatedBytes += optObj->m_u64Size;
        }
    }
    if (u64EstimatedBytes > 0) {
        try {
            m_store->checkSpace(u64EstimatedBytes);
        } catch (const std::exception &errorSpace) {
            const Json jsSpaceBody = {{"error", {{"code", "insufficient_storage"},
                                                 {"message", errorSpace.what()}}},
                                      {"estimated_bytes", u64EstimatedBytes}};
            return {507, jsSpaceBody};
        }
    }
    const std::string strRawDigest = rawMappingDigest(jsEntries);
    // - 已 READY 的有效预览直接复用（§3.1）。
    if (const auto optWorkspace = loadAnnotationWorkspace(strProjectId, strPackageId)) {
        AnnotationWorkspaceRecord workspace = resolveWorkspaceState(*optWorkspace);
        if (workspace.m_strPrepState == "READY") {
            Json jsOut = {{"state", "READY"},
                          {"task_id", workspace.m_strTaskId},
                          {"preview_package_id", workspace.m_strPreviewPackageId},
                          {"preview_version", workspace.m_u64PreviewVersion},
                          {"index_blob_id", workspace.m_strIndexBlobId}};
            return {202, jsOut};
        }
        if (workspace.m_strPrepState == "QUEUED" || workspace.m_strPrepState == "RUNNING") {
            // - 多个浏览器同时发起准备只获得同一个任务（§3.1）。
            Json jsOut = {{"state", workspace.m_strPrepState},
                          {"task_id", workspace.m_strTaskId},
                          {"progress", workspace.m_nProgress}};
            return {202, jsOut};
        }
        if (workspace.m_strRawDigest != strRawDigest) {
            return {409, {{"error", {{"code", "invalid_state"},
                                     {"message", "源包原始映射指纹不一致，工作区需重建"}}}}};
        }
    }
    // - 创建内置 lerobot-v3-preview 转换任务，并在同一命令内建立/推进工作区。
    TaskRecord task;
    task.m_strTaskId = randomId();
    task.m_strKind = "conversion";
    task.m_eState = TaskState::kPending;
    task.i64UpdatedAtMs = nowMs();
    const std::string strCreatedAt = nowRfc3339();
    const Json jsParameters = {{"kind", "lerobot-v3-preview"},
                               {"dataset_root", strRoot},
                               {"raw_digest", strRawDigest},
                               {"max_episodes", m_config.m_nAnnotationMaxEpisodes}};
    const std::string strTaskJson =
        taskJson(task, strProjectId, strPackageId, nVersion, "lerobot-v3-preview", jsParameters, "",
                 "", 0, "QUEUED", strCreatedAt, "", "");
    AnnotationWorkspaceRecord workspace;
    workspace.m_strProjectId = strProjectId;
    workspace.m_strPackageId = strPackageId;
    // - 来源版本首次准备时固定、此后不再改写（§3.1）：同一工作区在 FAILED 后重试时
    // 保留首次的 source_version，只有首次准备才写入本次版本。
    uint64_t u64SourceVersion = static_cast<uint64_t>(nVersion);
    if (const auto optExistingWorkspace = loadAnnotationWorkspace(strProjectId, strPackageId);
        optExistingWorkspace.has_value() && optExistingWorkspace->m_u64SourceVersion > 0) {
        u64SourceVersion = optExistingWorkspace->m_u64SourceVersion;
    }
    workspace.m_u64SourceVersion = u64SourceVersion;
    workspace.m_strRawDigest = strRawDigest;
    workspace.m_strPrepState = "QUEUED";
    workspace.m_strTaskId = task.m_strTaskId;
    workspace.m_u64PrepRevision = u64NextAttempt;
    workspace.i64UpdatedAtMs = nowMs();
    const std::string strWorkspaceJson = encodeAnnotationWorkspace(workspace);
    Json jsOut = {{"state", "QUEUED"},
                  {"task_id", task.m_strTaskId},
                  {"preview_package_id", nullptr},
                  {"preview_version", nullptr},
                  {"index_blob_id", nullptr}};
    // - 任务创建 + 工作区 + 幂等记录：一条命令、一个 WriteBatch（§3.1 幂等键由
    // 项目/源包/来源版本/原始映射指纹派生），失败不分叉。
    // - §5.1（cv=3）：建立工作区一律发 prepare_annotation_v2；它带"首期来源 raw 摘要 ==
    // 当前发布头 raw 摘要"的核验。op 名不同使旧二进制重放时因 cv=3 高于其最高支持版本
    // 而 fail-stop，而不是把新判据当旧命令静默接受。命令版本门控由 commit 注入并裁决：
    // 集群未就绪时提交侧拒绝，下面把它映射成 503，不回落到旧 op。
    const std::string strCommand =
        dumpJson({{"op", cmd::kPrepareAnnotationV2},
                  {"project_id", strProjectId},
                  {"package_id", strPackageId},
                  {"task_id", task.m_strTaskId},
                  {"task_json", strTaskJson},
                  {"workspace_json", strWorkspaceJson},
                  {"raw_digest", strRawDigest},
                  {"idempotency_key", strEffectiveKey},
                  {"idempotency_fingerprint", strFingerprint},
                  {"idempotency_created_at_ms", epochMsNow()},
                  {"idempotency_response", dumpJson(jsOut)}});
    const auto optResult = commit(strCommand);
    if (!optResult.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "准备任务未提交，写入未达多数派"}}}}};
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optResult, "prepare_annotation 结果");
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "准备任务未提交，写入未达多数派"}}}}};
    }
    if (!jsApply.value("ok", false)) {
        const std::string strCode = jsApply.value("code", "invalid_state");
        const std::string strMessage = jsApply.value("message", std::string("准备失败"));
        if (strCode == "not_found") {
            return {404, {{"error", {{"code", strCode}, {"message", strMessage}}}}};
        }
        // - §5.1：cv=3 尚未被全集群支持（提交侧门控拒绝）或落盘失败时，准备操作不可用。
        // - 一律 503，不回落到旧 prepare_annotation；半套协议会让工作区缺少来源核验。
        if (strCode == "cluster_version_too_old" || strCode == "database_unavailable") {
            return {503, {{"error", {{"code", "database_unavailable"},
                                     {"message", "准备命令未生效，元数据不可用或集群命令版本未就绪"}}}}};
        }
        return {409, {{"error", {{"code", strCode}, {"message", strMessage}}}}};
    }
    return {202, jsApply.value("response", jsOut)};
}

EngineResult DistributedEngine::annotationGetLabels(const std::string &strProjectId) {
    const auto optLabels = loadAnnotationLabels(strProjectId);
    Json jsLabels = Json::array();
    uint64_t u64Revision = 0;
    if (optLabels.has_value()) {
        u64Revision = optLabels->m_u64Revision;
        for (const AnnotationLabel &label : optLabels->m_vLabels) {
            jsLabels.push_back({{"label_id", label.m_strLabelId},
                                {"name", label.m_strName},
                                {"color", label.m_strColor},
                                {"active", label.m_bActive}});
        }
    }
    return {200, {{"revision", u64Revision}, {"labels", jsLabels}}};
}

EngineResult DistributedEngine::annotationPutLabels(const std::string &strProjectId,
                                                    uint64_t u64ExpectedRevision,
                                                    const Json &jsLabels) {
    std::string strError;
    if (!validateAnnotationLabels(jsLabels, m_config.m_nAnnotationMaxLabels, strError)) {
        return {422, {{"error", {{"code", "invalid_annotation"}, {"message", strError}}}}};
    }
    // - 新标签分配 ID；已有 ID 保留。已使用标签只能停用（active=false），不能复用
    // ID（§4.1）：请求里出现的 ID 必须已存在；未出现的旧 ID 视为停用（保留行）。
    AnnotationLabelSetRecord current;
    if (const auto opt = loadAnnotationLabels(strProjectId)) {
        current = *opt;
    }
    std::set<std::string> setKeptIds;
    std::vector<AnnotationLabel> vNew;
    for (const Json &jsLabel : jsLabels) {
        AnnotationLabel label;
        label.m_strName = jsLabel.value("name", std::string());
        label.m_strColor = jsLabel.value("color", std::string());
        label.m_bActive = jsLabel.value("active", true);
        const std::string strId = jsLabel.contains("label_id") && jsLabel["label_id"].is_string()
                                      ? jsLabel["label_id"].get<std::string>()
                                      : std::string();
        if (!strId.empty()) {
            // - 复用已存在的 ID：名称/颜色可改，ID 不变。
            const auto iter = std::find_if(current.m_vLabels.begin(), current.m_vLabels.end(),
                                           [&strId](const AnnotationLabel &existing) {
                                               return existing.m_strLabelId == strId;
                                           });
            if (iter == current.m_vLabels.end()) {
                return {422, {{"error", {{"code", "invalid_annotation"},
                                         {"message", "标签 ID 不存在，不能新增已有 ID"}}}}};
            }
            label.m_strLabelId = strId;
            setKeptIds.insert(strId);
        } else {
            label.m_strLabelId = randomId();
        }
        vNew.push_back(label);
    }
    // - 旧集合里未出现的标签：保留但停用（已使用标签不能复用 ID）。
    for (const AnnotationLabel &oldLabel : current.m_vLabels) {
        if (!setKeptIds.contains(oldLabel.m_strLabelId) &&
            std::none_of(jsLabels.begin(), jsLabels.end(), [&oldLabel](const Json &jsLabel) {
                return jsLabel.value("label_id", std::string()) == oldLabel.m_strLabelId;
            })) {
            AnnotationLabel retired = oldLabel;
            retired.m_bActive = false;
            vNew.push_back(retired);
        }
    }
    AnnotationLabelSetRecord next;
    next.m_strProjectId = strProjectId;
    next.m_u64Revision = u64ExpectedRevision + 1;
    next.m_vLabels = vNew;
    const std::string strLabelsJson = encodeAnnotationLabels(next);
    const auto optResult = commit(cmd::encodePutAnnotationLabels(strProjectId, u64ExpectedRevision,
                                                                 strLabelsJson));
    if (!optResult.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "标签未提交，写入未达多数派"}}}}};
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optResult, "put_annotation_labels 结果");
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "标签未提交，写入未达多数派"}}}}};
    }
    if (!jsApply.value("ok", false)) {
        return {409, {{"error", {{"code", "label_conflict"},
                                 {"message", jsApply.value("message", "修订号冲突")}}}}};
    }
    // - 返回分配新 ID 后的完整列表。
    Json jsOutLabels = Json::array();
    for (const AnnotationLabel &label : next.m_vLabels) {
        jsOutLabels.push_back({{"label_id", label.m_strLabelId},
                               {"name", label.m_strName},
                               {"color", label.m_strColor},
                               {"active", label.m_bActive}});
    }
    return {200, {{"revision", next.m_u64Revision}, {"labels", jsOutLabels}}};
}

EngineResult DistributedEngine::annotationGetEpisode(const std::string &strProjectId,
                                                     const std::string &strPackageId, int nVersion,
                                                     uint64_t u64EpisodeIndex) {
    if (nVersion < 1) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "版本不存在"}}}}};
    }
    Json jsEvents;
    bool bFound = false;
    Json jsEpisode = Json();
    try {
        jsEvents = loadPublishedEvents(strProjectId, strPackageId, static_cast<uint64_t>(nVersion),
                                       u64EpisodeIndex, &bFound, &jsEpisode);
    } catch (const Error &errorLoad) {
        return {errorLoad.m_nStatus,
                {{"error", {{"code", errorLoad.m_strCode}, {"message", errorLoad.what()}}}}};
    }
    // - 该版本没有该 episode 的标注条目时返回 published_version=0（§5：不能回退到
    // 最新标注）；有条目则记为所读版本。
    const uint64_t u64Published = bFound ? static_cast<uint64_t>(nVersion) : 0;
    // - 只读观察者需要看到当前领取者与到期时间（§7）；令牌与未提交草稿不返回。
    Json jsLease = annotationLeaseHolder(strProjectId, strPackageId, u64EpisodeIndex);
    // - episode 对象（§11.1）：v2 首行读出；v1 上转换/无条目时为各字段 null。
    if (!jsEpisode.is_object()) {
        jsEpisode = emptyAnnotationEpisodeFields();
    }
    return {200, {{"package_id", strPackageId},
                  {"version", nVersion},
                  {"episode_index", u64EpisodeIndex},
                  {"published_version", u64Published},
                  {"lease", jsLease},
                  {"episode", jsEpisode},
                  {"events", jsEvents}}};
}

EngineResult DistributedEngine::annotationClaim(const std::string &strProjectId,
                                                const std::string &strPackageId,
                                                uint64_t u64EpisodeIndex,
                                                const std::string &strUserId) {
    if (strUserId.empty()) {
        // - 程序会话必须带用户身份；旧项目令牌不允许领取（§5）。
        return {403, {{"error", {{"code", "forbidden"}, {"message", "领取需要用户会话"}}}}};
    }
    const auto optWorkspace = loadAnnotationWorkspace(strProjectId, strPackageId);
    if (!optWorkspace.has_value()) {
        return {409, {{"error", {{"code", "invalid_state"}, {"message", "工作区尚未准备"}}}}};
    }
    const AnnotationWorkspaceRecord workspace = resolveWorkspaceState(*optWorkspace);
    if (workspace.m_strPrepState != "READY") {
        return {409, {{"error", {{"code", "invalid_state"}, {"message", "预览尚未就绪"}}}}};
    }
    // - §5：最新版本不可读或已删除时拒绝新的领取（无论是否已有草稿）
    // - 发布头为 0（从未发布过版本）无从判定，不做拒绝。
    const auto optPkgClaim = readPackageMetaStrict(*m_meta, strPackageId);
    if (!optPkgClaim.has_value()) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "数据包不存在"}}}}};
    }
    if (packageFromJson(*optPkgClaim).m_u64LatestVersion > 0) {
        const auto optLatestClaim = m_meta->getPackageVersion(
            strPackageId, packageFromJson(*optPkgClaim).m_u64LatestVersion);
        if (!optLatestClaim.has_value() ||
            versionFromJson(*optLatestClaim).m_strState != "PUBLISHED") {
            return {410, {{"error", {{"code", "version_deleted"},
                                     {"message", "最新版本已删除"}}}}};
        }
    }
    // - §3.1：原始映射指纹不一致即停止使用工作区（源包被替换/改写）。
    if (const std::string strMismatch = checkWorkspaceRawDigest(workspace);
        !strMismatch.empty()) {
        return {409, {{"error", {{"code", "invalid_state"}, {"message", strMismatch}}}}};
    }
    // - §1/§5：领取时复核首期规模与 episode 是否在索引范围内。
    if (const auto optIndexClaim = loadPreviewIndex(workspace); optIndexClaim.has_value()) {
        const size_t nEpisodes = (*optIndexClaim).value("episodes", Json::array()).size();
        if (nEpisodes > static_cast<size_t>(m_config.m_nAnnotationMaxEpisodes)) {
            return {409, {{"error", {{"code", "invalid_state"},
                                     {"message", "episode 数超过首期上限"}}}}};
        }
        if (const auto optHas = indexHasEpisode(*optIndexClaim, u64EpisodeIndex);
            optHas.has_value() && !*optHas) {
            return {404, {{"error", {{"code", "not_found"},
                                     {"message", "episode 不在该数据集的索引范围内"}}}}};
        }
    }
    const int64_t i64Now = nowMs();
    const int64_t i64Expires = i64Now + m_config.m_nAnnotationLeaseSeconds * 1000LL;
    const std::string strLeaseToken = randomSessionToken();
    const std::string strLeaseDigest = tokenDigest(strLeaseToken);
    // - 基准发布版本与初始草稿：
    // - 有已保存草稿：返回草稿及其基准发布版本
    // - 无草稿：从该 episode 最新已发布 JSONL 初始化事件列表（可改已提交标注）。
    AnnotationEpisodeRecord current;
    if (const auto opt = loadAnnotationEpisode(strProjectId, strPackageId, u64EpisodeIndex)) {
        current = *opt;
    }
    Json jsEvents = Json::array();
    Json jsEpisode = Json();
    bool bHasDraft = !current.m_strDraftJson.empty();
    if (bHasDraft) {
        try {
            jsEvents = parseJsonStrict(current.m_strDraftJson, "草稿");
        } catch (const std::exception &) {
            jsEvents = Json::array();
        }
        if (!current.m_strEpisodeJson.empty()) {
            try {
                jsEpisode = parseJsonStrict(current.m_strEpisodeJson, "episode 记录");
            } catch (const std::exception &) {
                jsEpisode = Json();
            }
        }
    } else {
        // - 最新发布头版本（领取总是作用于当前发布头，§5）。
        const auto optPackage = readPackageMetaStrict(*m_meta, strPackageId);
        const uint64_t u64Latest =
            optPackage.has_value() ? packageFromJson(*optPackage).m_u64LatestVersion : 0;
        try {
            // - 新草稿由最新已发布内容初始化（§11.1）：事件与 episode 记录都来自该版本。
            jsEvents = loadPublishedEvents(strProjectId, strPackageId, u64Latest, u64EpisodeIndex,
                                           nullptr, &jsEpisode);
        } catch (const Error &errorLoad) {
            // - 已发布标注存在却读不到时不能退化成空草稿（§5）：否则领取者会拿
            // 空事件集提交，把旧标注覆盖掉。这里让领取直接失败。
            return {errorLoad.m_nStatus,
                    {{"error", {{"code", errorLoad.m_strCode},
                                {"message", errorLoad.what()}}}}};
        }
    }
    // - 令牌在 apply 内轮换（同一用户重新领取使旧标签页只读，§4.2）。
    AnnotationEpisodeRecord next = current;
    next.m_strProjectId = strProjectId;
    next.m_strPackageId = strPackageId;
    next.m_u64EpisodeIndex = u64EpisodeIndex;
    next.m_strLeaseUserId = strUserId;
    next.m_strLeaseTokenDigest = strLeaseDigest;
    next.i64LeaseExpiresMs = i64Expires;
    const auto optResult = commit(cmd::encodeClaimAnnotationEpisode(
        strProjectId, strPackageId, u64EpisodeIndex, strUserId, strLeaseDigest, i64Expires, i64Now,
        encodeAnnotationEpisode(next)));
    if (!optResult.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "领取未提交，写入未达多数派"}}}}};
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optResult, "claim_annotation 结果");
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "领取未提交，写入未达多数派"}}}}};
    }
    if (!jsApply.value("ok", false)) {
        const std::string strCode = jsApply.value("code", "lease_conflict");
        Json jsErr = {{"error", {{"code", strCode},
                                 {"message", jsApply.value("message", "领取冲突")}}}};
        if (strCode == "lease_conflict") {
            // - 只读响应给领取者显示名与到期时间，不返回令牌或草稿（§5）。
            jsErr["holder"] = annotationLeaseHolder(strProjectId, strPackageId, u64EpisodeIndex);
        }
        return {409, jsErr};
    }
    const AnnotationEpisodeRecord stored = decodeAnnotationEpisode(
                                               jsApply.value("response", Json::object())
                                                   .value("episode_json", "{}"))
                                               .value_or(next);
    // 以状态机里最终生效的记录返回草稿：并发保存过草稿时 Leader 的快照已被 apply 判为过期
    //
    // - 此时必须把当前草稿交给领取者，否则他拿着旧事件提交，等于把并发编辑覆盖掉。
    Json jsDraft = jsEvents;
    if (!stored.m_strDraftJson.empty()) {
        try {
            jsDraft = parseJsonStrict(stored.m_strDraftJson, "草稿");
        } catch (const std::exception &) {
            jsDraft = jsEvents;
        }
    }
    Json jsOut = {{"lease_token", strLeaseToken},
                  {"expires_at", formatRfc3339(
                                     TimePoint(std::chrono::milliseconds(stored.i64LeaseExpiresMs)))},
                  {"draft_revision", stored.m_u64DraftRevision},
                  {"episode_published_version", stored.m_u64PublishedVersion},
                  {"episode", jsEpisode.is_object() ? jsEpisode : emptyAnnotationEpisodeFields()},
                  {"draft", jsDraft}};
    return {201, jsOut};
    return {201, jsOut};
}

// - 只读领取信息：仅返回持有者显示名与到期时间，不返回令牌或草稿（§5）。
Json DistributedEngine::annotationLeaseHolder(const std::string &strProjectId,
                                              const std::string &strPackageId,
                                              uint64_t u64EpisodeIndex) {
    const auto optEpisode = loadAnnotationEpisode(strProjectId, strPackageId, u64EpisodeIndex);
    if (!optEpisode.has_value() || optEpisode->m_strLeaseUserId.empty() ||
        optEpisode->i64LeaseExpiresMs <= nowMs()) {
        return Json::object();
    }
    std::string strDisplay = optEpisode->m_strLeaseUserId;
    if (const auto optUser = loadUserById(optEpisode->m_strLeaseUserId)) {
        strDisplay = optUser->m_strDisplayName.empty() ? optUser->m_strUsername
                                                       : optUser->m_strDisplayName;
    }
    return Json{{"display_name", strDisplay},
                {"expires_at", formatRfc3339(
                                   TimePoint(std::chrono::milliseconds(
                                       optEpisode->i64LeaseExpiresMs)))}};
}

EngineResult DistributedEngine::annotationRenew(const std::string &strProjectId,
                                                const std::string &strPackageId,
                                                uint64_t u64EpisodeIndex,
                                                const std::string &strLeaseToken) {
    const std::string strLeaseDigest = tokenDigest(strLeaseToken);
    const int64_t i64Expires = nowMs() + m_config.m_nAnnotationLeaseSeconds * 1000LL;
    const auto optResult = commit(cmd::encodeRenewAnnotationLease(
        strProjectId, strPackageId, u64EpisodeIndex, strLeaseDigest, i64Expires, nowMs()));
    if (!optResult.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "续租未提交，写入未达多数派"}}}}};
    }
    Json jsApply = parseJsonStrict(*optResult, "renew_annotation 结果");
    if (!jsApply.value("ok", false)) {
        return {409, {{"error", {{"code", jsApply.value("code", "lease_conflict")},
                                 {"message", jsApply.value("message", "租约冲突")}}}}};
    }
    return {200, {{"expires_at",
                   formatRfc3339(TimePoint(std::chrono::milliseconds(i64Expires)))}}};
}

EngineResult DistributedEngine::annotationRelease(const std::string &strProjectId,
                                                  const std::string &strPackageId,
                                                  uint64_t u64EpisodeIndex,
                                                  const std::string &strLeaseToken) {
    const std::string strLeaseDigest = tokenDigest(strLeaseToken);
    // - 结果来源：正常路径提交 Raft；测试缝（非空）直接给出结果串，用于确定性覆盖
    // "结果不可解析/未知失败码"这类只在跨版本边界出现的形状。
    const auto optResult = m_optTestReleaseApplyResult.has_value()
                               ? m_optTestReleaseApplyResult
                               : commit(cmd::encodeReleaseAnnotationLease(
                                     strProjectId, strPackageId, u64EpisodeIndex, strLeaseDigest));
    if (!optResult.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "释放未提交，写入未达多数派"}}}}};
    }
    // - （设计 D3）：释放必须解析 apply 结果，不能"有结果就报成功"。
    // - 结构合法 ok=true（含记录已不存在） -> 204，无操作
    // 结构合法 ok=false + code=lease_conflict -> 204，无操作（令牌不匹配/已被他人持有
    // - api.md 明确令牌不匹配仍幂等 204 且不得释放他人租约，因此这里不改成 403）
    // 提交未完成/存储失败/结果不可解析/缺字段/未知码 -> 503 database_unavailable，
    // 绝不把未生效的释放报成成功（否则调用方会以为租约已释放，实际仍被占用）
    switch (parseReleaseAnnotationResult(*optResult)) {
        case ReleaseAnnotationOutcome::kReleased:
        case ReleaseAnnotationOutcome::kLeaseConflictNoop:
            return {204, Json()};
        case ReleaseAnnotationOutcome::kFailure:
            break;
    }
    // - 只记故障类别：令牌摘要与请求正文都不进日志。
    logWarn("engine.release_annotation_unusable",
            {{"node_id", m_config.m_strNodeId}, {"category", "release_result_unusable"}});
    return {503, {{"error", {{"code", "database_unavailable"},
                             {"message", "释放未生效或结果不可用"}}}}};
}

DistributedEngine::ReleaseAnnotationOutcome DistributedEngine::parseReleaseAnnotationResult(
    const std::string &strResult) {
    // - 判据与提交侧共用一份：坏 JSON、非对象、缺 ok、ok 非布尔都按基础设施失败；这些
    // 形状既不能证明释放已生效，也不能证明"令牌不匹配"（后者必须由 apply 明确给出）。
    Json js;
    try {
        js = parseJsonStrict(strResult, "release_annotation 结果");
    } catch (const std::exception &) {
        return ReleaseAnnotationOutcome::kFailure;
    }
    if (!js.is_object() || !js.contains("ok") || !js["ok"].is_boolean()) {
        return ReleaseAnnotationOutcome::kFailure;
    }
    if (js["ok"].get<bool>()) {
        return ReleaseAnnotationOutcome::kReleased;
    }
    // - 失败时的 code 必须是已知的字符串：未知码可能来自更高版本节点的新语义，
    // 当成"无操作成功"会把未释放的租约报成已释放。
    if (const auto iterCode = js.find("code");
        iterCode != js.end() && iterCode->is_string() &&
        iterCode->get<std::string>() == "lease_conflict") {
        return ReleaseAnnotationOutcome::kLeaseConflictNoop;
    }
    return ReleaseAnnotationOutcome::kFailure;
}

EngineResult DistributedEngine::annotationSaveDraft(const std::string &strProjectId,
                                                    const std::string &strPackageId,
                                                    uint64_t u64EpisodeIndex,
                                                    const std::string &strLeaseToken,
                                                    uint64_t u64ExpectedRevision,
                                                    const Json &jsEvents,
                                                    const Json &jsEpisode) {
    // - 时长未知时仅做下界与 kind 校验（预览索引在准备后才可用）。
    uint64_t u64Duration = 0;
    if (const auto optWorkspace = loadAnnotationWorkspace(strProjectId, strPackageId)) {
        const auto optIndex = loadPreviewIndex(*optWorkspace);
        if (optIndex.has_value()) {
            // - §5：越界 episode 直接拒绝（此前索引缺该 episode 时按时长 0 放行）。
            if (const auto optHas = indexHasEpisode(*optIndex, u64EpisodeIndex);
                optHas.has_value() && !*optHas) {
                return {404, {{"error", {{"code", "not_found"},
                                         {"message", "episode 不在该数据集的索引范围内"}}}}};
            }
            for (const Json &jsEpisodeRow : (*optIndex).value("episodes", Json::array())) {
                if (jsEpisodeRow.value("episode_index", 0ULL) == u64EpisodeIndex) {
                    u64Duration = jsEpisodeRow.value("duration_us", 0ULL);
                    break;
                }
            }
        }
    }
    std::string strError;
    if (!validateAnnotationEvents(jsEvents, u64Duration, m_config.m_nAnnotationMaxEvents,
                                  static_cast<size_t>(m_config.m_nAnnotationMaxNoteBytes),
                                  strError)) {
        return {422, {{"error", {{"code", "invalid_annotation"}, {"message", strError}}}}};
    }
    // - episode 记录（§11.1）：草稿阶段就拒绝未知键/非法值；空对象/缺省表示保持现状。
    const bool bHasEpisode = jsEpisode.is_object() && !jsEpisode.empty();
    if (bHasEpisode && !validateAnnotationEpisode(jsEpisode, u64Duration, strError)) {
        return {422, {{"error", {{"code", "invalid_annotation"}, {"message", strError}}}}};
    }
    const size_t nDraftBytes = jsEvents.dump().size();
    if (nDraftBytes > m_config.m_nAnnotationMaxDraftBytes) {
        // - 草稿超限与 Manifest 容量无关：用独立错误码（api.md §句柄错误表）。
        return {413, {{"error", {{"code", "draft_too_large"},
                                 {"message", "草稿正文超过上限"}}},
                      {"actual_bytes", nDraftBytes},
                      {"limit_bytes", m_config.m_nAnnotationMaxDraftBytes}}};
    }
    const std::string strLeaseDigest = tokenDigest(strLeaseToken);
    // - §3.1：原始映射指纹不一致即停止使用工作区（源包被替换/改写）。
    if (const auto optWorkspaceNow = loadAnnotationWorkspace(strProjectId, strPackageId);
        optWorkspaceNow.has_value()) {
        if (const std::string strMismatch = checkWorkspaceRawDigest(*optWorkspaceNow);
            !strMismatch.empty()) {
            return {409, {{"error", {{"code", "invalid_state"}, {"message", strMismatch}}}}};
        }
    }
    const auto optResult = commit(cmd::encodePutAnnotationDraft(
        strProjectId, strPackageId, u64EpisodeIndex, strLeaseDigest, u64ExpectedRevision,
        jsEvents.dump(), bHasEpisode ? jsEpisode.dump() : std::string(), nowMs()));
    if (!optResult.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "草稿未提交，写入未达多数派"}}}}};
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optResult, "put_annotation_draft 结果");
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "草稿未提交，写入未达多数派"}}}}};
    }
    if (!jsApply.value("ok", false)) {
        const std::string strCode = jsApply.value("code", "lease_conflict");
        const int nStatus = strCode == "draft_conflict" ? 409 : 409;
        return {nStatus, {{"error", {{"code", strCode},
                                     {"message", jsApply.value("message", "草稿冲突")}}}}};
    }
    const AnnotationEpisodeRecord stored =
        decodeAnnotationEpisode(jsApply.value("response", Json::object())
                                    .value("episode_json", "{}"))
            .value_or(AnnotationEpisodeRecord());
    return {200, {{"draft_revision", stored.m_u64DraftRevision},
                  {"saved_at", formatRfc3339(
                                   TimePoint(std::chrono::milliseconds(stored.i64DraftSavedAtMs)))}}};
}

EngineResult DistributedEngine::annotationPutReview(const std::string &strProjectId,
                                                    const std::string &strPackageId,
                                                    uint64_t u64EpisodeIndex,
                                                    const std::string &strLeaseToken,
                                                    const Json &jsReview,
                                                    const std::string &strUserId,
                                                    const std::string &strIdempotencyKey) {
    if (strUserId.empty()) {
        return {403, {{"error", {{"code", "forbidden"}, {"message", "审核需要用户会话"}}}}};
    }
    if (strIdempotencyKey.empty()) {
        return {400, {{"error", {{"code", "invalid_request"},
                                 {"message", "审核接口必须携带 Idempotency-Key"}}}}};
    }
    if (workflow::enabled(*m_meta))
        return {409, {{"error", {{"code", "workflow_upgrade_required"}, {"message", "请使用包含检查轮次的新审核界面"}}}}};
    // - §5 的请求体把 lease_token 与审核上下文放在同一层：令牌是传输字段，
    // 不属于审核记录（也不进请求指纹；重新领取会轮换令牌，不该让同键重放变 409）。
    Json jsContext = jsReview.is_object() ? jsReview : Json::object();
    jsContext.erase("lease_token");
    std::string strError;
    if (!validateAnnotationReview(jsContext, false, strError)) {
        return {422, {{"error", {{"code", "invalid_review"}, {"message", strError}}}}};
    }
    // - 幂等键按接口隔离（c1）：与 submit/draft 使用不同作用域后缀，避免跨接口静默回放。
    const std::string strScopedKey = scopeIdempotencyKey(
        "review", strPackageId + "|" + std::to_string(u64EpisodeIndex), strIdempotencyKey);
    const std::string strFingerprint = idempotencyFingerprint(
        Json{{"project_id", strProjectId},
             {"package_id", strPackageId},
             {"episode_index", u64EpisodeIndex},
             {"review", jsContext}});
    if (const auto optCached = m_meta->getIdempotencyRecord(strProjectId, strScopedKey);
        optCached.has_value()) {
        const std::string strStored = optCached->value("fingerprint", std::string());
        if (!strStored.empty() && strStored != strFingerprint) {
            return {409, {{"error", {{"code", "idempotency_conflict"},
                                     {"message", "同一幂等键的请求内容不同"}}}}};
        }
        EngineResult resReplay;
        resReplay.m_nStatus = optCached->value("status", 0);
        resReplay.m_jsBody =
            parseJsonStrict(optCached->value("response", std::string("{}")), "replay");
        return resReplay;
    }
    const auto optEpisode = loadAnnotationEpisode(strProjectId, strPackageId, u64EpisodeIndex);
    if (!optEpisode.has_value()) {
        return {409, {{"error", {{"code", "lease_conflict"},
                                 {"message", "尚未领取该 episode"}}}}};
    }
    // - Leader 只补服务端字段并做快速失败；租约、qc_stale 与 review_seq 在 apply 内裁决。
    Json jsBody = jsContext;
    jsBody["review_id"] = randomId();
    jsBody["reviewer_id"] = strUserId;
    jsBody["annotator_id"] = optEpisode->m_strAnnotatorId;
    jsBody["created_at"] = nowRfc3339();
    // - 标注路径从本机配置确定性算出后随命令携带：配置读取只发生在 Leader，一旦写进
    // 日志，各副本重放时都使用同一对路径（apply 内不读 m_config）。
    const std::string strAnnotationPath =
        annotationJsonlPath(m_config.m_strAnnotationPathPrefixV2, u64EpisodeIndex);
    const std::string strLegacyAnnotationPath =
        annotationJsonlPath(m_config.m_strAnnotationPathPrefix, u64EpisodeIndex);
    const auto optResult = commit(cmd::encodePutAnnotationReview(
        strProjectId, strPackageId, u64EpisodeIndex, tokenDigest(strLeaseToken), strAnnotationPath,
        strLegacyAnnotationPath, dumpJson(jsBody), strScopedKey, strFingerprint, epochMsNow(),
        nowMs()));
    if (!optResult.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "审核记录未提交，写入未达多数派"}}}}};
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optResult, "put_annotation_review 结果");
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "审核记录未提交，写入未达多数派"}}}}};
    }
    if (!jsApply.value("ok", false)) {
        const std::string strCode = jsApply.value("code", "lease_conflict");
        const int nStatus = strCode == "invalid_review" ? 422 : 409;
        return {nStatus, {{"error", {{"code", strCode},
                                     {"message", jsApply.value("message", "审核冲突")}}}}};
    }
    return {201, jsApply.value("response", Json::object())};
}

EngineResult DistributedEngine::annotationListEpisodes(const std::string &strProjectId,
                                                       const std::string &strPackageId, int nLimit,
                                                       const std::string &strCursor) {
    const auto optPackage = readPackageMetaStrict(*m_meta, strPackageId);
    if (!optPackage.has_value() ||
        packageFromJson(*optPackage).m_strProjectId != strProjectId) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "数据包不存在"}}}}};
    }
    // - 审核队列要一次拿到全部 episode：索引给出全集（含从未领取者），状态记录覆盖其上。
    std::vector<uint64_t> vEpisodes;
    bool bIndexLoaded = false;
    if (const auto optWorkspace = loadAnnotationWorkspace(strProjectId, strPackageId);
        optWorkspace.has_value()) {
        if (const auto optIndex = loadPreviewIndex(*optWorkspace); optIndex.has_value()) {
            bIndexLoaded = true;
            for (const Json &jsEpisode : (*optIndex).value("episodes", Json::array())) {
                if (vEpisodes.size() >= kMaxAdminListScanEntries) {
                    return {503, {{"error", {{"code", "resource_limit"},
                                             {"message", "Episode 列表规模超过单次查询上限"}}}}};
                }
                vEpisodes.push_back(jsEpisode.value("episode_index", 0ULL));
            }
        }
    }
    // - READY 工作区的预览索引是 Episode 全集；逐项点查状态，不能每个分页请求都把
    // 整个 annotation/episode 前缀物化到内存。没有索引时保留旧数据的只读回退。
    if (!bIndexLoaded) {
        const std::string strPrefix =
            keyAnnotationEpisodePackagePrefix(strProjectId, strPackageId);
        std::string strAfterScan;
        bool bScanDone = false;
        size_t nScanned = 0;
        while (!bScanDone) {
            const MetaState::ScanPage page = m_meta->scanGenericWithKeysFrom(
                MetaState::cfMeta(), strPrefix, strAfterScan, 256);
            if (page.m_bError) {
                return {503, {{"error", {{"code", "database_unavailable"},
                                         {"message", "Episode 列表读取不完整，请重试"}}}}};
            }
            for (const auto &entry : page.m_vEntries) {
                strAfterScan = entry.m_strKey;
                if (++nScanned > kMaxAdminListScanEntries) {
                    return {503, {{"error", {{"code", "resource_limit"},
                                             {"message", "Episode 列表规模超过单次查询上限"}}}}};
                }
                const auto optRecord = decodeAnnotationEpisode(entry.m_strValue);
                if (optRecord.has_value()) {
                    vEpisodes.push_back(optRecord->m_u64EpisodeIndex);
                }
            }
            if (!page.m_bTruncated || page.m_vEntries.empty()) {
                bScanDone = true;
            }
        }
    }
    std::sort(vEpisodes.begin(), vEpisodes.end());
    vEpisodes.erase(std::unique(vEpisodes.begin(), vEpisodes.end()), vEpisodes.end());
    // - 游标沿用其他列表：过滤指纹 + 最后一个 episode_index（换包即拒）。
    // - 注意 episode_index 从 0 开始，因此必须显式区分"没有游标"与"游标为 0"。
    const bool bHasCursor = !strCursor.empty();
    uint64_t u64After = 0;
    if (bHasCursor) {
        std::string strDecoded;
        if (!base64UrlDecode(strCursor, strDecoded)) {
            return {400, {{"error", {{"code", "invalid_request"}, {"message", "游标非法"}}}}};
        }
        const size_t nColon = strDecoded.find_last_of(':');
        if (nColon == std::string::npos || strDecoded.substr(0, nColon) != strPackageId) {
            return {400, {{"error", {{"code", "invalid_request"},
                                     {"message", "游标非法或与当前查询不匹配"}}}}};
        }
        try {
            u64After = std::stoull(strDecoded.substr(nColon + 1));
        } catch (const std::exception &) {
            return {400, {{"error", {{"code", "invalid_request"}, {"message", "游标非法"}}}}};
        }
    }
    Json jsItems = Json::array();
    bool bHasMore = false;
    uint64_t u64Last = 0;
    for (uint64_t u64Index : vEpisodes) {
        if (bHasCursor && u64Index <= u64After) {
            continue;
        }
        if (static_cast<int>(jsItems.size()) >= nLimit) {
            bHasMore = true;
            break;
        }
        const auto optRecord = loadAnnotationEpisode(strProjectId, strPackageId, u64Index);
        const bool bHasRecord = optRecord.has_value();
        AnnotationEpisodeRecord record;
        if (bHasRecord) {
            record = *optRecord;
        }
        jsItems.push_back(
            {{"episode_index", u64Index},
             // - published_version：该 episode 最近一次提交产生的源包版本（0 = 从未提交）。
             {"episode_published_version", record.m_u64PublishedVersion},
             {"has_draft", bHasRecord && !record.m_strDraftJson.empty()},
             {"draft_revision", record.m_u64DraftRevision},
             {"draft_saved_at", (bHasRecord && record.i64DraftSavedAtMs > 0)
                                    ? Json(formatRfc3339(TimePoint(std::chrono::milliseconds(
                                          record.i64DraftSavedAtMs))))
                                    : Json(nullptr)},
             {"annotator_id", record.m_strAnnotatorId},
             {"review_seq", record.m_u64ReviewSeq},
             // - 与 GET episode 同一形状（§5）：只给展示名与到期时间，永不返回令牌。
             {"lease", annotationLeaseHolder(strProjectId, strPackageId, u64Index)}});
        u64Last = u64Index;
    }
    Json jsNext = nullptr;
    if (bHasMore) {
        jsNext = base64UrlEncode(strPackageId + ":" + std::to_string(u64Last));
    }
    return {200, {{"items", jsItems}, {"next_cursor", jsNext}}};
}

EngineResult DistributedEngine::annotationListReviews(const std::string &strProjectId,
                                                      const std::string &strPackageId,
                                                      uint64_t u64EpisodeIndex, int nLimit,
                                                      const std::string &strCursor) {
    const std::string strPrefix =
        keyAnnotationReviewPrefix(strProjectId, strPackageId, u64EpisodeIndex);
    const std::string strFilter = strPackageId + "|" + std::to_string(u64EpisodeIndex);
    uint64_t u64After = 0;
    if (!strCursor.empty()) {
        std::string strDecoded;
        if (!base64UrlDecode(strCursor, strDecoded)) {
            return {400, {{"error", {{"code", "invalid_request"}, {"message", "游标非法"}}}}};
        }
        const size_t nColon = strDecoded.find_last_of(':');
        if (nColon == std::string::npos || strDecoded.substr(0, nColon) != strFilter) {
            return {400, {{"error", {{"code", "invalid_request"},
                                     {"message", "游标非法或与当前查询不匹配"}}}}};
        }
        try {
            u64After = std::stoull(strDecoded.substr(nColon + 1));
        } catch (const std::exception &) {
            return {400, {{"error", {{"code", "invalid_request"}, {"message", "游标非法"}}}}};
        }
    }
    Json jsItems = Json::array();
    // 分页只越过已消费的记录：本页返回的合法正文、以及被跳过的损坏正文都算已消费
    //
    // - 达到 limit 后窥视到但未返回的记录不算消费。
    // 旧实现把游标推进到最后扫描到的序号（含未返回的窥视记录），序号 1、2、3、limit=1 时会返回1、
    // 3，永久漏掉 2。
    uint64_t u64LastConsumed = u64After;
    size_t nCorruptSkipped = 0;
    const std::string strAfterKey =
        u64After == 0 ? std::string() : keyAnnotationReview(
                                         strProjectId, strPackageId, u64EpisodeIndex, u64After);
    const MetaState::ScanPage page = m_meta->scanGenericWithKeysFrom(
        MetaState::cfMeta(), strPrefix, strAfterKey, static_cast<size_t>(nLimit) + 1);
    if (page.m_bError) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "审核记录列表读取不完整，请重试"}}}}};
    }
    // - 底层扫描被截断 = 还有未读条目：本页即使已消费全部返回条目，也必须给出下一页。
    bool bHasMore = page.m_bTruncated;
    for (const auto &entry : page.m_vEntries) {
        const std::string &strKey = entry.m_strKey;
        // - 键的序号后缀是固定 8 字节。扫描窗口内出现无法解码序号的损坏键即报读取错误：
        // 无法证明它后面没有记录，静默跳过会把"可能还有数据"伪装成成功（或让游标重复）。
        const auto optSeq = strKey.size() >= strPrefix.size() + 8
                                ? decodeUint64(strKey.substr(strKey.size() - 8))
                                : std::nullopt;
        if (!optSeq.has_value()) {
            return {500, {{"error", {{"code", "internal_error"},
                                     {"message", "审核记录键损坏，无法继续分页"}}}}};
        }
        if (*optSeq <= u64After) {
            continue;  // 排他续扫的保险：游标之前的记录不属于本页
        }
        if (static_cast<int>(jsItems.size()) >= nLimit) {
            // - 本页已满：这条只是窥视，尚未消费。不推进游标即退出，下一页从
            // last_consumed 续读时这条记录仍会被返回（不会被越过）。
            bHasMore = true;
            break;
        }
        const auto optReview = decodeAnnotationReview(entry.m_strValue);
        if (!optReview.has_value()) {
            // - 正文损坏：已确认无法返回，记为已消费并继续，避免损坏记录把游标钉死。
            u64LastConsumed = *optSeq;
            ++nCorruptSkipped;
            continue;
        }
        jsItems.push_back(optReview->m_jsBody);
        u64LastConsumed = *optSeq;
    }
    if (nCorruptSkipped > 0) {
        // - 损坏正文已越过，响应仍是 200；逐页汇总计数与结构化日志留下可观测痕迹。
        Metrics::instance().increment("sp_annotation_review_corrupt_total",
                                      static_cast<int64_t>(nCorruptSkipped));
        logWarn("annotation.review_body_corrupt",
                {{"project_id", strProjectId},
                 {"package_id", strPackageId},
                 {"episode_index", u64EpisodeIndex},
                 {"skipped", nCorruptSkipped}});
    }
    Json jsNext = nullptr;
    if (bHasMore) {
        // - 还有后续数据却拿不出可推进的游标：返回明确读取错误，绝不返回重复游标伪装成功。
        if (u64LastConsumed <= u64After) {
            return {500, {{"error", {{"code", "internal_error"},
                                     {"message", "审核记录分页游标无法推进"}}}}};
        }
        jsNext = base64UrlEncode(strFilter + ":" + std::to_string(u64LastConsumed));
    }
    return {200, {{"items", jsItems}, {"next_cursor", jsNext}}};
}

EngineResult DistributedEngine::annotationSubmit(const std::string &strProjectId,
                                                 const std::string &strPackageId,
                                                 uint64_t u64EpisodeIndex,
                                                 const std::string &strLeaseToken,
                                                 uint64_t u64DraftRevision,
                                                 uint64_t u64BaseEpisodePublishedVersion,
                                                 const std::string &strIdempotencyKey,
                                                 const Json &jsReview,
                                                 const std::string &strUserId, const Json &jsActor) {
    // §3.3：空用户身份在读取幂等结果、草稿与写 Blob 之前拒绝
    //
    // - 与 claim/review 对齐；否则匿名调用会先落一个幂等记录（甚至写出一份标注 Blob）才失败。
    // - 合法身份的幂等重放不受影响；此判定只看入参，不改变任何状态机重放结果。
    if (strUserId.empty()) {
        return {403, {{"error", {{"code", "forbidden"}, {"message", "提交标注需要用户会话"}}}}};
    }
    if (strIdempotencyKey.empty()) {
        return {400, {{"error", {{"code", "invalid_request"},
                                 {"message", "提交接口必须携带 Idempotency-Key"}}}}};
    }
    // - 幂等键分域（§3.1）+ 请求指纹：同键同内容回放原结果，同键异内容 409。
    const std::string strScopedKey = scopeIdempotencyKey(
        "submit", strPackageId + "|" + std::to_string(u64EpisodeIndex), strIdempotencyKey);
    const std::string strFingerprint = idempotencyFingerprint(
        Json{{"project_id", strProjectId},
             {"package_id", strPackageId},
             {"episode_index", u64EpisodeIndex},
             {"draft_revision", u64DraftRevision},
             {"base_episode_published_version", u64BaseEpisodePublishedVersion},
             // - review 计入请求指纹（§5）：同键同指纹重放返回原结果，同键异内容 409。
             {"review", jsReview.is_object() && !jsReview.empty() ? jsReview : Json(nullptr)}});
    if (const auto optCached = m_meta->getIdempotencyRecord(strProjectId, strScopedKey);
        optCached.has_value()) {
        const std::string strStored = optCached->value("fingerprint", std::string());
        if (!strStored.empty() && strStored != strFingerprint) {
            return {409, {{"error", {{"code", "idempotency_conflict"},
                                     {"message", "同一幂等键的请求内容不同"}}}}};
        }
        EngineResult resReplay;
        resReplay.m_nStatus = optCached->value("status", 0);
        resReplay.m_jsBody =
            parseJsonStrict(optCached->value("response", std::string("{}")), "replay");
        return resReplay;
    }
    // - 项目质量激活门控（§4.1/§4.2）：本次提交是否进入新版模式只由激活记录决定。
    //
    // - 暂停且曾启用的项目拒绝新提交，在途任务继续执行；错误码固定为
    //   quality_submission_paused（HTTP 409）。
    // - 启用但配置不可用同样拒绝：不能让提交落到缺冻结配置的任务上。
    const workflow::SubmissionQuality quality =
        workflow::submissionQuality(*m_meta, strProjectId);
    if (quality.m_bPaused) {
        // 暂停门控每拒绝一次新提交计一次；在途任务不受影响。
        Metrics::instance().increment("sp_quality_submission_paused_total");
        return {409, {{"error", {{"code", workflow::kQualitySubmissionPaused},
                                 {"message", "项目已暂停质检提交，请联系管理员恢复"}}}}};
    }
    if (!quality.m_strError.empty()) {
        return {409, {{"error", {{"code", "invalid_state"}, {"message", quality.m_strError}}}}};
    }
    // - 1) 预检（快速失败；权威裁决在 apply 内，§6 第 3–4 步）。
    const auto optWorkspace = loadAnnotationWorkspace(strProjectId, strPackageId);
    if (!optWorkspace.has_value()) {
        return {409, {{"error", {{"code", "invalid_state"}, {"message", "工作区尚未准备"}}}}};
    }
    const AnnotationWorkspaceRecord workspace = resolveWorkspaceState(*optWorkspace);
    if (workspace.m_strPrepState != "READY") {
        return {409, {{"error", {{"code", "invalid_state"}, {"message", "预览尚未就绪"}}}}};
    }
    // - §5：episode 必须在预览索引的范围内（越界拒绝，不再进入租约/草稿校验）。
    uint64_t u64Duration = 0;  // episode 时长：episode 记录校验 failures[].at_us 的上界
    if (const auto optIndexSubmit = loadPreviewIndex(workspace); optIndexSubmit.has_value()) {
        if (const auto optHas = indexHasEpisode(*optIndexSubmit, u64EpisodeIndex);
            optHas.has_value() && !*optHas) {
            return {404, {{"error", {{"code", "not_found"},
                                     {"message", "episode 不在该数据集的索引范围内"}}}}};
        }
        for (const Json &jsItem : (*optIndexSubmit).value("episodes", Json::array())) {
            if (jsItem.value("episode_index", 0ULL) == u64EpisodeIndex) {
                u64Duration = jsItem.value("duration_us", 0ULL);
                break;
            }
        }
    }
    const auto optEpisode = loadAnnotationEpisode(strProjectId, strPackageId, u64EpisodeIndex);
    if (!optEpisode.has_value()) {
        return {409, {{"error", {{"code", "lease_conflict"}, {"message", "尚未领取该 episode"}}}}};
    }
    // - （设计 D2）：请求携带的 draft_revision 必须与本次读到的草稿快照
    // 绑定。只在 apply 内比较"当前修订号 == 命令修订号"发现不了下面的交错：Leader 先读到
    // rev4，保存 rev5 的命令随后生效，请求再声称提交 rev5；两侧都等于 5，而序列化用的
    // 是 rev4 的事件。因此在取得快照之后、序列化与写 Blob 之前先比对一次，不一致立即
    // 拒绝（预检不写 Blob、不提交）。预检之后的并发保存仍由 apply 的修订号检查拒绝，
    // 可能留下的已提交但无版本引用的 Blob 交给既有孤儿回收，不在失败路径里删文件。
    // - 放在这里而不是更后面：任何序列化输入都取自这一份快照，越早拒绝越不会浪费写放大。
    if (optEpisode->m_u64DraftRevision != u64DraftRevision) {
        return {409, {{"error", {{"code", "draft_conflict"},
                                 {"message", "草稿修订号不一致，请重新领取"}}}}};
    }
    const std::string strLeaseDigest = tokenDigest(strLeaseToken);
    (void)strLeaseDigest;  // 租约在 apply 内校验
    const auto optPackage = readPackageMetaStrict(*m_meta, strPackageId);
    if (!optPackage.has_value()) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "数据包不存在"}}}}};
    }
    const PackageStore packageEntry = packageFromJson(*optPackage);
    const uint64_t u64Latest = packageEntry.m_u64LatestVersion;
    // - 2) 序列化 JSONL 并先写 Blob（READY/committed），此阶段不改变可见版本。
    const auto optLabels = loadAnnotationLabels(strProjectId);
    std::map<std::string, std::string> mapNames;
    if (optLabels.has_value()) {
        for (const AnnotationLabel &label : optLabels->m_vLabels) {
            if (label.m_bActive) {
                mapNames[label.m_strLabelId] = label.m_strName;
            }
        }
    }
    Json jsDraft = Json::array();
    try {
        jsDraft = parseJsonStrict(optEpisode->m_strDraftJson, "草稿");
    } catch (const std::exception &) {
        jsDraft = Json::array();
    }
    // - 标签必须仍 active（§4.1）：草稿引用了已停用标签时返回 label_conflict。
    for (const Json &jsEvent : jsDraft) {
        if (!mapNames.contains(jsEvent.value("label_id", std::string()))) {
            return {409, {{"error", {{"code", "label_conflict"},
                                     {"message", "草稿引用了已停用或不存在的标签"}}}}};
        }
    }
    // - episode 记录（§11.1）：取该 episode 草稿里持久化的记录；未提供时写 null 字段。
    Json jsEpisode = Json::object();
    if (!optEpisode->m_strEpisodeJson.empty()) {
        try {
            jsEpisode = parseJsonStrict(optEpisode->m_strEpisodeJson, "episode 记录");
        } catch (const std::exception &) {
            jsEpisode = Json::object();
        }
    }
    std::string strJsonl;
    std::string strError;
    // - review 上下文（§5）：只接受 ADJUST/RELABEL 与 rule_ids/adjust_basis/reason/qc_ref
    // - reviewer_id/annotator_id/created_at 由服务端补，old/new 摘要与 qc_stale 由 apply 裁决。
    std::string strReviewJson;
    if (jsReview.is_object() && !jsReview.empty()) {
        if (!validateAnnotationReview(jsReview, true, strError)) {
            return {422, {{"error", {{"code", "invalid_review"}, {"message", strError}}}}};
        }
        Json jsReviewBody = jsReview;
        jsReviewBody["review_id"] = randomId();
        jsReviewBody["reviewer_id"] = strUserId;
        // - annotator_id = 该 episode 上一次提交者（本次提交的作者另存 episode.annotator_id）。
        jsReviewBody["annotator_id"] = optEpisode->m_strAnnotatorId;
        jsReviewBody["created_at"] = nowRfc3339();
        strReviewJson = dumpJson(jsReviewBody);
    }
    if (!validateAnnotationEpisode(jsEpisode, u64Duration, strError) ||
        !serializeAnnotationJsonl(u64EpisodeIndex, jsEpisode, jsDraft, mapNames, strJsonl,
                                  strError)) {
        return {422, {{"error", {{"code", "invalid_annotation"}, {"message", strError}}}}};
    }
    // 提交一律写 v2 路径（§11.1）同 episode 的 v1 条目在 apply 合并时移除（惰性迁移）
    //
    // - 条目上限复核（§4.3）：重交同一 episode 只替换/迁移条目，不增加条目数；容量不足时返回 413
    // 并附当前条目数/所需条目数/配置上限。
    const std::string strAnnotationPath = annotationJsonlPath(
        m_config.m_strAnnotationPathPrefixV2, u64EpisodeIndex);
    const std::string strLegacyAnnotationPath =
        annotationJsonlPath(m_config.m_strAnnotationPathPrefix, u64EpisodeIndex);
    if (packageEntry.m_u64LatestVersion > 0) {
        const auto optLatestVersion =
            m_meta->getPackageVersion(strPackageId, packageEntry.m_u64LatestVersion);
        if (optLatestVersion.has_value()) {
            const VersionStore latestVersion = versionFromJson(*optLatestVersion);
            if (latestVersion.m_optManifest.has_value()) {
                const Json &jsManifest = *latestVersion.m_optManifest;
                std::string strManifestError;
                if (!jsManifest.is_object() || !jsManifest.contains("entries") ||
                    !validateAnnotationManifestEntries(jsManifest["entries"], strManifestError)) {
                    return {422, {{"error", {{"code", "invalid_manifest"},
                        {"message", strManifestError.empty() ? "已发布 Manifest 缺少 entries"
                                                               : strManifestError}}}}};
                }
                // - 预检必须与 apply 的合并结果一致：净增计数由公共纯函数给出
                // （新增 v2、移除该 episode 的 v1 与旧 v2），迁移场景不增加条目数。
                const Json jsEntries = (*latestVersion.m_optManifest)["entries"];
                const std::size_t nCurrentEntries = jsEntries.is_array() ? jsEntries.size() : 0U;
                const std::size_t nRequiredEntries = annotationRequiredEntryCount(
                    jsEntries, strAnnotationPath, strLegacyAnnotationPath);
                if (nRequiredEntries > static_cast<size_t>(m_config.m_nMaxManifestEntries)) {
                    return {413,
                            {{"error", {{"code", "manifest_capacity_exceeded"},
                                        {"message", "Manifest 条目数将超过上限"}}},
                             {"current_entries", nCurrentEntries},
                             {"required_entries", nRequiredEntries},
                             {"limit", m_config.m_nMaxManifestEntries}}};
                }
            }
        }
    }
    const std::string strBlobId = randomId();
    const std::string strBlobSha256 = sha256Hex(strJsonl);
    const EngineResult resBlob =
        writeObjectChunks(strProjectId, strBlobId, strBlobSha256, strJsonl);
    if (resBlob.m_nStatus != 200) {
        return resBlob;
    }
    // 3/4) 在单个 apply 内合并 Manifest、分配并发布新版本、推进发布头、更新 episode 发布版本、
    // 清空草稿/租约并写幂等记录（§6 第 4 步）
    //
    // - created_at、submission_id 与 Manifest 条目上限由 Leader 放进命令：apply 内不得读时钟、
    // 取随机数或读本机配置（确定性；§3）。
    const std::string strCreatedAt = nowRfc3339();
    const std::string strSubmissionId = randomId();
    Json jsSubmitCommand = parseJsonStrict(cmd::encodeSubmitAnnotationEpisode(
        strProjectId, strPackageId, u64EpisodeIndex, strLeaseDigest, u64DraftRevision,
        u64BaseEpisodePublishedVersion, u64Latest, workspace.m_strRawDigest, strAnnotationPath,
        strLegacyAnnotationPath, strReviewJson, strUserId, strBlobId, strJsonl.size(),
        strBlobSha256, nowRfc3339(), strCreatedAt, strSubmissionId,
        m_config.m_nMaxManifestEntries, strScopedKey, strFingerprint, epochMsNow(), nowMs()), "annotation command");
    const bool bWorkflowEnabled = workflow::enabled(*m_meta);
    if (bWorkflowEnabled || quality.m_bNewMode) {
        if (!workflowActorAllowed(strProjectId, strUserId, jsActor.value("session_digest", ""), "annotation.edit", epochMsNow()))
            return {403, {{"error", {{"code", "forbidden"}, {"message", "提交需要本项目标注权限"}}}}};
    }
    if (quality.m_bNewMode) {
        // 新版模式：冻结项目配置引用与运行身份，走 cv=10 的独立提交命令（§4.2）。
        //
        // - 配置正文不进入命令：apply 只用引用复核激活记录，任务能力要求由冻结版本拼出。
        // - generation/attempt 首提交均为 1；显式复检只增大 generation，执行重试只增大
        //   attempt，两者都另建任务身份。
        jsSubmitCommand["op"] = cmd::kSubmitAnnotationEpisodeV3;
        jsSubmitCommand["cv"] = cmd::kQualitySubmissionCommandVersion;
        jsSubmitCommand["quality_mode"] = quality.m_strMode;
        jsSubmitCommand["quality_config_id"] = quality.m_strConfigId;
        jsSubmitCommand["quality_config_digest"] = quality.m_strConfigDigest;
        jsSubmitCommand["quality_report_schema_version"] = quality.m_strReportSchemaVersion;
        jsSubmitCommand["quality_rules_version"] = quality.m_strRulesVersion;
        jsSubmitCommand["quality_extractor_version"] = quality.m_strExtractorVersion;
        jsSubmitCommand["quality_generation"] = workflow::kQualityFirstGeneration;
        jsSubmitCommand["quality_attempt"] = uint64_t{1};
        jsSubmitCommand["actor_id"] = strUserId;
        jsSubmitCommand["session_digest"] = jsActor.value("session_digest", "");
    } else if (bWorkflowEnabled) {
        // 旧模式保持原命令形状与 cv=7：新版边界不抬高历史提交 op 的最低版本。
        jsSubmitCommand["op"] = "submit_annotation_episode_v2";
        jsSubmitCommand["cv"] = 7;
        jsSubmitCommand["actor_id"] = strUserId;
        jsSubmitCommand["session_digest"] = jsActor.value("session_digest", "");
    }
    if (quality.m_bNewMode) qualityWriteFailpointBeforeCommit("submit");
    const auto optResult = commit(dumpJson(jsSubmitCommand));
    if (!optResult.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "提交未提交，写入未达多数派"}}}}};
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optResult, "submit_annotation 结果");
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "提交未提交，写入未达多数派"}}}}};
    }
    if (!jsApply.value("ok", false)) {
        const std::string strCode = jsApply.value("code", "version_conflict");
        int nStatus = 409;
        if (strCode == "not_found") {
            nStatus = 404;
        } else if (strCode == "invalid_annotation" || strCode == "invalid_manifest") {
            nStatus = 422;
        } else if (strCode == "invalid_review") {
            // - api.md：审核决策非法 / ADJUST 缺 adjust_basis / 提交内容与基准已发布内容相同
            // 都是 422 invalid_review；此前落进默认分支返回 409。
            nStatus = 422;
        } else if (strCode == "manifest_capacity_exceeded") {
            nStatus = 413;
        } else if (strCode == "version_deleted") {
            nStatus = 410;
        }
        Json jsBody = {{"error", {{"code", strCode},
                                  {"message", jsApply.value("message", "提交冲突")}}}};
        // - episode_conflict 返回当前版本摘要但不丢草稿（§5）。
        if (strCode == "episode_conflict") {
            jsBody["current"] = jsApply.value("response", Json::object());
        }
        // - apply 侧给出的结构化数字（current_entries/required_entries/limit）原样上抛。
        if (strCode == "manifest_capacity_exceeded") {
            const Json jsResponse = jsApply.value("response", Json::object());
            for (const auto &itemField : jsResponse.items()) {
                jsBody[itemField.key()] = itemField.value();
            }
        }
        return {nStatus, jsBody};
    }
    // 血缘自动登记（补偿）：正式提交成功后投影 platform_annotation。
    // 非原子（业务已提交），失败只记录，由 backfill/重试兜底。
    {
        try {
            lineage::LineageStore lineageStore(*m_meta);
            lineage::FeatureState lineageFeature;
            if (lineageStore.readFeature(lineageFeature) && lineageFeature.m_bEnabled) {
                Json jsEpisodeEntry;
                std::size_t nStart = 0;
                while (nStart < strJsonl.size()) {
                    const std::size_t nEnd = strJsonl.find('\n', nStart);
                    const std::string strLine = strJsonl.substr(
                        nStart, nEnd == std::string::npos ? std::string::npos : nEnd - nStart);
                    nStart = nEnd == std::string::npos ? strJsonl.size() : nEnd + 1;
                    if (strLine.empty()) {
                        continue;
                    }
                    try {
                        const Json jsLine = parseJsonStrict(strLine, "annotation line");
                        if (jsLine.is_object() &&
                            jsLine.value("episode_index", ~uint64_t{0}) == u64EpisodeIndex) {
                            jsEpisodeEntry = jsLine;
                            break;
                        }
                    } catch (const std::exception &) {
                    }
                }
                if (!jsEpisodeEntry.is_null()) {
                    const Json jsResponse = jsApply.value("response", Json::object());
                    const Json jsAnnotationVersion = {
                        {"package_id", strPackageId},
                        {"version", jsResponse.value("version", uint64_t{0})},
                        {"episode_index", u64EpisodeIndex},
                        {"annotation_digest", strBlobSha256},
                        {"manifest_digest", jsResponse.value("manifest_digest", "")},
                        {"source_ref", {{"package_id", strPackageId}, {"version", u64Latest}}}};
                    lineage::AdapterContext lineageCtx;
                    lineageCtx.m_jsSourceSha256[strAnnotationPath] = strBlobSha256;
                    Json jsFact;
                    std::string strAdapterError;
                    if (lineage::projectPlatformAnnotation(jsAnnotationVersion, jsEpisodeEntry,
                                                          lineageCtx, jsFact, strAdapterError) &&
                        lineage::validateNativeFact(jsFact, strAdapterError)) {
                        (void)lineageIngest(strProjectId, {jsFact});
                    } else {
                        logWarn("engine.lineage_annotation_projection_failed",
                                {{"package_id", strPackageId}, {"error", strAdapterError}});
                    }
                }
            }
        } catch (const std::exception &errorLineage) {
            logWarn("engine.lineage_annotation_projection_error",
                    {{"package_id", strPackageId}, {"error", errorLineage.what()}});
        }
    }
    Metrics::instance().increment("sp_annotation_submitted_total");
    return {201, jsApply.value("response", Json::object())};
}

EngineResult DistributedEngine::annotationReadPreview(const std::string &strProjectId,
                                                      const std::string &strPreviewPackageId,
                                                      int nVersion, uint64_t u64EpisodeIndex,
                                                      const std::string &strCameraKey,
                                                      const std::string &strRangeHeader,
                                                      const std::string &strIfNoneMatch,
                                                      const std::string &strIfRange, bool bHead) {
    // - 媒体接口只接受索引中映射到该预览包 Manifest 的 .mp4 auxiliary 条目（§5），
    // 不接受任意路径参数。
    const auto optPackage = readPackageMetaStrict(*m_meta, strPreviewPackageId);
    if (!optPackage.has_value() || packageFromJson(*optPackage).m_strProjectId != strProjectId) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "预览包不存在"}}}}};
    }
    const auto optVersion = m_meta->getPackageVersion(strPreviewPackageId,
                                                      static_cast<uint64_t>(nVersion));
    if (!optVersion.has_value()) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "版本不存在"}}}}};
    }
    const VersionStore version = versionFromJson(*optVersion);
    if (version.m_strState == "DELETED" || version.m_strState == "PURGED") {
        return {410, {{"error", {{"code", "version_deleted"}, {"message", "版本已删除"}}}}};
    }
    if (version.m_strState != "PUBLISHED" || !version.m_optManifest.has_value()) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "预览版本不存在"}}}}};
    }
    // - 相机键与 episode 必须来自索引映射：从索引中取该 episode 的相机视频路径。
    std::string strTargetPath;
    AnnotationWorkspaceRecord indexRef;
    indexRef.m_strProjectId = strProjectId;
    indexRef.m_strPreviewPackageId = strPreviewPackageId;
    indexRef.m_u64PreviewVersion = static_cast<uint64_t>(nVersion);
    const auto optIndex = loadPreviewIndex(indexRef);
    if (optIndex.has_value() && (*optIndex).contains("episodes")) {
        for (const Json &jsEpisode : (*optIndex)["episodes"]) {
            if (jsEpisode.value("episode_index", 0ULL) != u64EpisodeIndex) {
                continue;
            }
            if (jsEpisode.contains("cameras") && jsEpisode["cameras"].is_object()) {
                for (auto iter = jsEpisode["cameras"].begin(); iter != jsEpisode["cameras"].end();
                     ++iter) {
                    if (iter.key() == strCameraKey && iter->is_string()) {
                        strTargetPath = iter->get<std::string>();
                    }
                }
            }
        }
    }
    if (strTargetPath.empty()) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "相机视频不存在"}}}}};
    }
    // - 定位 Manifest 条目（必须存在、role=auxiliary、.mp4）。
    std::string strBlobId;
    for (const auto &jsEntry : (*version.m_optManifest)["entries"]) {
        if (stringOrEmpty(jsEntry, "path") == strTargetPath) {
            if (stringOrEmpty(jsEntry, "role") != "auxiliary") {
                return {404, {{"error", {{"code", "not_found"}, {"message", "相机视频不存在"}}}}};
            }
            strBlobId = stringOrEmpty(jsEntry, "blob_id");
            break;
        }
    }
    if (strBlobId.empty() || !strTargetPath.ends_with(".mp4")) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "相机视频不存在"}}}}};
    }
    const auto optObject = m_meta->getObject(strBlobId);
    if (!optObject.has_value() || optObject->m_strTenant != strProjectId ||
        optObject->m_eState != ObjectState::kCommitted) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "视频 Blob 不存在"}}}}};
    }
    const ObjectRecord &record = *optObject;
    const std::string strEtag = "\"" + record.m_strSha256 + "\"";
    BlobResponsePlan plan;
    try {
        plan = planBlobResponse(strIfNoneMatch, strRangeHeader, strIfRange, record.m_u64Size,
                                strEtag, bHead);
    } catch (const Error &errorRange) {
        EngineResult resRange;
        resRange.m_nStatus = errorRange.m_nStatus;
        resRange.m_jsBody = {{"error", {{"code", errorRange.m_strCode},
                                        {"message", errorRange.what()}}}};
        if (errorRange.m_optHeader.has_value()) {
            resRange.m_vHeaders.push_back(*errorRange.m_optHeader);
        }
        return resRange;
    }
    if (plan.m_eResult == ConditionalResult::kNotModified) {
        EngineResult resNotModified;
        resNotModified.m_nStatus = 304;
        resNotModified.m_jsBody = Json();
        resNotModified.m_vHeaders.emplace_back("ETag", strEtag);
        return resNotModified;
    }
    uint64_t u64Offset = plan.m_u64Offset;
    uint64_t u64Length = plan.m_u64Length;
    const int nStatus = plan.m_eResult == ConditionalResult::kPartial ? 206 : 200;
    EngineResult resOut;
    resOut.m_nStatus = nStatus;
    resOut.m_jsBody = Json();
    resOut.m_vHeaders.emplace_back("Content-Type", "video/mp4");
    resOut.m_vHeaders.emplace_back("Accept-Ranges", "bytes");
    resOut.m_vHeaders.emplace_back("ETag", strEtag);
    resOut.m_vHeaders.emplace_back("Cache-Control", "private, max-age=31536000, immutable");
    resOut.m_vHeaders.emplace_back("X-Content-SHA256", record.m_strSha256);
    if (nStatus == 206) {
        resOut.m_vHeaders.emplace_back(
            "Content-Range",
            "bytes " + std::to_string(u64Offset) + "-" +
                std::to_string(u64Offset + u64Length - 1) + "/" +
                std::to_string(record.m_u64Size));
    }
    // - HEAD 只需真实长度；GET 分块流式读取（峰值内存是接入层单块大小，与区间无关，
    // 因此不再需要旧的"整段读入内存 + 硬上限截断"）。
    resOut.m_optChunkedLength = u64Length;
    if (bHead) {
        resOut.m_bHeadOnly = true;
        return resOut;
    }
    if (u64Length > 0) {
        const ObjectRecord recordRef = record;
        const uint64_t u64Base = u64Offset;
        auto spCache = std::make_shared<ObjectReadCache>();
        resOut.m_spChunked = std::make_shared<ObjectRangeBody>(
            [this, recordRef, u64Base, spCache](uint64_t u64Rel, uint64_t u64Size,
                                       std::string &strOutData) -> bool {
                return readObjectCached(recordRef, u64Base + u64Rel, u64Size, *spCache,
                                        strOutData);
            });
    }
    return resOut;
}
}  // namespace engine
}  // namespace sp
