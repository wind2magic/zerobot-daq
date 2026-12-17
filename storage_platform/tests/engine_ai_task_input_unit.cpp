/**
 * @file engine_ai_task_input_unit.cpp
 * @brief AI 任务固定输入/预览证据的窄单测（真实临时 RocksDB MetaState，无引擎/网络）。
 *
 * 覆盖：预览索引纯解析的源包/版本/raw 指纹/集成员/时长（无 fps 回退）、入口证据与
 * 预览版本 Manifest/索引对象摘要的 MetaState 复核、工作区/预览/源包的 stale、
 * 标注基准与 QC 流转的既有校验、跨项目拒绝、transient 状态文本与输入摘要确定性。
 */

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#include <unistd.h>

#include "common/annotation.h"
#include "common/config.h"
#include "common/crypto.h"
#include "common/jsonutil.h"
#include "engine/ai_task_input.h"
#include "engine/annotationrec.h"
#include "engine/engine_internal.h"
#include "engine/keycodec.h"
#include "engine/metastate.h"
#include "engine/workflow.h"

namespace {

using namespace sp;
using namespace sp::engine;
using sp::engine::ai::AiPreviewIndexEvidence;
using sp::engine::ai::AiPreviewIndexParseRequest;
using sp::engine::ai::AiPreviewIndexParseResult;
using sp::engine::ai::AiTaskInput;
using sp::engine::ai::AiTaskInputRequest;
using sp::engine::ai::AiTaskInputResult;
using sp::engine::ai::AiTaskInputStatus;
using sp::engine::ai::AiTaskKind;

int g_nChecks = 0;
int g_nFailures = 0;

void check(bool bOk, const std::string &strWhat) {
    ++g_nChecks;
    if (!bOk) {
        ++g_nFailures;
        std::cerr << "FAIL: " << strWhat << "\n";
    }
}

std::string hexText(char cChar, std::size_t nLength) {
    return std::string(nLength, cChar);
}

std::string idOf(char cChar) {
    const unsigned int nValue = static_cast<unsigned char>(cChar);
    const std::string strPair{
        "0123456789abcdef"[(nValue >> 4) & 0xFu],
        "0123456789abcdef"[nValue & 0xFu]};
    std::string strOut;
    while (strOut.size() < 32) strOut += strPair;
    strOut.resize(32);
    return strOut;
}

std::string digestOf(char cChar) { return hexText(cChar, 64); }

Config makeMetaConfig(const std::filesystem::path &pathRoot) {
    Config config;
    config.m_pathRoot = pathRoot;
    return config;
}

Json manifestWithEntries(const std::vector<Json> &vEntries) {
    Json jsEntries = Json::array();
    for (const Json &jsEntry : vEntries) jsEntries.push_back(jsEntry);
    return Json{{"metadata", Json::object()}, {"entries", jsEntries}};
}

std::string manifestDigestOf(const Json &jsManifest) {
    return sha256Hex(canonicalJson(jsManifest));
}

void seedPackage(MetaState &meta, const std::string &strProjectId,
                 const std::string &strPackageId, uint64_t u64LatestVersion) {
    PackageStore package;
    package.m_strPackageId = strPackageId;
    package.m_strProjectId = strProjectId;
    package.m_u64NextVersion = u64LatestVersion + 1;
    package.m_u64LatestVersion = u64LatestVersion;
    package.m_strCreatedAt = "2026-01-01T00:00:00Z";
    meta.putPackageMeta(strPackageId, packageToJson(package));
}

void seedVersion(MetaState &meta, const std::string &strPackageId, uint64_t u64Version,
                 const std::string &strState, const Json &jsManifest,
                 const std::string &strSourcePackage, uint64_t u64SourceVersion,
                 uint64_t u64LatestVersion) {
    VersionStore version;
    version.m_strPackageId = strPackageId;
    version.m_u64Version = u64Version;
    version.m_u64ExpectedParent = u64Version > 1 ? u64Version - 1 : 0;
    version.m_strState = strState;
    version.m_strNote = "unit";
    version.m_optManifest = jsManifest;
    version.m_strManifestDigest = manifestDigestOf(jsManifest);
    version.m_optSource = Json{{"package_id", strSourcePackage}, {"version", u64SourceVersion}};
    version.m_strCreatedAt = "2026-01-01T00:00:00Z";
    if (strState == "PUBLISHED") version.m_strPublishedAt = "2026-01-01T00:00:01Z";
    meta.putPackageVersion(strPackageId, u64Version,
                           dumpJson(versionToJson(version, u64LatestVersion)));
}

void seedObject(MetaState &meta, const std::string &strProjectId,
                const std::string &strBlobId, const std::string &strSha256) {
    ObjectRecord object;
    object.m_strObjectId = strBlobId;
    object.m_strTenant = strProjectId;
    object.m_u64Size = 12;
    object.m_u32ChunkCount = 1;
    object.m_u64Version = 1;
    object.m_eState = ObjectState::kCommitted;
    object.i64CreatedAtMs = 1;
    object.m_strSha256 = strSha256;
    ChunkRef chunkRef;
    chunkRef.m_u32Index = 0;
    chunkRef.m_strChunkId = strBlobId;
    chunkRef.m_u64Length = 12;
    object.m_vChunks.push_back(chunkRef);
    check(meta.putObject(object), "seed object: " + strBlobId);
}

void seedWorkspace(MetaState &meta, const std::string &strProjectId,
                   const std::string &strPackageId, uint64_t u64SourceVersion,
                   const std::string &strRawDigest, const std::string &strPreviewPackageId,
                   uint64_t u64PreviewVersion, const std::string &strIndexBlobId,
                   const std::string &strPrepState = "READY") {
    AnnotationWorkspaceRecord workspace;
    workspace.m_strProjectId = strProjectId;
    workspace.m_strPackageId = strPackageId;
    workspace.m_u64SourceVersion = u64SourceVersion;
    workspace.m_strRawDigest = strRawDigest;
    workspace.m_strPrepState = strPrepState;
    workspace.m_strPreviewPackageId = strPreviewPackageId;
    workspace.m_u64PreviewVersion = u64PreviewVersion;
    workspace.m_strIndexBlobId = strIndexBlobId;
    workspace.m_nProgress = strPrepState == "READY" ? 100 : 20;
    workspace.i64UpdatedAtMs = 1;
    meta.putGeneric(MetaState::cfMeta(), keyAnnotationWorkspace(strProjectId, strPackageId),
                    encodeAnnotationWorkspace(workspace));
}

void seedLabels(MetaState &meta, const std::string &strProjectId, uint64_t u64Revision) {
    AnnotationLabelSetRecord labels;
    labels.m_strProjectId = strProjectId;
    labels.m_u64Revision = u64Revision;
    labels.m_vLabels.push_back(AnnotationLabel{"pick", "抓取", "#112233", true});
    meta.putGeneric(MetaState::cfMeta(), keyAnnotationLabels(strProjectId),
                    encodeAnnotationLabels(labels));
}

void seedEpisode(MetaState &meta, const std::string &strProjectId,
                 const std::string &strPackageId, uint64_t u64Episode,
                 uint64_t u64PublishedVersion) {
    AnnotationEpisodeRecord episode;
    episode.m_strProjectId = strProjectId;
    episode.m_strPackageId = strPackageId;
    episode.m_u64EpisodeIndex = u64Episode;
    episode.m_u64PublishedVersion = u64PublishedVersion;
    episode.m_u64DraftRevision = u64PublishedVersion;
    meta.putGeneric(MetaState::cfMeta(), keyAnnotationEpisode(strProjectId, strPackageId,
                                                               u64Episode),
                    encodeAnnotationEpisode(episode));
}

Json submissionFlow(const std::string &strProjectId, const std::string &strPackageId,
                    uint64_t u64Episode, const std::string &strState,
                    uint64_t u64AnnotationVersion, const std::string &strSubmissionId,
                    const std::string &strAnnotationDigest, uint64_t u64Round,
                    const std::string &strAnnotationPath) {
    return Json{{"project_id", strProjectId},
                {"package_id", strPackageId},
                {"episode_index", u64Episode},
                {"state", strState},
                {"round", u64Round},
                {"revision", u64Round + 1},
                {"submission_id", strSubmissionId},
                {"annotation_version", u64AnnotationVersion},
                {"annotation_digest", strAnnotationDigest},
                {"annotation_path", strAnnotationPath},
                {"created_at", "2026-01-01T00:00:00Z"}};
}

Json qcRefFor(const std::string &strQcPackageId, uint64_t u64QcVersion,
              const std::string &strSourcePackageId, uint64_t u64SourceVersion,
              const std::string &strAnnotationDigest, const std::string &strReportSha,
              const std::string &strReportBlobId, const std::string &strRulesVersion) {
    return Json{{"package_id", strQcPackageId},
                {"version", u64QcVersion},
                {"source_package_id", strSourcePackageId},
                {"source_version", u64SourceVersion},
                {"annotation_digest", strAnnotationDigest},
                {"report_sha256", strReportSha},
                {"report_blob_id", strReportBlobId},
                {"versions", Json{{"qc_rule_version", strRulesVersion}}}};
}

void seedFlow(MetaState &meta, const std::string &strProjectId,
              const std::string &strPackageId, uint64_t u64Episode, const Json &jsFlow) {
    meta.putGeneric(MetaState::cfMeta(),
                    workflow::key(strProjectId, strPackageId, u64Episode), dumpJson(jsFlow));
}

struct Fixture {
    std::string m_strProject = "project-a";
    std::string m_strPackage = "pkg-source";
    std::string m_strPreviewPackage = "pkg-preview";
    std::string m_strQcPackage = "pkg-qc";
    uint64_t m_u64Episode = 7;
    uint64_t m_u64WorkspaceSourceVersion = 1;
    uint64_t m_u64PreviewVersion = 5;
    std::string m_strPreviewIndexBlobId = idOf('e');
    std::string m_strAnnotationPath = "annotations/episode_000007.jsonl";
    std::string m_strSubmissionId = idOf('a');
    std::string m_strAnnotationDigest = digestOf('b');
    std::string m_strReportSha = digestOf('c');
    std::string m_strReportBlobId = idOf('f');

    Json annotationManifest() const {
        return manifestWithEntries(
            {Json{{"path", "data/chunk-000/file-000.parquet"}, {"role", "raw"},
                  {"blob_id", idOf('1')}},
             Json{{"path", m_strAnnotationPath}, {"role", kAnnotationRole},
                  {"blob_id", idOf('2')}}});
    }

    std::string rawDigest() const {
        return rawMappingDigest(annotationManifest()["entries"]);
    }

    Json previewManifest() const {
        return manifestWithEntries(
            {Json{{"path", "previews/index.json"}, {"role", "auxiliary"},
                  {"blob_id", m_strPreviewIndexBlobId}}});
    }

    std::string previewManifestDigest() const {
        return manifestDigestOf(previewManifest());
    }

    Json previewIndexJson(uint64_t u64DurationUs, uint64_t u64Episode = 7) const {
        return Json{{"schema_version", 1},
                    {"source",
                     {{"package_id", m_strPackage},
                      {"version", m_u64WorkspaceSourceVersion},
                      {"raw_digest", rawDigest()}}},
                    {"episodes",
                     Json::array({Json{{"episode_index", u64Episode},
                                       {"frame_count", 1},
                                       {"duration_us", u64DurationUs},
                                       {"camera_durations_us", Json::object()},
                                       {"cameras", Json::object()}}})}};
    }

    std::string previewIndexBytes(uint64_t u64DurationUs) const {
        return dumpJson(previewIndexJson(u64DurationUs));
    }

    std::string previewIndexSha(uint64_t u64DurationUs) const {
        return sha256Hex(previewIndexBytes(u64DurationUs));
    }

    void seedPreview(MetaState &meta, uint64_t u64SourceVersion, uint64_t u64DurationUs) const {
        seedPackage(meta, m_strProject, m_strPreviewPackage, m_u64PreviewVersion);
        seedVersion(meta, m_strPreviewPackage, m_u64PreviewVersion, "PUBLISHED",
                    previewManifest(), m_strPreviewPackage,
                    m_u64PreviewVersion - 1, m_u64PreviewVersion);
        seedObject(meta, m_strProject, m_strPreviewIndexBlobId,
                   previewIndexSha(u64DurationUs));
        (void)u64SourceVersion;
    }

    void seedBase(MetaState &meta, uint64_t u64Version, uint64_t u64Latest,
                  uint64_t u64DurationUs = 9000000) const {
        seedPackage(meta, m_strProject, m_strPackage, u64Latest);
        seedVersion(meta, m_strPackage, u64Version, "PUBLISHED", annotationManifest(),
                    m_strPackage, u64Version - 1, u64Latest);
        seedObject(meta, m_strProject, idOf('2'), m_strAnnotationDigest);
        seedPreview(meta, u64Version, u64DurationUs);
        seedWorkspace(meta, m_strProject, m_strPackage, m_u64WorkspaceSourceVersion,
                      rawDigest(), m_strPreviewPackage, m_u64PreviewVersion,
                      m_strPreviewIndexBlobId);
        seedEpisode(meta, m_strProject, m_strPackage, m_u64Episode, u64Version);
    }

    std::string m_strCameraKey = "front";
    std::string m_strCameraPath = "previews/episodes/000007/front.mp4";
    std::string m_strCameraBlobId = idOf('8');
    std::string m_strCameraSha = digestOf('9');

    Json previewManifestCamera() const {
        return manifestWithEntries(
            {Json{{"path", "previews/index.json"}, {"role", "auxiliary"},
                  {"blob_id", m_strPreviewIndexBlobId}},
             Json{{"path", m_strCameraPath}, {"role", "auxiliary"},
                  {"blob_id", m_strCameraBlobId}}});
    }

    Json previewIndexJsonCamera(uint64_t u64DurationUs, uint64_t u64SourceVersion) const {
        Json jsCameras = Json::object();
        jsCameras[m_strCameraKey] = m_strCameraPath;
        Json jsDurations = Json::object();
        jsDurations[m_strCameraKey] = u64DurationUs;
        Json jsEpisode = Json{{"episode_index", m_u64Episode},
                              {"frame_count", 1},
                              {"duration_us", u64DurationUs},
                              {"camera_durations_us", std::move(jsDurations)},
                              {"cameras", std::move(jsCameras)}};
        return Json{{"schema_version", 1},
                    {"source",
                     {{"package_id", m_strPackage},
                      {"version", u64SourceVersion},
                      {"raw_digest", rawDigest()}}},
                    {"episodes", Json::array({std::move(jsEpisode)})}};
    }

    std::string previewIndexBytesCamera(uint64_t u64DurationUs) const {
        return dumpJson(previewIndexJsonCamera(u64DurationUs, m_u64WorkspaceSourceVersion));
    }

    std::string previewIndexShaCamera(uint64_t u64DurationUs) const {
        return sha256Hex(previewIndexBytesCamera(u64DurationUs));
    }

    // 预览基版（workspace source version=1）与较新的标注源版本分开；相机 Blob 一并冻结。
    void seedDescriptorBase(MetaState &meta, uint64_t u64AnnotationVersion,
                            uint64_t u64LatestVersion, uint64_t u64DurationUs,
                            bool bSeedCameraObject = true) const {
        seedPackage(meta, m_strProject, m_strPackage, u64LatestVersion);
        seedVersion(meta, m_strPackage, u64AnnotationVersion, "PUBLISHED",
                    annotationManifest(), m_strPackage, u64AnnotationVersion - 1,
                    u64LatestVersion);
        seedObject(meta, m_strProject, idOf('2'), m_strAnnotationDigest);
        seedPackage(meta, m_strProject, m_strPreviewPackage, m_u64PreviewVersion);
        seedVersion(meta, m_strPreviewPackage, m_u64PreviewVersion, "PUBLISHED",
                    previewManifestCamera(), m_strPreviewPackage,
                    m_u64PreviewVersion - 1, m_u64PreviewVersion);
        seedObject(meta, m_strProject, m_strPreviewIndexBlobId,
                   previewIndexShaCamera(u64DurationUs));
        if (bSeedCameraObject) {
            seedObject(meta, m_strProject, m_strCameraBlobId, m_strCameraSha);
        }
        seedWorkspace(meta, m_strProject, m_strPackage, m_u64WorkspaceSourceVersion,
                      rawDigest(), m_strPreviewPackage, m_u64PreviewVersion,
                      m_strPreviewIndexBlobId);
        seedEpisode(meta, m_strProject, m_strPackage, m_u64Episode, u64AnnotationVersion);
    }

    AiPreviewIndexEvidence evidenceCamera(uint64_t u64DurationUs) const {
        AiPreviewIndexEvidence evidence;
        evidence.m_strPreviewPackageId = m_strPreviewPackage;
        evidence.m_u64PreviewVersion = m_u64PreviewVersion;
        evidence.m_strPreviewManifestDigest = manifestDigestOf(previewManifestCamera());
        evidence.m_strIndexBlobId = m_strPreviewIndexBlobId;
        evidence.m_strIndexSha256 = previewIndexShaCamera(u64DurationUs);
        evidence.m_u64EpisodeIndex = m_u64Episode;
        evidence.m_u64EpisodeDurationUs = u64DurationUs;
        return evidence;
    }

    AiTaskInputRequest annotationRequest(uint64_t u64Version) const {
        AiTaskInputRequest request;
        request.m_strProjectId = m_strProject;
        request.m_strPackageId = m_strPackage;
        request.m_u64SourceVersion = u64Version;
        request.m_strSourceManifestDigest = manifestDigestOf(annotationManifest());
        request.m_u64EpisodeIndex = m_u64Episode;
        request.m_eKind = AiTaskKind::kAnnotationCandidate;
        return request;
    }

    AiPreviewIndexEvidence evidence(uint64_t u64DurationUs,
                                    uint64_t u64Episode = 7) const {
        AiPreviewIndexEvidence evidence;
        evidence.m_strPreviewPackageId = m_strPreviewPackage;
        evidence.m_u64PreviewVersion = m_u64PreviewVersion;
        evidence.m_strPreviewManifestDigest = previewManifestDigest();
        evidence.m_strIndexBlobId = m_strPreviewIndexBlobId;
        evidence.m_strIndexSha256 = previewIndexSha(u64DurationUs);
        evidence.m_u64EpisodeIndex = u64Episode;
        evidence.m_u64EpisodeDurationUs = u64DurationUs;
        return evidence;
    }
};

std::filesystem::path makeRoot(const std::string &strName) {
    return std::filesystem::path("/tmp/opencode") /
           ("sp-ai-task-input-" + strName + "-" +
            std::to_string(static_cast<long long>(::getpid())));
}

void testPreviewIndexParser() {
    Fixture fixture;
    AiPreviewIndexParseRequest request;
    request.m_strProjectId = fixture.m_strProject;
    request.m_strPackageId = fixture.m_strPackage;
    request.m_u64PreviewSourceVersion = fixture.m_u64WorkspaceSourceVersion;
    request.m_strWorkspaceRawDigest = fixture.rawDigest();
    request.m_u64EpisodeIndex = fixture.m_u64Episode;

    const AiPreviewIndexParseResult ok = ai::parseAiPreviewIndexForEpisode(
        fixture.previewIndexBytes(123456), request);
    check(ok.m_eStatus == AiTaskInputStatus::kOk &&
              ok.m_u64EpisodeDurationUs == 123456,
          "预览索引：真实形状取 duration_us（不依赖 frame_count/fps）");

    Json jsWrongSource = fixture.previewIndexJson(123456);
    jsWrongSource["source"]["package_id"] = "other-package";
    check(ai::parseAiPreviewIndexForEpisode(dumpJson(jsWrongSource), request).m_eStatus ==
              AiTaskInputStatus::kStale,
          "预览索引：源包不符 stale");

    Json jsWrongVersion = fixture.previewIndexJson(123456);
    jsWrongVersion["source"]["version"] = 2;
    check(ai::parseAiPreviewIndexForEpisode(dumpJson(jsWrongVersion), request).m_eStatus ==
              AiTaskInputStatus::kStale,
          "预览索引：源版本不符 stale");

    Json jsWrongRaw = fixture.previewIndexJson(123456);
    jsWrongRaw["source"]["raw_digest"] = digestOf('9');
    check(ai::parseAiPreviewIndexForEpisode(dumpJson(jsWrongRaw), request).m_eStatus ==
              AiTaskInputStatus::kStale,
          "预览索引：raw 指纹不符 stale");

    Json jsMissingRaw = fixture.previewIndexJson(123456);
    jsMissingRaw["source"].erase("raw_digest");
    check(ai::parseAiPreviewIndexForEpisode(dumpJson(jsMissingRaw), request).m_eStatus ==
              AiTaskInputStatus::kStale,
          "预览索引：缺 raw 指纹不回退 stale");

    check(ai::parseAiPreviewIndexForEpisode(
              fixture.previewIndexBytes(123456),
              AiPreviewIndexParseRequest{fixture.m_strProject, fixture.m_strPackage,
                                         fixture.m_u64WorkspaceSourceVersion,
                                         fixture.rawDigest(), 8})
                  .m_eStatus == AiTaskInputStatus::kStale,
          "预览索引：目标集不存在 stale");

    Json jsDuplicate = fixture.previewIndexJson(123456);
    jsDuplicate["episodes"].push_back(fixture.previewIndexJson(123456)["episodes"][0]);
    check(ai::parseAiPreviewIndexForEpisode(dumpJson(jsDuplicate), request).m_eStatus ==
              AiTaskInputStatus::kStale,
          "预览索引：目标集重复 stale");

    for (const Json &jsBadDuration : {Json(0), Json(-1), Json(1.5), Json("100")}) {
        Json jsBad = fixture.previewIndexJson(123456);
        jsBad["episodes"][0]["duration_us"] = jsBadDuration;
        check(ai::parseAiPreviewIndexForEpisode(dumpJson(jsBad), request).m_eStatus ==
                  AiTaskInputStatus::kStale,
              "预览索引：非法 duration 拒绝");
    }

    Json jsSchema = fixture.previewIndexJson(123456);
    jsSchema["schema_version"] = 2;
    check(ai::parseAiPreviewIndexForEpisode(dumpJson(jsSchema), request).m_eStatus ==
              AiTaskInputStatus::kStale,
          "预览索引：不支持的 schema stale");

    check(ai::parseAiPreviewIndexForEpisode("{not json", request).m_eStatus ==
              AiTaskInputStatus::kUnavailable,
          "预览索引：坏 JSON unavailable");
}

void testAnnotationWithoutBase() {
    const auto pathRoot = makeRoot("annotation-none");
    std::error_code ecRemove;
    std::filesystem::remove_all(pathRoot, ecRemove);
    {
        MetaState meta(makeMetaConfig(pathRoot), "unit-input-1");
        meta.open();
        Fixture fixture;
        fixture.seedBase(meta, 3, 3);
        seedLabels(meta, fixture.m_strProject, 5);
        AnnotationEpisodeRecord noBaseEpisode;
        noBaseEpisode.m_strProjectId = fixture.m_strProject;
        noBaseEpisode.m_strPackageId = fixture.m_strPackage;
        noBaseEpisode.m_u64EpisodeIndex = fixture.m_u64Episode;
        meta.putGeneric(MetaState::cfMeta(),
                        keyAnnotationEpisode(fixture.m_strProject, fixture.m_strPackage,
                                             fixture.m_u64Episode),
                        encodeAnnotationEpisode(noBaseEpisode));

        const AiTaskInputResult result = ai::readAiTaskInputWithPreviewEvidence(
            meta, fixture.annotationRequest(3), fixture.evidence(9000000));
        check(result.m_eStatus == AiTaskInputStatus::kOk,
              "无正式基准：读取成功（" + result.m_strCode + "）");
        check(result.m_input.m_u64LabelRevision == 5, "无正式基准：冻结当前标签 revision");
        check(!result.m_input.m_optBaseSubmissionId.has_value() &&
                  !result.m_input.m_optBaseAnnotationDigest.has_value(),
              "无正式基准：两个基准字段同时为 null");
        check(result.m_input.m_u64EpisodeDurationUs == 9000000,
              "无正式基准：冻结预览证据时长");
        check(result.m_input.m_strPreviewManifestDigest == fixture.previewManifestDigest() &&
                  result.m_input.m_strPreviewIndexBlobId == fixture.m_strPreviewIndexBlobId &&
                  result.m_input.m_strPreviewIndexSha256 == fixture.previewIndexSha(9000000),
              "无正式基准：冻结预览 Manifest/索引证据");
        check(result.m_input.m_strInputDigest.size() == 64,
              "无正式基准：输入摘要为 64 位十六进制");
        meta.close();
    }
    std::filesystem::remove_all(pathRoot, ecRemove);
}

void testAnnotationWithBase() {
    const auto pathRoot = makeRoot("annotation-base");
    std::error_code ecRemove;
    std::filesystem::remove_all(pathRoot, ecRemove);
    {
        MetaState meta(makeMetaConfig(pathRoot), "unit-input-2");
        meta.open();
        Fixture fixture;
        fixture.seedBase(meta, 3, 3);
        seedLabels(meta, fixture.m_strProject, 2);
        seedFlow(meta, fixture.m_strProject, fixture.m_strPackage, fixture.m_u64Episode,
                 submissionFlow(fixture.m_strProject, fixture.m_strPackage, fixture.m_u64Episode,
                                "AWAITING_REVIEW", 3, fixture.m_strSubmissionId,
                                fixture.m_strAnnotationDigest, 1, fixture.m_strAnnotationPath));

        const AiTaskInputResult result = ai::readAiTaskInputWithPreviewEvidence(
            meta, fixture.annotationRequest(3), fixture.evidence(9000000));
        check(result.m_eStatus == AiTaskInputStatus::kOk,
              "有正式基准：读取成功（" + result.m_strCode + "）");
        check(result.m_input.m_optBaseSubmissionId == fixture.m_strSubmissionId,
              "有正式基准：冻结 submission_id");
        check(result.m_input.m_optBaseAnnotationDigest == fixture.m_strAnnotationDigest,
              "有正式基准：冻结真实 annotation_digest");
        check(result.m_input.m_u64LabelRevision == 2, "有正式基准：冻结当前标签 revision");
        meta.close();
    }
    std::filesystem::remove_all(pathRoot, ecRemove);
}

void testAnnotationRejections() {
    const auto pathRoot = makeRoot("annotation-reject");
    std::error_code ecRemove;
    std::filesystem::remove_all(pathRoot, ecRemove);
    {
        MetaState meta(makeMetaConfig(pathRoot), "unit-input-3");
        meta.open();
        Fixture fixture;
        fixture.seedBase(meta, 3, 3);
        seedLabels(meta, fixture.m_strProject, 5);

        AiTaskInputRequest wrongDigest = fixture.annotationRequest(3);
        wrongDigest.m_strSourceManifestDigest = digestOf('9');
        check(ai::readAiTaskInputWithPreviewEvidence(meta, wrongDigest,
                                                     fixture.evidence(9000000))
                      .m_eStatus == AiTaskInputStatus::kStale,
              "错误 Manifest 摘要：stale");

        AiTaskInputRequest wrongVersion = fixture.annotationRequest(2);
        check(ai::readAiTaskInputWithPreviewEvidence(meta, wrongVersion,
                                                     fixture.evidence(9000000))
                      .m_eStatus == AiTaskInputStatus::kNotFound,
              "错误版本：not_found");

        AiTaskInputRequest crossProject = fixture.annotationRequest(3);
        crossProject.m_strProjectId = "project-b";
        check(ai::readAiTaskInputWithPreviewEvidence(meta, crossProject,
                                                     fixture.evidence(9000000))
                      .m_eStatus == AiTaskInputStatus::kUnauthorized,
              "跨项目包：unauthorized");

        AiPreviewIndexEvidence noSha = fixture.evidence(9000000);
        noSha.m_strIndexSha256.clear();
        check(ai::readAiTaskInputWithPreviewEvidence(meta, fixture.annotationRequest(3), noSha)
                      .m_eStatus == AiTaskInputStatus::kInvalidRequest,
              "缺索引摘要证据：invalid_request");

        AiPreviewIndexEvidence wrongEpisode = fixture.evidence(9000000, 8);
        check(ai::readAiTaskInputWithPreviewEvidence(meta, fixture.annotationRequest(3),
                                                     wrongEpisode)
                      .m_eStatus == AiTaskInputStatus::kInvalidRequest,
              "证据集号不符：invalid_request");

        AiPreviewIndexEvidence changedManifest = fixture.evidence(9000000);
        changedManifest.m_strPreviewManifestDigest = digestOf('9');
        check(ai::readAiTaskInputWithPreviewEvidence(meta, fixture.annotationRequest(3),
                                                     changedManifest)
                      .m_eStatus == AiTaskInputStatus::kStale,
              "预览 Manifest 已变：stale");

        AiPreviewIndexEvidence changedSha = fixture.evidence(9000000);
        changedSha.m_strIndexSha256 = digestOf('9');
        check(ai::readAiTaskInputWithPreviewEvidence(meta, fixture.annotationRequest(3),
                                                     changedSha)
                      .m_eStatus == AiTaskInputStatus::kStale,
              "预览索引对象摘要已变：stale");

        AiPreviewIndexEvidence changedPreview = fixture.evidence(9000000);
        changedPreview.m_u64PreviewVersion = 6;
        check(ai::readAiTaskInputWithPreviewEvidence(meta, fixture.annotationRequest(3),
                                                     changedPreview)
                      .m_eStatus == AiTaskInputStatus::kStale,
              "工作区预览版本已变：stale");

        seedWorkspace(meta, fixture.m_strProject, fixture.m_strPackage, 1, fixture.rawDigest(),
                      fixture.m_strPreviewPackage, fixture.m_u64PreviewVersion,
                      fixture.m_strPreviewIndexBlobId, "RUNNING");
        const AiTaskInputResult notReady = ai::readAiTaskInputWithPreviewEvidence(
            meta, fixture.annotationRequest(3), fixture.evidence(9000000));
        check(notReady.m_eStatus == AiTaskInputStatus::kStale &&
                  notReady.m_strCode == "workspace_not_ready",
              "工作区未 READY：stale");

        seedWorkspace(meta, fixture.m_strProject, fixture.m_strPackage, 1, fixture.rawDigest(),
                      fixture.m_strPreviewPackage, fixture.m_u64PreviewVersion,
                      fixture.m_strPreviewIndexBlobId);
        seedObject(meta, fixture.m_strProject, idOf('2'), digestOf('8'));
        seedFlow(meta, fixture.m_strProject, fixture.m_strPackage, fixture.m_u64Episode,
                 submissionFlow(fixture.m_strProject, fixture.m_strPackage, fixture.m_u64Episode,
                                "AWAITING_REVIEW", 3, fixture.m_strSubmissionId,
                                fixture.m_strAnnotationDigest, 1, fixture.m_strAnnotationPath));
        const AiTaskInputResult staleBase = ai::readAiTaskInputWithPreviewEvidence(
            meta, fixture.annotationRequest(3), fixture.evidence(9000000));
        check(staleBase.m_eStatus == AiTaskInputStatus::kStale &&
                  staleBase.m_strCode == "annotation_digest_stale",
              "正式基准 Blob 摘要不一致：stale");

        meta.close();
    }
    std::filesystem::remove_all(pathRoot, ecRemove);
}

void testQcPositive() {
    const auto pathRoot = makeRoot("qc-positive");
    std::error_code ecRemove;
    std::filesystem::remove_all(pathRoot, ecRemove);
    {
        MetaState meta(makeMetaConfig(pathRoot), "unit-input-4");
        meta.open();
        Fixture fixture;
        fixture.seedBase(meta, 4, 4);
        seedObject(meta, fixture.m_strProject, fixture.m_strReportBlobId,
                   fixture.m_strReportSha);
        seedPackage(meta, fixture.m_strProject, fixture.m_strQcPackage, 6);
        const Json jsQcManifest = manifestWithEntries(
            {Json{{"path", "qc/episodes/000007.json"}, {"role", "report"},
                  {"blob_id", fixture.m_strReportBlobId}}});
        seedVersion(meta, fixture.m_strQcPackage, 6, "PUBLISHED", jsQcManifest,
                    fixture.m_strPackage, 4, 6);
        const std::string strQcManifestDigest = manifestDigestOf(jsQcManifest);

        for (const char *szState : {"AWAITING_REVIEW", "NEEDS_CONFIRMATION"}) {
            Json jsFlow = submissionFlow(
                fixture.m_strProject, fixture.m_strPackage, fixture.m_u64Episode, szState,
                4, fixture.m_strSubmissionId, fixture.m_strAnnotationDigest, 2,
                fixture.m_strAnnotationPath);
            jsFlow["qc_ref"] = qcRefFor(fixture.m_strQcPackage, 6, fixture.m_strPackage, 4,
                                        fixture.m_strAnnotationDigest, fixture.m_strReportSha,
                                        fixture.m_strReportBlobId, "rules-v1");
            seedFlow(meta, fixture.m_strProject, fixture.m_strPackage, fixture.m_u64Episode,
                     jsFlow);

            AiTaskInputRequest request = fixture.annotationRequest(4);
            request.m_eKind = AiTaskKind::kQcAdvisory;
            const AiTaskInputResult result = ai::readAiTaskInputWithPreviewEvidence(
                meta, request, fixture.evidence(9000000));
            check(result.m_eStatus == AiTaskInputStatus::kOk,
                  std::string("QC 状态 ") + szState + "：读取成功（" + result.m_strCode + "）");
            check(result.m_input.m_strSubmissionId == fixture.m_strSubmissionId,
                  std::string("QC 状态 ") + szState + "：冻结 submission_id");
            check(result.m_input.m_strAnnotationDigest == fixture.m_strAnnotationDigest,
                  std::string("QC 状态 ") + szState + "：冻结标注摘要");
            check(result.m_input.m_u64Round == 2,
                  std::string("QC 状态 ") + szState + "：冻结当前 round");
            check(result.m_input.m_qcRef.m_strPackageId == fixture.m_strQcPackage &&
                      result.m_input.m_qcRef.m_u64Version == 6 &&
                      result.m_input.m_qcRef.m_strManifestDigest == strQcManifestDigest &&
                      result.m_input.m_qcRef.m_strAnnotationDigest ==
                          fixture.m_strAnnotationDigest &&
                      result.m_input.m_qcRef.m_strRulesVersion == "rules-v1",
                  std::string("QC 状态 ") + szState + "：冻结 qc_ref 包/版本/Manifest/摘要/规则");
            check(result.m_input.m_strQcReportSha256 == fixture.m_strReportSha,
                  std::string("QC 状态 ") + szState + "：冻结报告摘要");
        }
        meta.close();
    }
    std::filesystem::remove_all(pathRoot, ecRemove);
}

void testQcRejections() {
    const auto pathRoot = makeRoot("qc-reject");
    std::error_code ecRemove;
    std::filesystem::remove_all(pathRoot, ecRemove);
    {
        MetaState meta(makeMetaConfig(pathRoot), "unit-input-5");
        meta.open();
        Fixture fixture;
        fixture.seedBase(meta, 4, 4);
        seedVersion(meta, fixture.m_strPackage, 3, "PUBLISHED", fixture.annotationManifest(),
                    fixture.m_strPackage, 2, 4);
        seedObject(meta, fixture.m_strProject, fixture.m_strReportBlobId,
                   fixture.m_strReportSha);
        seedPackage(meta, fixture.m_strProject, fixture.m_strQcPackage, 6);
        const Json jsQcManifest = manifestWithEntries(
            {Json{{"path", "qc/episodes/000007.json"}, {"role", "report"},
                  {"blob_id", fixture.m_strReportBlobId}}});
        seedVersion(meta, fixture.m_strQcPackage, 6, "PUBLISHED", jsQcManifest,
                    fixture.m_strPackage, 4, 6);

        auto requestFor = [&](uint64_t u64Version) {
            AiTaskInputRequest request = fixture.annotationRequest(u64Version);
            request.m_eKind = AiTaskKind::kQcAdvisory;
            return request;
        };
        auto flowFor = [&](const char *szState, uint64_t u64Round, const Json &jsQcRef) {
            Json jsFlow = submissionFlow(
                fixture.m_strProject, fixture.m_strPackage, fixture.m_u64Episode, szState,
                4, fixture.m_strSubmissionId, fixture.m_strAnnotationDigest, u64Round,
                fixture.m_strAnnotationPath);
            jsFlow["qc_ref"] = jsQcRef;
            return jsFlow;
        };

        seedFlow(meta, fixture.m_strProject, fixture.m_strPackage, fixture.m_u64Episode,
                 flowFor("QC_QUEUED", 2,
                         qcRefFor(fixture.m_strQcPackage, 6, fixture.m_strPackage, 4,
                                  fixture.m_strAnnotationDigest, fixture.m_strReportSha,
                                  fixture.m_strReportBlobId, "rules-v1")));
        check(ai::readAiTaskInputWithPreviewEvidence(meta, requestFor(4),
                                                     fixture.evidence(9000000))
                      .m_eStatus == AiTaskInputStatus::kIncomplete,
              "QC 未完成：incomplete");

        seedFlow(meta, fixture.m_strProject, fixture.m_strPackage, fixture.m_u64Episode,
                 flowFor("AWAITING_REVIEW", 2,
                         qcRefFor(fixture.m_strQcPackage, 6, fixture.m_strPackage, 4,
                                  fixture.m_strAnnotationDigest, fixture.m_strReportSha,
                                  fixture.m_strReportBlobId, "rules-v1")));
        check(ai::readAiTaskInputWithPreviewEvidence(meta, requestFor(3),
                                                     fixture.evidence(9000000))
                      .m_eStatus == AiTaskInputStatus::kStale,
              "请求旧版本而流转指向新版本：stale");

        seedFlow(meta, fixture.m_strProject, fixture.m_strPackage, fixture.m_u64Episode,
                 flowFor("AWAITING_REVIEW", 2,
                         qcRefFor(fixture.m_strQcPackage, 6, fixture.m_strPackage, 4,
                                  digestOf('9'), fixture.m_strReportSha,
                                  fixture.m_strReportBlobId, "rules-v1")));
        check(ai::readAiTaskInputWithPreviewEvidence(meta, requestFor(4),
                                                     fixture.evidence(9000000))
                      .m_eStatus == AiTaskInputStatus::kStale,
              "qc_ref 旧标注摘要（错误轮次依据）：stale");

        seedFlow(meta, fixture.m_strProject, fixture.m_strPackage, fixture.m_u64Episode,
                 flowFor("AWAITING_REVIEW", 2,
                         qcRefFor(fixture.m_strQcPackage, 6, fixture.m_strPackage, 3,
                                  fixture.m_strAnnotationDigest, fixture.m_strReportSha,
                                  fixture.m_strReportBlobId, "rules-v1")));
        check(ai::readAiTaskInputWithPreviewEvidence(meta, requestFor(4),
                                                     fixture.evidence(9000000))
                      .m_eStatus == AiTaskInputStatus::kStale,
              "qc_ref 旧源版本：stale");

        seedPackage(meta, "project-b", "pkg-qc-other", 6);
        seedVersion(meta, "pkg-qc-other", 6, "PUBLISHED", jsQcManifest,
                    "pkg-source-other", 4, 6);
        seedFlow(meta, fixture.m_strProject, fixture.m_strPackage, fixture.m_u64Episode,
                 flowFor("AWAITING_REVIEW", 2,
                         qcRefFor("pkg-qc-other", 6, fixture.m_strPackage, 4,
                                  fixture.m_strAnnotationDigest, fixture.m_strReportSha,
                                  fixture.m_strReportBlobId, "rules-v1")));
        check(ai::readAiTaskInputWithPreviewEvidence(meta, requestFor(4),
                                                     fixture.evidence(9000000))
                      .m_eStatus == AiTaskInputStatus::kUnauthorized,
              "qc_ref 包属于其它项目：unauthorized");

        Json jsNoRef = flowFor("AWAITING_REVIEW", 2, Json::object());
        jsNoRef.erase("qc_ref");
        seedFlow(meta, fixture.m_strProject, fixture.m_strPackage, fixture.m_u64Episode,
                 jsNoRef);
        check(ai::readAiTaskInputWithPreviewEvidence(meta, requestFor(4),
                                                     fixture.evidence(9000000))
                      .m_eStatus == AiTaskInputStatus::kIncomplete,
              "缺 qc_ref：incomplete");

        seedFlow(meta, fixture.m_strProject, fixture.m_strPackage, fixture.m_u64Episode,
                 flowFor("AWAITING_REVIEW", 2,
                         qcRefFor(fixture.m_strQcPackage, 6, fixture.m_strPackage, 4,
                                  fixture.m_strAnnotationDigest, fixture.m_strReportSha,
                                  fixture.m_strReportBlobId, "rules-v1")));
        seedObject(meta, fixture.m_strProject, fixture.m_strReportBlobId, digestOf('7'));
        check(ai::readAiTaskInputWithPreviewEvidence(meta, requestFor(4),
                                                     fixture.evidence(9000000))
                      .m_eStatus == AiTaskInputStatus::kStale,
              "报告 Blob 摘要变化：stale");

        meta.close();
    }
    std::filesystem::remove_all(pathRoot, ecRemove);
}

void seedDescriptorLabels(MetaState &meta, const std::string &strProjectId,
                         uint64_t u64Revision) {
    AnnotationLabelSetRecord labels;
    labels.m_strProjectId = strProjectId;
    labels.m_u64Revision = u64Revision;
    labels.m_vLabels.push_back(AnnotationLabel{idOf('1'), "抓取-左臂", "#112233", true});
    labels.m_vLabels.push_back(AnnotationLabel{idOf('2'), "放置（右）", "#445566", true});
    meta.putGeneric(MetaState::cfMeta(), keyAnnotationLabels(strProjectId),
                    encodeAnnotationLabels(labels));
}

ai::AiFrozenDescriptorRequest descriptorRequest(const Fixture &fixture,
                                               const AiTaskInputRequest &input,
                                               const AiPreviewIndexEvidence &evidence,
                                               char cTask,
                                               ai::AiTaskKind eKind) {
    ai::AiFrozenDescriptorRequest request;
    request.m_input = input;
    request.m_evidence = evidence;
    request.m_strTaskId = idOf(cTask);
    request.m_u64StartUs = 0;
    request.m_u64EndUs = 5000000;
    request.m_strWindowId = ai::aiWindowId(request.m_strTaskId, "7", request.m_u64StartUs,
                                           request.m_u64EndUs);
    request.m_strCameraKey = fixture.m_strCameraKey;
    request.m_strProtocol = "openai_response";
    request.m_strOutputMode = "json_schema";
    request.m_strBaseUrl = "https://api.openai.com/v1";
    request.m_strModel = "gpt-4o";
    request.m_strExpectedResponseModel = "gpt-4o";
    request.m_u64MaxOutputTokens = 1024;
    request.m_strChatTokenField = "max_tokens";
    (void)eKind;
    return request;
}

void clearDescriptorAnnotationBase(MetaState &meta, const Fixture &fixture) {
    AnnotationEpisodeRecord noBaseEpisode;
    noBaseEpisode.m_strProjectId = fixture.m_strProject;
    noBaseEpisode.m_strPackageId = fixture.m_strPackage;
    noBaseEpisode.m_u64EpisodeIndex = fixture.m_u64Episode;
    meta.putGeneric(MetaState::cfMeta(),
                    keyAnnotationEpisode(fixture.m_strProject, fixture.m_strPackage,
                                         fixture.m_u64Episode),
                    encodeAnnotationEpisode(noBaseEpisode));
}

void testFrozenDescriptorAnnotation() {
    const auto pathRoot = makeRoot("descriptor-annotation");
    std::error_code ecRemove;
    std::filesystem::remove_all(pathRoot, ecRemove);
    {
        MetaState meta(makeMetaConfig(pathRoot), "unit-desc-1");
        meta.open();
        Fixture fixture;
        fixture.seedDescriptorBase(meta, 3, 3, 9000000);
        seedDescriptorLabels(meta, fixture.m_strProject, 5);
        clearDescriptorAnnotationBase(meta, fixture);

        AiTaskInputRequest input = fixture.annotationRequest(3);
        ai::AiFrozenDescriptorRequest request = descriptorRequest(
            fixture, input, fixture.evidenceCamera(9000000), 'a',
            AiTaskKind::kAnnotationCandidate);
        request.m_vIntervalLabelIds = {idOf('1')};
        request.m_vPointLabelIds = {idOf('2')};
        request.m_vArms = {"left", "both"};

        const std::string strIndexBytes = fixture.previewIndexBytesCamera(9000000);
        const auto fnRead = [&](const std::string &strBlobId, std::string &strOut,
                                std::uint64_t, bool *) {
            if (strBlobId != fixture.m_strPreviewIndexBlobId) return false;
            strOut = strIndexBytes;
            return true;
        };
        ai::AiFrozenExecutionDescriptor descriptor;
        const AiTaskInputResult built =
            ai::buildAiFrozenExecutionDescriptor(meta, request, fnRead, descriptor);
        check(built.m_eStatus == AiTaskInputStatus::kOk,
              "描述符：标注构建成功（" + built.m_strCode + "）");
        check(descriptor.m_u64PreviewSourceVersion == 1 &&
                  descriptor.m_source.m_u64Version == 3,
              "描述符：预览基版与标注源版本分离冻结");
        check(descriptor.m_camera.m_strCameraKey == "front" &&
                  descriptor.m_camera.m_strPreviewBlobId == fixture.m_strCameraBlobId &&
                  descriptor.m_camera.m_strPreviewSha256 == fixture.m_strCameraSha,
              "描述符：相机 Blob 解析自冻结预览 Manifest");
        check(descriptor.m_vIntervalLabelIds ==
                  std::vector<std::string>{idOf('1')} &&
                  descriptor.m_vPointLabelIds ==
                      std::vector<std::string>{idOf('2')} &&
                  descriptor.m_vLabelNames.size() == 2 &&
                  descriptor.m_vLabelNames[0].second == "抓取-左臂" &&
                  descriptor.m_vLabelNames[1].second == "放置（右）",
              "描述符：标签分类与 Unicode 显示名完整");
        check(descriptor.m_vQcSegments.empty() &&
                  !descriptor.m_optQcAnnotation.has_value(),
              "描述符：标注任务 QC 段为空");
        const Json jsDescriptor = ai::aiFrozenDescriptorJson(descriptor);
        static const std::vector<std::string> kKeys = {
            "task_id", "window_id", "task_kind", "episode_id", "start_us", "end_us",
            "source", "preview", "preview_source_version", "preview_index", "camera",
            "input_manifest_digest", "workspace_raw_digest", "model_profile", "labels",
            "label_names", "arms", "qc_segments", "qc_annotation"};
        bool bKeysExact = jsDescriptor.size() == kKeys.size();
        for (const std::string &strKey : kKeys) {
            bKeysExact = bKeysExact && jsDescriptor.contains(strKey);
        }
        check(bKeysExact, "描述符：规范对象键集与 worker 契约一致");

        // 标注窗口允许覆盖整集，只要不等于/不超过集时长且范围有界；服务端的批准窗口
        // 另行由激活记录复核，不要求窗口等于整集。
        ai::AiFrozenDescriptorRequest wholeEpisode = request;
        wholeEpisode.m_u64StartUs = 0;
        wholeEpisode.m_u64EndUs = 9000000;
        wholeEpisode.m_strWindowId =
            ai::aiWindowId(wholeEpisode.m_strTaskId, "7", 0, 9000000);
        ai::AiFrozenExecutionDescriptor wholeDescriptor;
        check(ai::buildAiFrozenExecutionDescriptor(meta, wholeEpisode, fnRead,
                                                   wholeDescriptor)
                      .m_eStatus == AiTaskInputStatus::kOk &&
                  wholeDescriptor.m_u64EndUs == 9000000,
              "描述符：标注整集窗口构建成功");
        ai::AiFrozenDescriptorRequest beyondEpisode = wholeEpisode;
        beyondEpisode.m_u64EndUs = 9000001;
        beyondEpisode.m_strWindowId =
            ai::aiWindowId(beyondEpisode.m_strTaskId, "7", 0, 9000001);
        check(ai::buildAiFrozenExecutionDescriptor(meta, beyondEpisode, fnRead,
                                                   wholeDescriptor)
                      .m_eStatus == AiTaskInputStatus::kInvalidRequest,
              "描述符：标注窗口超出集时长拒绝");

        ai::AiFrozenExecutionDescriptor mismatch;
        request.m_strCameraKey = "side";
        check(ai::buildAiFrozenExecutionDescriptor(meta, request, fnRead, mismatch)
                      .m_eStatus == AiTaskInputStatus::kInvalidRequest,
              "描述符：所选相机不在预览索引中拒绝");
        request.m_strCameraKey = "front";
        request.m_vPointLabelIds = {idOf('4')};
        check(ai::buildAiFrozenExecutionDescriptor(meta, request, fnRead, mismatch)
                      .m_eStatus == AiTaskInputStatus::kStale,
              "描述符：标签不在冻结 revision 拒绝");

        // 空标签集合法：构建后 label_names 也为空；不存在的标签仍被拒绝（上一条）。
        request.m_vIntervalLabelIds.clear();
        request.m_vPointLabelIds.clear();
        ai::AiFrozenExecutionDescriptor emptyLabels;
        check(ai::buildAiFrozenExecutionDescriptor(meta, request, fnRead, emptyLabels)
                          .m_eStatus == AiTaskInputStatus::kOk &&
                  emptyLabels.m_vIntervalLabelIds.empty() &&
                  emptyLabels.m_vPointLabelIds.empty() &&
                  emptyLabels.m_vLabelNames.empty(),
              "描述符：空标签集与空 label_names 构建成功");
        request.m_vPointLabelIds = {idOf('2')};
        const auto fnWrongBytes = [&](const std::string &strBlobId, std::string &strOut,
                                      std::uint64_t, bool *) {
            if (strBlobId != fixture.m_strPreviewIndexBlobId) return false;
            strOut = strIndexBytes + " ";
            return true;
        };
        check(ai::buildAiFrozenExecutionDescriptor(meta, request, fnWrongBytes, mismatch)
                      .m_eStatus == AiTaskInputStatus::kTransient,
              "描述符：索引正文摘要不符按本地 transient 处理");
        meta.close();
    }
    {
        // 相机对象缺失：不得回退到当前预览，直接 stale。
        MetaState meta(makeMetaConfig(pathRoot / "missing-camera"), "unit-desc-2");
        meta.open();
        Fixture fixture;
        fixture.seedDescriptorBase(meta, 3, 3, 9000000, /*bSeedCameraObject=*/false);
        seedDescriptorLabels(meta, fixture.m_strProject, 5);
        clearDescriptorAnnotationBase(meta, fixture);
        ai::AiFrozenDescriptorRequest request = descriptorRequest(
            fixture, fixture.annotationRequest(3), fixture.evidenceCamera(9000000), 'b',
            AiTaskKind::kAnnotationCandidate);
        request.m_vIntervalLabelIds = {idOf('1')};
        request.m_vArms = {"left"};
        const std::string strIndexBytes = fixture.previewIndexBytesCamera(9000000);
        const auto fnRead = [&](const std::string &strBlobId, std::string &strOut,
                                std::uint64_t, bool *) {
            if (strBlobId != fixture.m_strPreviewIndexBlobId) return false;
            strOut = strIndexBytes;
            return true;
        };
        ai::AiFrozenExecutionDescriptor descriptor;
        check(ai::buildAiFrozenExecutionDescriptor(meta, request, fnRead, descriptor)
                      .m_eStatus == AiTaskInputStatus::kStale,
              "描述符：相机 Blob 对象缺失时 stale");
        meta.close();
    }
    std::filesystem::remove_all(pathRoot, ecRemove);
}

void testFrozenDescriptorQc() {
    const auto pathRoot = makeRoot("descriptor-qc");
    std::error_code ecRemove;
    std::filesystem::remove_all(pathRoot, ecRemove);
    MetaState meta(makeMetaConfig(pathRoot), "unit-desc-qc");
    meta.open();
    Fixture fixture;
    const std::string strJsonl =
        dumpJson(Json{{"schema_version", 2},
                      {"record", "episode"},
                      {"episode_index", fixture.m_u64Episode},
                      {"outcome", "SUCCESS"}}) +
        "\n" +
        dumpJson(Json{{"record", "event"},
                      {"event_id", idOf('b')},
                      {"kind", "interval"},
                      {"label_id", idOf('1')},
                      {"label_name", "抓取-左臂"},
                      {"start_us", 100000},
                      {"end_us", 900000},
                      {"attrs", Json{{"arm", "left"}, {"object_id", "obj-1"}}}}) +
        "\n" +
        dumpJson(Json{{"record", "event"},
                      {"event_id", idOf('c')},
                      {"kind", "point"},
                      {"label_id", idOf('2')},
                      {"label_name", "放置（右）"},
                      {"start_us", 2000000},
                      {"end_us", 2000000},
                      {"attrs", Json{{"arm", nullptr}, {"object_id", nullptr}}}}) +
        "\n";
    fixture.m_strAnnotationDigest = sha256Hex(strJsonl);
    fixture.seedDescriptorBase(meta, 4, 4, 9000000);
    seedDescriptorLabels(meta, fixture.m_strProject, 5);
    seedObject(meta, fixture.m_strProject, fixture.m_strReportBlobId, fixture.m_strReportSha);
    seedPackage(meta, fixture.m_strProject, fixture.m_strQcPackage, 6);
    const Json jsQcManifest = manifestWithEntries(
        {Json{{"path", "qc/episodes/000007.json"}, {"role", "report"},
              {"blob_id", fixture.m_strReportBlobId}}});
    seedVersion(meta, fixture.m_strQcPackage, 6, "PUBLISHED", jsQcManifest,
                fixture.m_strPackage, 4, 6);
    Json jsFlow = submissionFlow(
        fixture.m_strProject, fixture.m_strPackage, fixture.m_u64Episode, "AWAITING_REVIEW",
        4, fixture.m_strSubmissionId, fixture.m_strAnnotationDigest, 2,
        fixture.m_strAnnotationPath);
    jsFlow["qc_ref"] = qcRefFor(fixture.m_strQcPackage, 6, fixture.m_strPackage, 4,
                                fixture.m_strAnnotationDigest, fixture.m_strReportSha,
                                fixture.m_strReportBlobId, "rules-v1");
    seedFlow(meta, fixture.m_strProject, fixture.m_strPackage, fixture.m_u64Episode, jsFlow);

    AiTaskInputRequest input = fixture.annotationRequest(4);
    input.m_eKind = AiTaskKind::kQcAdvisory;
    ai::AiFrozenDescriptorRequest request = descriptorRequest(
        fixture, input, fixture.evidenceCamera(9000000), 'd', AiTaskKind::kQcAdvisory);
    const std::string strIndexBytes = fixture.previewIndexBytesCamera(9000000);
    const auto fnRead = [&](const std::string &strBlobId, std::string &strOut,
                            std::uint64_t, bool *) {
        if (strBlobId == fixture.m_strPreviewIndexBlobId) {
            strOut = strIndexBytes;
            return true;
        }
        if (strBlobId == idOf('2')) {
            strOut = strJsonl;
            return true;
        }
        return false;
    };
    ai::AiFrozenExecutionDescriptor descriptor;
    const AiTaskInputResult built =
        ai::buildAiFrozenExecutionDescriptor(meta, request, fnRead, descriptor);
    check(built.m_eStatus == AiTaskInputStatus::kOk,
          "描述符：QC 构建成功（" + built.m_strCode + "）");
    check(descriptor.m_eKind == AiTaskKind::kQcAdvisory &&
              descriptor.m_vIntervalLabelIds.empty() &&
              descriptor.m_vPointLabelIds.empty() && descriptor.m_vLabelNames.empty() &&
              descriptor.m_vArms.empty(),
          "描述符：QC 不含标注标签/arms");
    check(descriptor.m_vQcSegments.size() == 2 &&
              descriptor.m_vQcSegments[0].m_strKind == "interval" &&
              descriptor.m_vQcSegments[0].m_strLabelName == "抓取-左臂" &&
              descriptor.m_vQcSegments[0].m_optArm == std::string("left") &&
              descriptor.m_vQcSegments[0].m_optObjectId == std::string("obj-1") &&
              descriptor.m_vQcSegments[1].m_strKind == "point" &&
              descriptor.m_vQcSegments[1].m_u64StartUs ==
                  descriptor.m_vQcSegments[1].m_u64EndUs,
          "描述符：QC 段保留 kind/标签/attrs 与点事件语义");
    check(descriptor.m_optQcAnnotation.has_value() &&
              descriptor.m_optQcAnnotation->m_strBlobId == idOf('2') &&
              descriptor.m_optQcAnnotation->m_strSha256 == fixture.m_strAnnotationDigest,
          "描述符：QC 冻结标注工件引用");

    meta.close();
    {
        // 跨越窗口边界的段必须拒绝，不能静默截断：用同一段正文重新冻结摘要与流转。
        MetaState crossMeta(makeMetaConfig(pathRoot / "cross"), "unit-desc-qc-cross");
        crossMeta.open();
        Fixture crossing;
        const std::string strCrossing =
            dumpJson(Json{{"schema_version", 2},
                          {"record", "episode"},
                          {"episode_index", crossing.m_u64Episode},
                          {"outcome", "SUCCESS"}}) +
            "\n" +
            dumpJson(Json{{"record", "event"},
                          {"event_id", idOf('e')},
                          {"kind", "interval"},
                          {"label_id", idOf('1')},
                          {"label_name", "抓取-左臂"},
                          {"start_us", 100000},
                          {"end_us", 6000000},
                          {"attrs", Json{{"arm", "left"}, {"object_id", "obj-1"}}}}) +
            "\n";
        crossing.m_strAnnotationDigest = sha256Hex(strCrossing);
        crossing.seedDescriptorBase(crossMeta, 4, 4, 9000000);
        seedDescriptorLabels(crossMeta, crossing.m_strProject, 5);
        seedObject(crossMeta, crossing.m_strProject, crossing.m_strReportBlobId,
                   crossing.m_strReportSha);
        seedPackage(crossMeta, crossing.m_strProject, crossing.m_strQcPackage, 6);
        const Json jsCrossQcManifest = manifestWithEntries(
            {Json{{"path", "qc/episodes/000007.json"}, {"role", "report"},
                  {"blob_id", crossing.m_strReportBlobId}}});
        seedVersion(crossMeta, crossing.m_strQcPackage, 6, "PUBLISHED", jsCrossQcManifest,
                    crossing.m_strPackage, 4, 6);
        Json jsCrossFlow = submissionFlow(
            crossing.m_strProject, crossing.m_strPackage, crossing.m_u64Episode,
            "AWAITING_REVIEW", 4, crossing.m_strSubmissionId,
            crossing.m_strAnnotationDigest, 2, crossing.m_strAnnotationPath);
        jsCrossFlow["qc_ref"] = qcRefFor(
            crossing.m_strQcPackage, 6, crossing.m_strPackage, 4,
            crossing.m_strAnnotationDigest, crossing.m_strReportSha,
            crossing.m_strReportBlobId, "rules-v1");
        seedFlow(crossMeta, crossing.m_strProject, crossing.m_strPackage,
                 crossing.m_u64Episode, jsCrossFlow);
        AiTaskInputRequest crossInput = crossing.annotationRequest(4);
        crossInput.m_eKind = AiTaskKind::kQcAdvisory;
        ai::AiFrozenDescriptorRequest crossRequest = descriptorRequest(
            crossing, crossInput, crossing.evidenceCamera(9000000), 'e',
            AiTaskKind::kQcAdvisory);
        const std::string strCrossIndex = crossing.previewIndexBytesCamera(9000000);
        const auto fnCross = [&](const std::string &strBlobId, std::string &strOut,
                                 std::uint64_t, bool *) {
            if (strBlobId == crossing.m_strPreviewIndexBlobId) {
                strOut = strCrossIndex;
                return true;
            }
            if (strBlobId == idOf('2')) {
                strOut = strCrossing;
                return true;
            }
            return false;
        };
        ai::AiFrozenExecutionDescriptor crossingDescriptor;
        check(ai::buildAiFrozenExecutionDescriptor(crossMeta, crossRequest, fnCross,
                                                  crossingDescriptor)
                      .m_eStatus == AiTaskInputStatus::kIncomplete,
              "描述符：跨越窗口的 QC 段拒绝");
        crossMeta.close();
    }
    std::filesystem::remove_all(pathRoot, ecRemove);
}

void testDeterministicShape() {
    const auto pathRoot = makeRoot("deterministic");
    std::error_code ecRemove;
    std::filesystem::remove_all(pathRoot, ecRemove);
    {
        MetaState meta(makeMetaConfig(pathRoot), "unit-input-6");
        meta.open();
        Fixture fixture;
        fixture.seedBase(meta, 3, 3);
        seedLabels(meta, fixture.m_strProject, 5);
        seedEpisode(meta, fixture.m_strProject, fixture.m_strPackage, fixture.m_u64Episode, 0);

        const AiTaskInputResult first = ai::readAiTaskInputWithPreviewEvidence(
            meta, fixture.annotationRequest(3), fixture.evidence(9000000));
        const AiTaskInputResult second = ai::readAiTaskInputWithPreviewEvidence(
            meta, fixture.annotationRequest(3), fixture.evidence(9000000));
        check(first.m_eStatus == AiTaskInputStatus::kOk &&
                  second.m_eStatus == AiTaskInputStatus::kOk &&
                  first.m_input.m_strInputDigest == second.m_input.m_strInputDigest,
              "确定性：同一输入两次读取得到同一摘要");

        AiPreviewIndexEvidence changedSha = fixture.evidence(9000000);
        changedSha.m_strIndexSha256 = digestOf('9');
        const AiTaskInputResult changed = ai::readAiTaskInputWithPreviewEvidence(
            meta, fixture.annotationRequest(3), changedSha);
        check(changed.m_eStatus == AiTaskInputStatus::kStale &&
                  changed.m_input.m_strInputDigest.empty(),
              "失败结果不带部分输入/摘要");

        check(std::string(ai::aiTaskInputStatusCode(AiTaskInputStatus::kTransient)) ==
                  "transient",
              "状态码：transient 与业务不匹配分离");

        meta.close();
    }
    std::filesystem::remove_all(pathRoot, ecRemove);
}

}  // namespace

int main() {
    const auto runStage = [](const char *szName, void (*fn)()) {
        try {
            fn();
        } catch (const std::exception &e) {
            std::cerr << "EXCEPTION in " << szName << ": " << e.what() << "\n";
            std::exit(2);
        }
    };
    runStage("testPreviewIndexParser", testPreviewIndexParser);
    runStage("testAnnotationWithoutBase", testAnnotationWithoutBase);
    runStage("testAnnotationWithBase", testAnnotationWithBase);
    runStage("testAnnotationRejections", testAnnotationRejections);
    runStage("testQcPositive", testQcPositive);
    runStage("testQcRejections", testQcRejections);
    runStage("testFrozenDescriptorAnnotation", testFrozenDescriptorAnnotation);
    runStage("testFrozenDescriptorQc", testFrozenDescriptorQc);
    runStage("testDeterministicShape", testDeterministicShape);

    if (g_nFailures != 0) {
        std::cerr << g_nFailures << " / " << g_nChecks << " checks failed\n";
        return 1;
    }
    std::cout << "all " << g_nChecks << " checks passed\n";
    return 0;
}
