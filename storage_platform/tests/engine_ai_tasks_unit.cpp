/**
 * @file engine_ai_tasks_unit.cpp
 * @brief AI 任务创建 apply 与项目内任务摘要读取（Pass 3 第一窄片）的聚焦单测。
 *
 * 覆盖：cv27 精确配对、配置 revision/digest 绑定、源包/QC 报告 pin、按任务类型的
 * annotation.edit/quality.review 授权、确定性 Idempotency-Key replay/冲突、跨项目 404、
 * 任务摘要不泄露 digest/secret，以及 POST fail-closed 的网关接线。
 */

#include "support/engine_unit_offline_fixtures.h"
#include "support/engine_unit_entrypoints.h"

#include "common/annotation.h"
#include "common/log.h"
#include "engine/ai_config.h"
#include "engine/ai_project_activation.h"
#include "engine/ai_task_store.h"
#include "engine/annotationrec.h"
#include "engine/command.h"
#include "engine/engine_internal.h"
#include "engine/keycodec.h"
#include "engine/webrecord.h"
#include "engine/workflow.h"
#include "api/service.h"
#include "http/server.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <thread>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace sp;
using namespace sp::engine;
using sp::engine::ai::AiPreviewIndexEvidence;
using sp::engine::ai::AiTaskInput;
using sp::engine::ai::AiTaskInputRequest;
using sp::engine::ai::AiTaskInputResult;
using sp::engine::ai::AiTaskInputStatus;
using sp::engine::ai::AiTaskKind;

int64_t currentEpochMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string digestOf(char cChar) { return std::string(64, cChar); }

std::string idOf(char cChar) {
    const unsigned int nValue = static_cast<unsigned char>(cChar);
    const std::string strPair{
        "0123456789abcdef"[(nValue >> 4) & 0xFu],
        "0123456789abcdef"[nValue & 0xFu]};
    std::string strOut;
    while (strOut.size() < 32) strOut += strPair;
    return strOut;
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
    labels.m_vLabels.push_back(AnnotationLabel{idOf('9'), "抓取", "#112233", true});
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

struct InputFixture {
    std::string m_strProject = "project-a";
    std::string m_strPackage = "pkg-source";
    std::string m_strPreviewPackage = "pkg-preview";
    std::string m_strQcPackage = "pkg-qc";
    uint64_t m_u64Episode = 7;
    std::string m_strHdf5Package = "pkg-hdf5";
    uint64_t m_u64WorkspaceSourceVersion = 1;
    uint64_t m_u64PreviewVersion = 5;
    std::string m_strPreviewIndexBlobId = idOf('e');
    std::string m_strAnnotationPath = "annotations/episode_000007.jsonl";
    std::string m_strSubmissionId = idOf('a');
    std::string m_strAnnotationDigest = digestOf('b');
    std::string m_strReportSha = digestOf('c');
    std::string m_strReportBlobId = idOf('f');
    /// 可选：整段 Episode 测试使用的 4 段事件与时长（默认沿用 3 段/9s）。
    std::vector<Json> m_vEpisodeEvents;
    uint64_t m_u64EpisodeDurationUs = 9000000;

    InputFixture() { m_strAnnotationDigest = sha256Hex(annotationJsonl()); }

    Json annotationEvents() const {
        if (!m_vEpisodeEvents.empty()) {
            Json js = Json::array();
            for (const Json &item : m_vEpisodeEvents) js.push_back(item);
            return js;
        }
        return Json::array(
            {Json{{"event_id", idOf('a')},
                  {"kind", "interval"},
                  {"label_id", idOf('9')},
                  {"start_us", 1000000},
                  {"end_us", 2000000},
                  {"attrs", Json{{"arm", "left"}}}},
             Json{{"event_id", idOf('b')},
                  {"kind", "interval"},
                  {"label_id", idOf('9')},
                  {"start_us", 3000000},
                  {"end_us", 4000000}},
             Json{{"event_id", idOf('c')},
                  {"kind", "point"},
                  {"label_id", idOf('9')},
                  {"start_us", 5000000},
                  {"end_us", 5000000}}});
    }

    std::string annotationJsonl() const {
        std::string strJsonl;
        std::string strError;
        const std::map<std::string, std::string> mapNames{{idOf('9'), "抓取"}};
        const Json jsEpisode{{"instruction", "fixture"}, {"outcome", "SUCCESS"}};
        (void)serializeAnnotationJsonl(m_u64Episode, jsEpisode, annotationEvents(),
                                       mapNames, strJsonl, strError);
        return strJsonl;
    }

    Json annotationManifest() const {
        Json js = manifestWithEntries(
            {Json{{"path", "data/chunk-000/file-000.parquet"}, {"role", "raw"},
                  {"blob_id", idOf('1')}},
             Json{{"path", m_strAnnotationPath}, {"role", kAnnotationRole},
                  {"blob_id", idOf('2')}},
             Json{{"path", "conversion/report.json"}, {"role", "report"},
                  {"blob_id", m_strReportBlobId}}});
        js["metadata"] = Json{{"tags",
                               Json{{"converted_by", "hdf5-to-lerobot-v3@1.0.0"}}}};
        return js;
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
        seedPackage(meta, m_strProject, m_strHdf5Package, 1);
        seedVersion(meta, m_strHdf5Package, 1, "PUBLISHED",
                    manifestWithEntries({Json{{"path", "hdf5/archive.h5"},
                                              {"role", "raw"},
                                              {"blob_id", idOf('3')}}}),
                    m_strHdf5Package, 0, 1);
        seedPackage(meta, m_strProject, m_strPackage, u64Latest);
        seedVersion(meta, m_strPackage, u64Version, "PUBLISHED", annotationManifest(),
                    m_strHdf5Package, 1, u64Latest);
        seedObject(meta, m_strProject, idOf('2'), m_strAnnotationDigest);
        seedPreview(meta, u64Version, u64DurationUs);
        seedWorkspace(meta, m_strProject, m_strPackage, m_u64WorkspaceSourceVersion,
                      rawDigest(), m_strPreviewPackage, m_u64PreviewVersion,
                      m_strPreviewIndexBlobId);
        seedEpisode(meta, m_strProject, m_strPackage, m_u64Episode, u64Version);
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

Json configPutBody(uint64_t u64ExpectedRevision) {
    return Json{{"expected_revision", u64ExpectedRevision},
                {"base_url", ai::kOpenAiCanonicalBaseUrl},
                {"protocol", ai::kOpenAiProtocol},
                {"model", "gpt-4o"},
                {"expected_response_model", "gpt-4o"}};
}

Json previewEvidenceJson(const ai::AiPreviewIndexEvidence &evidence) {
    return Json{{"preview_package_id", evidence.m_strPreviewPackageId},
                {"preview_version", evidence.m_u64PreviewVersion},
                {"preview_manifest_digest", evidence.m_strPreviewManifestDigest},
                {"index_blob_id", evidence.m_strIndexBlobId},
                {"index_sha256", evidence.m_strIndexSha256},
                {"episode_index", evidence.m_u64EpisodeIndex},
                {"episode_duration_us", evidence.m_u64EpisodeDurationUs}};
}

sp::Config makeServerFixtureConfig(const fs::path &pathRoot, bool bSingleNodeCluster) {
    sp::Config config = makeEngineConfig(pathRoot / "ai-tasks");
    if (bSingleNodeCluster) {
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1"};
    }
    return config;
}

struct ServerFixture {
    sp::Config m_config;
    DistributedEngine engine;
    InputFixture m_input;
    std::string m_strProject = m_input.m_strProject;
    std::string m_strAdmin;
    std::string m_strSession;
    std::string m_strConfigDigest;
    uint64_t m_u64ConfigRevision = 0;
    int64_t m_i64Now = 0;

    explicit ServerFixture(const fs::path &pathRoot, bool bSingleNodeCluster = false)
        : m_config(makeServerFixtureConfig(pathRoot, bSingleNodeCluster)),
          engine(m_config, manualMetricsComponentsForTest()) {}

    MetaState &meta() { return *metaStateForTest(engine); }

    void storeBlob(const std::string &strBlobId, const std::string &strBytes) {
        const std::string strChunkId = sha256Hex(strBytes);
        std::string strError;
        check(engine.onStoreReplicaChunk(strChunkId, 1, strBytes.data(), strBytes.size(),
                                        strError) == ReplicaWriteStatus::kDurable,
              "AI 准入：写入本地块 " + strBlobId + " " + strError);
        ObjectRecord object;
        object.m_strObjectId = strBlobId;
        object.m_strTenant = m_strProject;
        object.m_u64Size = strBytes.size();
        object.m_u32ChunkCount = 1;
        object.m_u64Version = 1;
        object.m_eState = ObjectState::kCommitted;
        object.m_strSha256 = strChunkId;
        object.i64CreatedAtMs = 1;
        object.m_vChunks.push_back(ChunkRef{0, strChunkId, strBytes.size()});
        check(meta().putObject(object), "AI 准入：写入对象 " + strBlobId);
    }

    void start() {
        m_strProject = m_input.m_strProject;
        engine.start();
        waitEngineLeader(engine, "AI 任务");
        m_i64Now = currentEpochMs();
        auto pairAdmin = seedAdminAndSession(engine, "admin-ai-task", "admin-ai-task",
                                             m_i64Now - 1000, m_i64Now + 3600000);
        m_strAdmin = pairAdmin.first;
        m_strSession = pairAdmin.second;
        check(meta().putProject(m_strProject,
                                dumpJson({{"project_id", m_strProject},
                                          {"project_name", "AI Task Project"}})),
              "AI 任务：项目记录");
        const EngineResult createdConfig = engine.aiOpenAiConfigPut(
            m_strAdmin, m_strSession, configPutBody(0), "idem-config-ai-task");
        check(createdConfig.m_nStatus == 200, "AI 任务：配置 revision 1");
        const auto optConfig =
            meta().getGeneric(MetaState::cfMeta(), ai::kOpenAiConfigCurrentKey);
        check(optConfig.has_value(), "AI 任务：读取配置记录");
        if (optConfig.has_value()) {
            const Json jsConfig = parseJsonStrict(*optConfig, "ai config");
            m_strConfigDigest = jsonDigest(jsConfig);
            m_u64ConfigRevision = jsConfig.value("revision", uint64_t{0});
        }
        check(m_u64ConfigRevision == 1, "AI 任务：配置 revision=1");
        m_input.seedBase(meta(), 3, 3);
        seedLabels(meta(), m_strProject, 5);
        storeBlob(idOf('2'), m_input.annotationJsonl());
        seedObject(meta(), m_strProject, idOf('1'), digestOf('1'));
        storeBlob(m_input.m_strPreviewIndexBlobId,
                  m_input.previewIndexBytes(m_input.m_u64EpisodeDurationUs));
        const std::string strReportBytes =
            dumpJson({{"provenance",
                       {{"hdf5_digest", digestOf('6')},
                        {"lerobot_digest", digestOf('7')}}}});
        m_input.m_strReportSha = sha256Hex(strReportBytes);
        storeBlob(m_input.m_strReportBlobId, strReportBytes);
    }

    void seedBearerSession(const std::string &strProject,
                           const std::string &strUserId,
                           const std::string &strPlainToken) {
        const std::string strDigest = sp::tokenDigest(strPlainToken);
        WebSessionRecord session;
        session.m_strDigest = strDigest;
        session.m_strUserId = strUserId;
        session.m_strProjectId = strProject;
        session.m_strKind = "program";
        session.m_strScope = "metadata,transfer";
        session.i64CreatedAtMs = m_i64Now - 1000;
        session.i64LastSeenAtMs = m_i64Now - 1000;
        session.i64AbsoluteExpiresMs = m_i64Now + 3600000;
        session.m_bRevoked = false;
        (void)meta().putGeneric(MetaState::cfMeta(), keyWebSession(strDigest),
                                encodeWebSession(session));
    }

    void seedBearerAdmin(const std::string &strPlainToken) {
        seedBearerSession(m_strProject, m_strAdmin, strPlainToken);
    }

    void clearAnnotationBase() {
        AnnotationEpisodeRecord noBaseEpisode;
        noBaseEpisode.m_strProjectId = m_strProject;
        noBaseEpisode.m_strPackageId = m_input.m_strPackage;
        noBaseEpisode.m_u64EpisodeIndex = m_input.m_u64Episode;
        meta().putGeneric(MetaState::cfMeta(),
                          keyAnnotationEpisode(m_strProject, m_input.m_strPackage,
                                               m_input.m_u64Episode),
                          encodeAnnotationEpisode(noBaseEpisode));
    }

    ai::AiTaskInputResult annotationInput() {
        return ai::readAiTaskInputWithPreviewEvidence(
            meta(), m_input.annotationRequest(3),
            m_input.evidence(m_input.m_u64EpisodeDurationUs));
    }

    ai::AiTaskInputResult qcInput() {
        seedPackage(meta(), m_strProject, m_input.m_strQcPackage, 6);
        const Json jsQcManifest = manifestWithEntries(
            {Json{{"path", "qc/episodes/000007.json"}, {"role", "report"},
                  {"blob_id", m_input.m_strReportBlobId}}});
        seedVersion(meta(), m_input.m_strQcPackage, 6, "PUBLISHED", jsQcManifest,
                    m_input.m_strPackage, 3, 6);
        Json jsFlow = submissionFlow(
            m_strProject, m_input.m_strPackage, m_input.m_u64Episode, "AWAITING_REVIEW", 3,
            m_input.m_strSubmissionId, m_input.m_strAnnotationDigest, 2,
            m_input.m_strAnnotationPath);
        jsFlow["qc_ref"] = qcRefFor(m_input.m_strQcPackage, 6, m_input.m_strPackage, 3,
                                    m_input.m_strAnnotationDigest, m_input.m_strReportSha,
                                    m_input.m_strReportBlobId, "rules-v1");
        seedFlow(meta(), m_strProject, m_input.m_strPackage, m_input.m_u64Episode, jsFlow);
        ai::AiTaskInputRequest request = m_input.annotationRequest(3);
        request.m_eKind = ai::AiTaskKind::kQcAdvisory;
        return ai::readAiTaskInputWithPreviewEvidence(meta(), request,
                                                      m_input.evidence(m_input.m_u64EpisodeDurationUs));
    }

    ai::AiTaskInputResult qcInputWithSegments() {
        ai::AiTaskInputResult input = qcInput();
        if (input.m_eStatus != ai::AiTaskInputStatus::kOk) return input;
        std::vector<ai::AiQcSegment> vSegments;
        const ai::AiTaskInputResult segmented = ai::readAiQcSegmentsForWindow(
            meta(), input.m_input, 0, m_input.m_u64EpisodeDurationUs,
            [this](const std::string &strBlobId, std::string &strOut,
                   std::uint64_t u64MaxBytes, bool *pbTooLarge) {
                return readBlobFromMetadataForTest(engine, m_strProject, strBlobId,
                                                   u64MaxBytes, pbTooLarge, strOut);
            },
            vSegments);
        if (segmented.m_eStatus != ai::AiTaskInputStatus::kOk) return segmented;
        input.m_input.m_vQcSegments = std::move(vSegments);
        return input;
    }
};

Json makeCreateCommand(const ServerFixture &fixture, ai::AiTaskKind eKind,
                       const std::string &strIdempotencyKey, const ai::AiTaskInput &input,
                       const ai::AiPreviewIndexEvidence &evidence, const char *szPermission,
                       const std::vector<std::string> &vModalities = {"image", "state"}) {
    const std::string strTaskId =
        ai::aiTaskCreateId(fixture.m_strProject, fixture.m_strAdmin, strIdempotencyKey);
    const std::string strEpisodeId = std::to_string(input.m_u64EpisodeIndex);
    const uint64_t u64StartUs = 0;
    const uint64_t u64EndUs = 9000000;
    return Json{
        {"op", cmd::kAiTaskCreateV1},
        {"cv", cmd::kAiOpenAiCommandVersion},
        {"project_id", fixture.m_strProject},
        {"task_id", strTaskId},
        {"window_id", ai::aiWindowId(strTaskId, strEpisodeId, u64StartUs, u64EndUs)},
        {"created_at_ms", fixture.m_i64Now},
        {"kind", ai::aiTaskKindCode(eKind)},
        {"source", ai::aiSourceRefJson(input.m_source)},
        {"episode_index", input.m_u64EpisodeIndex},
        {"input_digest", input.m_strInputDigest},
        {"start_us", u64StartUs},
        {"end_us", u64EndUs},
        {"qc_annotation", input.m_strQcAnnotationBlobId.empty()
                              ? Json(nullptr)
                              : Json{{"blob_id", input.m_strQcAnnotationBlobId},
                                     {"path", input.m_strAnnotationPath},
                                     {"sha256", input.m_strQcAnnotationSha256}}},
        {"qc_segments", [&input]() {
             Json js = Json::array();
             for (const ai::AiQcSegment &segment : input.m_vQcSegments) {
                 js.push_back(Json{{"event_id", segment.m_strEventId},
                                   {"start_us", segment.m_u64StartUs},
                                   {"end_us", segment.m_u64EndUs}});
             }
             return js;
         }()},
        {"preview_evidence", previewEvidenceJson(evidence)},
        {"modalities", vModalities},
        {"config_revision", fixture.m_u64ConfigRevision},
        {"config_digest", fixture.m_strConfigDigest},
        {"consent_digest", ai::aiTaskConsentDigest(
                               fixture.m_strProject, fixture.m_strAdmin,
                               fixture.m_u64ConfigRevision, fixture.m_strConfigDigest,
                               input.m_source, input.m_u64EpisodeIndex, u64StartUs, u64EndUs,
                               eKind, vModalities)},
        {"idempotency_key", strIdempotencyKey},
        {"request_authorization", Json{{"project_id", fixture.m_strProject},
                                       {"user_id", fixture.m_strAdmin},
                                       {"session_digest", fixture.m_strSession},
                                       {"permission", szPermission},
                                       {"purpose", "ai.task.create"},
                                       {"now_ms", fixture.m_i64Now}}}};
}

void testCreateAnnotationAndGet() {
    check(ai::aiTaskCreateId("project-a", "actor-a", "same-key") !=
              ai::aiTaskCreateId("project-a", "actor-b", "same-key"),
          "幂等：任务身份绑定 project+actor，避免跨用户 key 碰撞");
    const fs::path pathRoot = std::filesystem::path("/tmp/opencode") /
                              ("sp-ai-tasks-create-" + std::to_string(static_cast<long long>(
                                                          ::getpid())));
    std::error_code ecRemove;
    std::filesystem::remove_all(pathRoot, ecRemove);
    ServerFixture fixture(pathRoot);
    fixture.start();
    fixture.clearAnnotationBase();
    const ai::AiTaskInputResult inputResult = fixture.annotationInput();
    check(inputResult.m_eStatus == ai::AiTaskInputStatus::kOk,
          "创建：固定输入读取成功（" + inputResult.m_strCode + "）");
    const ai::AiPreviewIndexEvidence evidence = fixture.m_input.evidence(9000000);
    Json jsCommand = makeCreateCommand(fixture, ai::AiTaskKind::kAnnotationCandidate,
                                       "idem-task-1", inputResult.m_input, evidence,
                                       "annotation.edit");
    const std::string strTaskId = jsCommand["task_id"].get<std::string>();
    const std::string strCreated = applyCommandForTest(fixture.engine, dumpJson(jsCommand));
    const Json jsCreated = parseJsonStrict(strCreated, "ai task create");
    const Json &jsCreatedResponse = jsCreated["response"];
    check(jsCreated.value("ok", false) &&
              jsCreatedResponse.value("task_id", "") == strTaskId &&
              jsCreatedResponse.value("revision", uint64_t{0}) == 1 &&
              !jsCreatedResponse.value("replayed", true),
          "创建：annotation.edit 成功且 revision=1");

    const EngineResult resultGet = fixture.engine.aiGetTask(fixture.m_strProject, strTaskId);
    check(resultGet.m_nStatus == 200 &&
              resultGet.m_jsBody.value("task_id", "") == strTaskId &&
              resultGet.m_jsBody.value("kind", "") == "ANNOTATION_CANDIDATE" &&
              resultGet.m_jsBody.value("state", "") == "QUEUED" &&
              resultGet.m_jsBody.value("window_state", "") == "PENDING",
          "GET：项目内摘要可见");
    for (const char *szForbidden : {"manifest_digest", "input_manifest_digest",
                                    "consent_digest", "lease_digest", "owner_user_id",
                                    "service_config_digest", "request_parameters_digest",
                                    "result_digest", "annotation_digest", "qc_ref"}) {
        check(resultGet.m_jsBody.find(szForbidden) == resultGet.m_jsBody.end(),
              std::string("GET：不泄露 ") + szForbidden);
    }

    ai::MetaStateAiTaskStoreIo io(*metaStateForTest(fixture.engine));
    const ai::AiPinReadResult pin = ai::getAiPin(
        io, fixture.m_strProject, inputResult.m_input.m_source.m_strPackageId,
        inputResult.m_input.m_source.m_u64Version);
    check(pin.m_bFound && pin.m_pin.m_vRefs.size() == 1 &&
              pin.m_pin.m_vRefs[0].m_strKind == "task",
          "创建：source pin 指向任务");
    const ai::AiHistoryReadResult history =
        ai::listAiTaskHistory(io, fixture.m_strProject, strTaskId, 0, 10);
    check(history.m_bOk && history.m_vEntries.size() == 1,
          "创建：只有一条 task_created 历史");

    const std::string strReplay = applyCommandForTest(fixture.engine, dumpJson(jsCommand));
    const Json jsReplay = parseJsonStrict(strReplay, "ai task replay");
    const Json &jsReplayResponse = jsReplay["response"];
    check(jsReplay.value("ok", false) && jsReplayResponse.value("replayed", false) &&
              jsReplayResponse.value("revision", uint64_t{0}) == 1,
          "重放：同 key 同正文返回 replayed 且不增 revision");
    check(ai::listAiTaskHistory(io, fixture.m_strProject, strTaskId, 0, 10)
              .m_vEntries.size() == 1,
          "重放：不重复写历史");
    Json jsReplayLater = jsCommand;
    jsReplayLater["created_at_ms"] =
        jsReplayLater["created_at_ms"].get<int64_t>() + 1;
    const Json jsReplayLaterResult = parseJsonStrict(
        applyCommandForTest(fixture.engine, dumpJson(jsReplayLater)), "ai task replay later");
    check(jsReplayLaterResult.value("ok", false) &&
              jsReplayLaterResult["response"].value("replayed", false),
          "重放：服务端时间变化仍按幂等键回放");

    Json jsConflict = makeCreateCommand(
        fixture, ai::AiTaskKind::kAnnotationCandidate, "idem-task-1", inputResult.m_input,
        evidence, "annotation.edit", {"image", "state", "text"});
    const std::string strConflict = applyCommandForTest(fixture.engine, dumpJson(jsConflict));
    check(parseJsonStrict(strConflict, "ai task conflict").value("code", "") ==
              "idempotency_conflict",
          "幂等：同 key 异正文冲突");
    check(fixture.engine.aiGetTask(fixture.m_strProject, strTaskId)
              .m_jsBody.value("revision", uint64_t{0}) == 1,
          "幂等：冲突不改原任务");

    Json jsStaleConfig = makeCreateCommand(
        fixture, ai::AiTaskKind::kAnnotationCandidate, "idem-task-stale",
        inputResult.m_input, evidence, "annotation.edit");
    jsStaleConfig["config_revision"] = 0;
    jsStaleConfig["consent_digest"] = ai::aiTaskConsentDigest(
        fixture.m_strProject, fixture.m_strAdmin, 0, fixture.m_strConfigDigest,
        inputResult.m_input.m_source, inputResult.m_input.m_u64EpisodeIndex, 0, 9000000,
        ai::AiTaskKind::kAnnotationCandidate, {"image", "state"});
    check(parseJsonStrict(applyCommandForTest(fixture.engine, dumpJson(jsStaleConfig)),
                          "ai task stale config")
              .value("code", "") == "ai_revision_conflict",
          "配置：revision 不匹配拒绝");
    check(fixture.engine
                  .aiGetTask(fixture.m_strProject,
                             jsStaleConfig["task_id"].get<std::string>())
                  .m_nStatus == 404,
          "配置：拒绝不创建任务");

    check(fixture.engine.aiGetTask("other-project", strTaskId).m_nStatus == 404,
          "隔离：跨项目 GET 统一 404");
    check(fixture.engine.aiGetTask(fixture.m_strProject, idOf('z')).m_nStatus == 404,
          "隔离：不存在任务 404");

    Json jsWrongPermission = makeCreateCommand(
        fixture, ai::AiTaskKind::kAnnotationCandidate, "idem-task-perm",
        inputResult.m_input, evidence, "quality.review");
    check(parseJsonStrict(applyCommandForTest(fixture.engine, dumpJson(jsWrongPermission)),
                          "ai task permission")
              .value("code", "") == "forbidden",
          "鉴权：annotation 任务不接受 quality.review");

    // 跨项目源包：项目存在但源版本属于另一项目，apply 统一 not_found。
    auto *pMeta = metaStateForTest(fixture.engine);
    check(pMeta->putProject("other-project",
                            dumpJson({{"project_id", "other-project"},
                                      {"project_name", "Other"}})),
          "隔离：第二项目记录");
    Json jsCross = makeCreateCommand(fixture, ai::AiTaskKind::kAnnotationCandidate,
                                     "idem-task-cross", inputResult.m_input, evidence,
                                     "annotation.edit");
    jsCross["project_id"] = "other-project";
    jsCross["request_authorization"]["project_id"] = "other-project";
    const std::string strCrossTaskId =
        ai::aiTaskCreateId("other-project", fixture.m_strAdmin, "idem-task-cross");
    jsCross["task_id"] = strCrossTaskId;
    jsCross["window_id"] =
        ai::aiWindowId(strCrossTaskId, "7", 0, 9000000);
    jsCross["consent_digest"] = ai::aiTaskConsentDigest(
        "other-project", fixture.m_strAdmin, fixture.m_u64ConfigRevision,
        fixture.m_strConfigDigest, inputResult.m_input.m_source,
        inputResult.m_input.m_u64EpisodeIndex, 0, 9000000,
        ai::AiTaskKind::kAnnotationCandidate, {"image", "state"});
    const std::string strCross = applyCommandForTest(fixture.engine, dumpJson(jsCross));
    check(parseJsonStrict(strCross, "ai task cross").value("code", "") == "not_found",
          "隔离：跨项目源包创建返回 not_found");

    Json jsWrongConsent = makeCreateCommand(
        fixture, ai::AiTaskKind::kAnnotationCandidate, "idem-task-consent",
        inputResult.m_input, evidence, "annotation.edit");
    jsWrongConsent["consent_digest"] = digestOf('e');
    check(parseJsonStrict(applyCommandForTest(fixture.engine, dumpJson(jsWrongConsent)),
                          "ai task consent")
              .value("code", "") == "ai_consent_conflict",
          "同意：apply 复算不一致拒绝");
    check(fixture.engine
                  .aiGetTask(fixture.m_strProject,
                             jsWrongConsent["task_id"].get<std::string>())
                  .m_nStatus == 404,
          "同意：不一致不创建任务");

    // 冻结输入摘要：命令携带的 input_digest 必须与 apply 复核值逐字一致。
    Json jsWrongInputDigest = makeCreateCommand(
        fixture, ai::AiTaskKind::kAnnotationCandidate, "idem-task-input-digest",
        inputResult.m_input, evidence, "annotation.edit");
    jsWrongInputDigest["input_digest"] = digestOf('9');
    check(parseJsonStrict(applyCommandForTest(fixture.engine, dumpJson(jsWrongInputDigest)),
                          "ai task input digest")
              .value("code", "") == "ai_stale",
          "输入：冻结摘要不匹配 stale");

    // 存储失败必须保持未施加。
    Json jsStorageFail = makeCreateCommand(
        fixture, ai::AiTaskKind::kAnnotationCandidate, "idem-task-storage",
        inputResult.m_input, evidence, "annotation.edit");
    fixture.meta().failNextBatchForTest();
    const Json jsStorageResult = parseJsonStrict(
        applyCommandForTest(fixture.engine, dumpJson(jsStorageFail)), "ai task storage");
    check(jsStorageResult.value("code", "") == "database_unavailable" &&
              jsStorageResult.value("storage_failure", false),
          "存储：创建落盘失败保持未施加");
    check(fixture.engine
                  .aiGetTask(fixture.m_strProject,
                             jsStorageFail["task_id"].get<std::string>())
                  .m_nStatus == 404,
          "存储：失败后任务不存在");

    // 非管理员会话即使带 annotation.edit 也不能写。
    (void)applyCommandForTest(
        fixture.engine, cmd::encodeCreateWebUser("user-ai-nonadmin", "user-ai-nonadmin",
                                                 "user-ai-nonadmin", "unused-hash",
                                                 "Non Admin", fixture.m_i64Now - 1000,
                                                 /*bAdmin=*/false));
    const std::string strNonAdminSession = sha256Hex("ws-user-ai-nonadmin");
    (void)applyCommandForTest(
        fixture.engine, cmd::encodeCreateWebSession(strNonAdminSession, "user-ai-nonadmin",
                                                    "", "browser", "metadata,transfer",
                                                    fixture.m_i64Now - 1000,
                                                    fixture.m_i64Now + 3600000,
                                                    sha256Hex("csrf-user-ai-nonadmin")));
    Json jsNonAdmin = makeCreateCommand(
        fixture, ai::AiTaskKind::kAnnotationCandidate, "idem-task-nonadmin",
        inputResult.m_input, evidence, "annotation.edit");
    jsNonAdmin["request_authorization"]["user_id"] = "user-ai-nonadmin";
    jsNonAdmin["request_authorization"]["session_digest"] = strNonAdminSession;
    check(parseJsonStrict(applyCommandForTest(fixture.engine, dumpJson(jsNonAdmin)),
                          "ai task nonadmin")
              .value("code", "") == "forbidden",
          "鉴权：非管理员会话被 apply 拒绝");

    // stale：输入读取后源包 Manifest 已变化，apply 必须拒绝且不创建任务。
    Json jsStaleInput = makeCreateCommand(
        fixture, ai::AiTaskKind::kAnnotationCandidate, "idem-task-stale-input",
        inputResult.m_input, evidence, "annotation.edit");
    Json jsChangedManifest = fixture.m_input.annotationManifest();
    jsChangedManifest["metadata"] = Json{{"changed", true}};
    seedVersion(fixture.meta(), inputResult.m_input.m_source.m_strPackageId,
                inputResult.m_input.m_source.m_u64Version, "PUBLISHED", jsChangedManifest,
                fixture.m_input.m_strPackage,
                inputResult.m_input.m_source.m_u64Version - 1,
                inputResult.m_input.m_source.m_u64Version);
    check(parseJsonStrict(applyCommandForTest(fixture.engine, dumpJson(jsStaleInput)),
                          "ai task stale input")
              .value("code", "") == "ai_stale",
          "输入：源包已变化返回 stale");
    check(fixture.engine
                  .aiGetTask(fixture.m_strProject,
                             jsStaleInput["task_id"].get<std::string>())
                  .m_nStatus == 404,
          "输入：stale 不创建任务");

    // 配置 revision 变化后，同 key/同 intent 的旧命令仍返回既有回执。
    const EngineResult configNext = fixture.engine.aiOpenAiConfigPut(
        fixture.m_strAdmin, fixture.m_strSession, configPutBody(1), "idem-config-next");
    check(configNext.m_nStatus == 200 &&
              configNext.m_jsBody.value("revision", uint64_t{0}) == 2,
          "回执：配置 revision 已变化");
    const Json jsReplayAfterConfig = parseJsonStrict(
        applyCommandForTest(fixture.engine, dumpJson(jsCommand)), "ai task receipt replay");
    check(jsReplayAfterConfig.value("ok", false) &&
              jsReplayAfterConfig["response"].value("replayed", false) &&
              jsReplayAfterConfig["response"].value("revision", uint64_t{0}) == 1,
          "回执：配置变化后仍按既有回执重放");

    fixture.engine.stop();
    std::filesystem::remove_all(pathRoot, ecRemove);
}

Json admissionBody(const ServerFixture &fixture) {
    return Json{{"package_id", fixture.m_input.m_strPackage},
                {"source_version", 3},
                {"source_manifest_digest",
                 manifestDigestOf(fixture.m_input.annotationManifest())},
                {"episode_index", fixture.m_input.m_u64Episode},
                {"task_kind", "ANNOTATION_CANDIDATE"},
                {"start_us", 0},
                {"end_us", 9000000},
                {"modalities", Json::array({"image", "state"})},
                {"config_revision", fixture.m_u64ConfigRevision},
                {"outbound_consent", true}};
}

Json qcAdmissionBody(const ServerFixture &fixture) {
    return Json{{"package_id", fixture.m_input.m_strPackage},
                {"source_version", 3},
                {"source_manifest_digest",
                 manifestDigestOf(fixture.m_input.annotationManifest())},
                {"episode_index", fixture.m_input.m_u64Episode},
                {"task_kind", "QC_ADVISORY"},
                {"start_us", 0},
                {"end_us", 9000000},
                {"modalities", Json::array({"image", "state"})},
                {"config_revision", fixture.m_u64ConfigRevision},
                {"outbound_consent", true}};
}

void testAdmissionMethod() {
    const fs::path pathRoot = std::filesystem::path("/tmp/opencode") /
                              ("sp-ai-tasks-admission-" + std::to_string(static_cast<long long>(
                                                            ::getpid())));
    std::error_code ecRemove;
    std::filesystem::remove_all(pathRoot, ecRemove);
    ServerFixture fixture(pathRoot);
    fixture.start();
    fixture.clearAnnotationBase();
    const Json jsBody = admissionBody(fixture);
    const EngineResult disabled = fixture.engine.aiCreateTaskAdmission(
        fixture.m_strProject, jsBody, fixture.m_strAdmin, fixture.m_strSession,
        "idem-admission-disabled");
    check(disabled.m_nStatus == 409 &&
              disabled.m_jsBody["error"].value("code", std::string()) == "ai_disabled",
          "准入：默认能力关闭返回 409 ai_disabled");
    check(fixture.engine.enableAiAdmissionForTest(fixture.m_strProject),
          "准入：临时项目开启 provisional 闸门");
    check(!fixture.engine.aiCapability(fixture.m_strProject)
               .m_jsBody.value("enabled", true),
          "准入：闸门开启后 capability 仍 disabled");
    const EngineResult admitted = fixture.engine.aiCreateTaskAdmission(
        fixture.m_strProject, jsBody, fixture.m_strAdmin, fixture.m_strSession,
        "idem-admission-1");
    check(admitted.m_nStatus == 201 &&
              admitted.m_jsBody.value("admission", "") == "provisional_fixture" &&
              !admitted.m_jsBody.value("execution_supported", true) &&
              !admitted.m_jsBody.value("task_id", "").empty(),
          "准入：prepareAiTaskInput 通过本地 Blob/chunk 生成任务回执");
    const std::string strTaskId = admitted.m_jsBody.value("task_id", "");
    check(fixture.engine.aiGetTask(fixture.m_strProject, strTaskId).m_nStatus == 200,
          "准入：回执任务可 GET");
    const EngineResult replay = fixture.engine.aiCreateTaskAdmission(
        fixture.m_strProject, jsBody, fixture.m_strAdmin, fixture.m_strSession,
        "idem-admission-1");
    check(replay.m_nStatus == 201 &&
              replay.m_jsBody.value("replayed", false) &&
              replay.m_jsBody.value("task_id", "") == strTaskId,
          "准入：同 actor/project/key 回放既有回执");
    Json jsChangedIntent = jsBody;
    jsChangedIntent["modalities"] = Json::array({"image", "state", "text"});
    const EngineResult changedIntent = fixture.engine.aiCreateTaskAdmission(
        fixture.m_strProject, jsChangedIntent, fixture.m_strAdmin, fixture.m_strSession,
        "idem-admission-1");
    check(changedIntent.m_nStatus == 409,
          "准入：同 key 异 intent 冲突");
    const EngineResult configNext = fixture.engine.aiOpenAiConfigPut(
        fixture.m_strAdmin, fixture.m_strSession, configPutBody(1), "idem-admission-config");
    check(configNext.m_nStatus == 200, "准入：配置 revision 已推进");
    const EngineResult replayAfterConfig = fixture.engine.aiCreateTaskAdmission(
        fixture.m_strProject, jsBody, fixture.m_strAdmin, fixture.m_strSession,
        "idem-admission-1");
    check(replayAfterConfig.m_nStatus == 201 &&
              replayAfterConfig.m_jsBody.value("replayed", false) &&
              replayAfterConfig.m_jsBody.value("task_id", "") == strTaskId,
          "准入：配置变化后仍按既有回执重放");
    Json jsNoConsent = jsBody;
    jsNoConsent["outbound_consent"] = false;
    const EngineResult noConsent = fixture.engine.aiCreateTaskAdmission(
        fixture.m_strProject, jsNoConsent, fixture.m_strAdmin, fixture.m_strSession,
        "idem-admission-consent");
    check(noConsent.m_nStatus == 400, "准入：未同意外发被拒绝");
    fixture.engine.stop();
    std::filesystem::remove_all(pathRoot, ecRemove);
}

struct RawHttpResponse {
    int m_nStatus = 0;
    std::string m_strBody;
};

int connectLoopback(int nPort) {
    for (int nTry = 0; nTry < 200; ++nTry) {
        const int nFd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (nFd < 0) return -1;
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<uint16_t>(nPort));
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (::connect(nFd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0) {
            return nFd;
        }
        ::close(nFd);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return -1;
}

RawHttpResponse httpRequest(int nPort, const std::string &strMethod,
                            const std::string &strPath, const std::string &strToken,
                            const std::string &strIdempotencyKey,
                            const std::string &strBody,
                            const std::vector<std::pair<std::string, std::string>> &vHeaders = {}) {
    RawHttpResponse response;
    const int nFd = connectLoopback(nPort);
    if (nFd < 0) return response;
    std::string strRequest = strMethod + " " + strPath + " HTTP/1.1\r\n";
    strRequest += "Host: 127.0.0.1\r\n";
    if (!strToken.empty()) strRequest += "Authorization: Bearer " + strToken + "\r\n";
    strRequest += "Connection: close\r\n";
    if (!strIdempotencyKey.empty()) {
        strRequest += "Idempotency-Key: " + strIdempotencyKey + "\r\n";
    }
    for (const auto &[strName, strValue] : vHeaders) {
        strRequest += strName + ": " + strValue + "\r\n";
    }
    if (!strBody.empty()) {
        strRequest += "Content-Type: application/json\r\n";
        strRequest += "Content-Length: " + std::to_string(strBody.size()) + "\r\n";
    }
    strRequest += "\r\n";
    strRequest += strBody;
    size_t nSent = 0;
    while (nSent < strRequest.size()) {
        const ssize_t nWrite = ::send(nFd, strRequest.data() + nSent,
                                      strRequest.size() - nSent, 0);
        if (nWrite <= 0) {
            ::close(nFd);
            return response;
        }
        nSent += static_cast<size_t>(nWrite);
    }
    std::string strRaw;
    char arrBuffer[4096];
    for (;;) {
        const ssize_t nRead = ::recv(nFd, arrBuffer, sizeof(arrBuffer), 0);
        if (nRead <= 0) break;
        strRaw.append(arrBuffer, static_cast<size_t>(nRead));
    }
    ::close(nFd);
    const size_t nStatusEnd = strRaw.find(' ');
    if (nStatusEnd != std::string::npos) {
        response.m_nStatus = std::atoi(strRaw.c_str() + nStatusEnd + 1);
    }
    const size_t nBody = strRaw.find("\r\n\r\n");
    if (nBody != std::string::npos) response.m_strBody = strRaw.substr(nBody + 4);
    return response;
}

Json makeEvidenceManifest(const ServerFixture &fixture, const std::string &strTaskId,
                          ai::AiTaskKind eKind, const ai::AiTaskInput *pQcInput) {
    const std::string strEpisodeId =
        std::to_string(pQcInput != nullptr ? pQcInput->m_u64EpisodeIndex
                                           : fixture.m_input.m_u64Episode);
    const std::string strSourceManifest =
        manifestDigestOf(fixture.m_input.annotationManifest());
    return Json{
        {"schema_version", 1},
        {"task_id", strTaskId},
        {"task_kind", ai::aiTaskKindCode(eKind)},
        {"prompt_task_kind",
         eKind == ai::AiTaskKind::kQcAdvisory ? "QC_SEGMENT_REVIEW"
                                              : "ANNOTATION_CANDIDATE"},
        {"episode_id", strEpisodeId},
        {"window", Json{{"start_us", 0}, {"end_us", 9000000}}},
        {"source",
         Json{{"package_id", fixture.m_input.m_strPackage},
              {"version", 3},
              {"manifest_digest", strSourceManifest}}},
        {"preview",
         Json{{"package_id", fixture.m_input.m_strPreviewPackage},
              {"version", fixture.m_input.m_u64PreviewVersion},
              {"manifest_digest", fixture.m_input.previewManifestDigest()}}},
        {"preview_index",
         Json{{"blob_id", fixture.m_input.m_strPreviewIndexBlobId},
              {"sha256", fixture.m_input.previewIndexSha(9000000)}}},
        {"camera",
         Json{{"camera_key", "front"},
              {"preview_blob_id", idOf('1')},
              {"preview_sha256", digestOf('1')}}},
        {"frame_count", 1},
        {"frames",
         Json::array({Json{{"evidence_id", idOf('8')},
                           {"part_ordinal", 1},
                           {"source_frame_index", 10},
                           {"source_time_us", 1000000},
                           {"media_pts_us", 1000000},
                           {"jpeg_sha256", digestOf('3')},
                           {"width", 8},
                           {"height", 8}}})},
        {"extractor_version", "ai-materializer@1.0.0"}};
}

void testIsolatedClaimScopedBlobHttp() {
    const fs::path pathRoot = std::filesystem::path("/tmp/opencode") /
                              ("sp-ai-isolated-http-" + std::to_string(
                                                           static_cast<long long>(::getpid())));
    std::error_code ecRemove;
    std::filesystem::remove_all(pathRoot, ecRemove);
    ServerFixture fixture(pathRoot);
    fixture.start();
    const std::string strWorker = "worker-iso";
    (void)applyCommandForTest(
        fixture.engine, cmd::encodeCreateWebUser(strWorker, strWorker, strWorker,
                                                 "unused-hash", "Worker",
                                                 fixture.m_i64Now - 1000,
                                                 /*bAdmin=*/false));
    WebUserProjectRecord grant;
    grant.m_strUserId = strWorker;
    grant.m_strProjectId = fixture.m_strProject;
    grant.m_bCanWrite = true;
    check(fixture.meta().putGeneric(MetaState::cfMeta(),
                                    keyUserProject(strWorker, fixture.m_strProject),
                                    encodeUserProject(grant)),
          "隔离 HTTP：worker 账户 data.convert");
    const std::string strSessionA = "iso-session-a";
    const std::string strSessionB = "iso-session-b";
    fixture.seedBearerSession(fixture.m_strProject, strWorker, strSessionA);
    fixture.seedBearerSession(fixture.m_strProject, strWorker, strSessionB);
    const EngineResult registered = fixture.engine.aiRegisterWorker(
        fixture.m_strAdmin, fixture.m_strSession,
        Json{{"user_id", strWorker},
             {"project_id", fixture.m_strProject},
             {"enabled", true}},
        "idem-iso-worker");
    check(registered.m_nStatus == 201, "隔离 HTTP：登记专用 worker");
    check(fixture.engine.enableAiIsolatedExecutionForTest(fixture.m_strProject),
          "隔离 HTTP：开启隔离闸门");

    const std::string strCameraBlob = idOf('8');
    fixture.storeBlob(strCameraBlob, "camera-bytes");
    const std::string strTaskId = idOf('7');
    const std::string strWindowId = ai::aiWindowId(strTaskId, "7", 0, 5000000);
    ai::AiTaskCreateCommand command;
    command.m_strProjectId = fixture.m_strProject;
    command.m_strTaskId = strTaskId;
    command.m_strWindowId = strWindowId;
    command.m_strCreatedBy = fixture.m_strAdmin;
    command.m_i64CreatedAtMs = fixture.m_i64Now;
    command.m_eKind = ai::AiTaskKind::kAnnotationCandidate;
    command.m_source = ai::AiSourceRef{
        fixture.m_input.m_strPackage, 3,
        manifestDigestOf(fixture.m_input.annotationManifest())};
    command.m_strInputManifestDigest = digestOf('1');
    command.m_strPreviewPackageId = fixture.m_input.m_strPreviewPackage;
    command.m_u64PreviewVersion = fixture.m_input.m_u64PreviewVersion;
    command.m_strPreviewManifestDigest = fixture.m_input.previewManifestDigest();
    command.m_strEpisodeId = "7";
    command.m_u64EpisodeDurationUs = 9000000;
    command.m_u64StartUs = 0;
    command.m_u64EndUs = 5000000;
    command.m_target.m_eKind = ai::AiTaskKind::kAnnotationCandidate;
    command.m_target.m_annotation.m_u64LabelRevision = 5;
    command.m_strModelProfileId = "openai-config";
    command.m_u64ModelProfileRevision = fixture.m_u64ConfigRevision;
    command.m_strPromptId = "ai-default";
    command.m_u64PromptRevision = 1;
    command.m_strServiceConfigDigest = fixture.m_strConfigDigest;
    command.m_strRequestParametersDigest = digestOf('2');
    command.m_strConsentDigest = digestOf('3');
    ai::AiFrozenExecutionDescriptor descriptor;
    descriptor.m_strTaskId = strTaskId;
    descriptor.m_strWindowId = strWindowId;
    descriptor.m_eKind = ai::AiTaskKind::kAnnotationCandidate;
    descriptor.m_strEpisodeId = "7";
    descriptor.m_u64StartUs = 0;
    descriptor.m_u64EndUs = 5000000;
    descriptor.m_source = command.m_source;
    descriptor.m_preview = ai::AiFrozenPreviewRef{
        command.m_strPreviewPackageId, command.m_u64PreviewVersion,
        command.m_strPreviewManifestDigest};
    descriptor.m_u64PreviewSourceVersion = 1;
    descriptor.m_previewIndex = ai::AiFrozenPreviewIndexRef{
        fixture.m_input.m_strPreviewIndexBlobId,
        fixture.m_input.previewIndexSha(9000000)};
    descriptor.m_camera = ai::AiFrozenCameraRef{
        "cam_d435", strCameraBlob, sha256Hex("camera-bytes")};
    descriptor.m_strInputManifestDigest = command.m_strInputManifestDigest;
    descriptor.m_strWorkspaceRawDigest = fixture.m_input.rawDigest();
    descriptor.m_model = ai::AiFrozenModelProfile{
        "openai_response", "json_schema", ai::kOpenAiCanonicalBaseUrl, "gpt-4o",
        "gpt-4o", 1024, std::nullopt, "max_tokens"};
    descriptor.m_vIntervalLabelIds = {idOf('9')};
    descriptor.m_vLabelNames = {{idOf('9'), "抓取"}};
    descriptor.m_vArms = {"left"};
    command.m_optFrozenDescriptor = descriptor;
    ai::MetaStateAiTaskStoreIo storeIo(fixture.meta());
    check(ai::createAiTask(storeIo, command).m_eStatus == ai::AiStoreStatus::kApplied,
          "隔离 HTTP：带冻结描述符的任务创建");
    fixture.clearAnnotationBase();
    const ai::AiTaskInputResult input = fixture.annotationInput();
    check(input.m_eStatus == ai::AiTaskInputStatus::kOk,
          "隔离 HTTP：输入读取成功（" + input.m_strCode + "）");
    Json jsEvidence =
        makeEvidenceManifest(fixture, strTaskId, ai::AiTaskKind::kAnnotationCandidate,
                             &input.m_input);
    jsEvidence["window"]["end_us"] = 5000000;
    jsEvidence["camera"] = Json{{"camera_key", "cam_d435"},
                                {"preview_blob_id", strCameraBlob},
                                {"preview_sha256", sha256Hex("camera-bytes")}};
    fixture.engine.stop();

    sp::Config config = fixture.m_config;
    config.m_nPort = pickFreeLoopbackPort();
    sp::ApiService api(config);
    std::string strError;
    check(api.startEngine(strError), "隔离 HTTP：ApiService 启动 " + strError);
    sp::Router router = api.buildRouter();
    sp::Server server(config, std::move(router), api, &api.store());
    server.start();
    std::thread threadServer([&server]() { server.run(); });

    const Json jsClaimBody = Json{{"schema_version", 2}};
    const RawHttpResponse claim = httpRequest(
        config.m_nPort, "POST", "/v1/ai-tasks/" + strTaskId + "/claim", strSessionA,
        "", dumpJson(jsClaimBody));
    Json jsClaim;
    try {
        jsClaim = parseJsonStrict(claim.m_strBody, "claim v2");
    } catch (const std::exception &) {
    }
    const std::string strToken = jsClaim.value("lease_token", std::string());
    check(claim.m_nStatus == 200 && jsClaim.value("schema_version", 0) == 2 &&
              jsClaim.value("replayed", true) == false &&
              jsClaim.value("state", std::string()) == "RUNNING" &&
              strToken.size() == 64 &&
              jsClaim.contains("execution") &&
              jsClaim["execution"].value("task_id", std::string()) == strTaskId,
          "隔离 HTTP：v2 领取返回冻结描述符与一次性 token");
    const std::vector<std::pair<std::string, std::string>> vAiHeaders = {
        {"X-AI-Task-ID", strTaskId}, {"X-AI-Lease-Token", strToken}};
    const RawHttpResponse blobOk = httpRequest(
        config.m_nPort, "GET", "/v1/blobs/" + fixture.m_input.m_strPreviewIndexBlobId,
        strSessionA, "", "", vAiHeaders);
    check(blobOk.m_nStatus == 200, "隔离 HTTP：本会话可读冻结索引 Blob");
    const RawHttpResponse blobHead = httpRequest(
        config.m_nPort, "HEAD", "/v1/blobs/" + strCameraBlob, strSessionA, "", "",
        vAiHeaders);
    check(blobHead.m_nStatus == 200, "隔离 HTTP：本会话可 HEAD 冻结相机 Blob");
    const RawHttpResponse blobWrongSession = httpRequest(
        config.m_nPort, "GET", "/v1/blobs/" + fixture.m_input.m_strPreviewIndexBlobId,
        strSessionB, "", "", vAiHeaders);
    check(blobWrongSession.m_nStatus == 403,
          "隔离 HTTP：同一用户另一会话读取被拒绝");
    const RawHttpResponse blobWrongBlob = httpRequest(
        config.m_nPort, "GET", "/v1/blobs/" + idOf('2'), strSessionA, "", "",
        vAiHeaders);
    check(blobWrongBlob.m_nStatus == 403, "隔离 HTTP：范围外 Blob 被拒绝");
    const RawHttpResponse claimAgain = httpRequest(
        config.m_nPort, "POST", "/v1/ai-tasks/" + strTaskId + "/claim", strSessionA,
        "", dumpJson(jsClaimBody));
    check(claimAgain.m_nStatus == 409 &&
              claimAgain.m_strBody.find("lease_token") == std::string::npos,
          "隔离 HTTP：重复领取拒绝且不再返回 token");

    const std::string strLeaseDigest = sha256Hex(strToken);
    Json jsBegin = {{"attempt", 1},
                    {"lease_digest", strLeaseDigest},
                    {"call_key", idOf('4')},
                    {"request_digest", digestOf('5')},
                    {"evidence_digest", jsonDigest(jsEvidence)},
                    {"evidence_manifest", jsEvidence}};
    const RawHttpResponse beginWrongSession = httpRequest(
        config.m_nPort, "POST",
        "/v1/ai-tasks/" + strTaskId + "/windows/" + strWindowId + "/begin-call",
        strSessionB, "", dumpJson(jsBegin));
    check(beginWrongSession.m_nStatus == 403,
          "隔离 HTTP：错误会话 begin-call 被拒绝");
    const RawHttpResponse beginOk = httpRequest(
        config.m_nPort, "POST",
        "/v1/ai-tasks/" + strTaskId + "/windows/" + strWindowId + "/begin-call",
        strSessionA, "", dumpJson(jsBegin));
    check(beginOk.m_nStatus == 200, "隔离 HTTP：正确会话 begin-call 放行一次");
    Json jsResult = {{"attempt", 1},
                     {"lease_digest", strLeaseDigest},
                     {"call_key", idOf('4')},
                     {"outcome", "INVALID"},
                     {"error_code", "ai_invalid_result"}};
    const RawHttpResponse resultWrongSession = httpRequest(
        config.m_nPort, "POST",
        "/v1/ai-tasks/" + strTaskId + "/windows/" + strWindowId + "/result",
        strSessionB, "", dumpJson(jsResult));
    check(resultWrongSession.m_nStatus == 403,
          "隔离 HTTP：错误会话 result 被拒绝");
    const RawHttpResponse resultOk = httpRequest(
        config.m_nPort, "POST",
        "/v1/ai-tasks/" + strTaskId + "/windows/" + strWindowId + "/result",
        strSessionA, "", dumpJson(jsResult));
    check(resultOk.m_nStatus != 403,
          "隔离 HTTP：正确会话 result 通过会话校验（状态 " +
              std::to_string(resultOk.m_nStatus) + "）");

    server.stop();
    threadServer.join();
    std::filesystem::remove_all(pathRoot, ecRemove);
}

void testFrozenPreviewRebindClaim() {
    const fs::path pathRoot = std::filesystem::path("/tmp/opencode") /
                              ("sp-ai-rebind-claim-" + std::to_string(
                                                          static_cast<long long>(::getpid())));
    std::error_code ecRemove;
    std::filesystem::remove_all(pathRoot, ecRemove);
    ServerFixture fixture(pathRoot);
    fixture.start();
    const std::string strWorker = "worker-rebind";
    (void)applyCommandForTest(
        fixture.engine, cmd::encodeCreateWebUser(strWorker, strWorker, strWorker,
                                                 "unused-hash", "Worker",
                                                 fixture.m_i64Now - 1000,
                                                 /*bAdmin=*/false));
    WebUserProjectRecord grant;
    grant.m_strUserId = strWorker;
    grant.m_strProjectId = fixture.m_strProject;
    grant.m_bCanWrite = true;
    check(fixture.meta().putGeneric(MetaState::cfMeta(),
                                    keyUserProject(strWorker, fixture.m_strProject),
                                    encodeUserProject(grant)),
          "预览重绑：worker 账户");
    const std::string strSession = "rebind-session";
    fixture.seedBearerSession(fixture.m_strProject, strWorker, strSession);
    check(fixture.engine
                  .aiRegisterWorker(fixture.m_strAdmin, fixture.m_strSession,
                                    Json{{"user_id", strWorker},
                                         {"project_id", fixture.m_strProject},
                                         {"enabled", true}},
                                    "idem-rebind-worker")
                  .m_nStatus == 201,
          "预览重绑：登记专用 worker");
    check(fixture.engine.enableAiIsolatedExecutionForTest(fixture.m_strProject),
          "预览重绑：开启隔离执行");

    const std::string strCameraBlob = idOf('8');
    fixture.storeBlob(strCameraBlob, "camera-bytes");
    auto createTask = [&](const std::string &strTaskId, bool bFrozen) {
        const std::string strWindowId = ai::aiWindowId(strTaskId, "7", 0, 5000000);
        ai::AiTaskCreateCommand command;
        command.m_strProjectId = fixture.m_strProject;
        command.m_strTaskId = strTaskId;
        command.m_strWindowId = strWindowId;
        command.m_strCreatedBy = fixture.m_strAdmin;
        command.m_i64CreatedAtMs = fixture.m_i64Now;
        command.m_eKind = ai::AiTaskKind::kAnnotationCandidate;
        command.m_source = ai::AiSourceRef{
            fixture.m_input.m_strPackage, 3,
            manifestDigestOf(fixture.m_input.annotationManifest())};
        command.m_strInputManifestDigest = digestOf('1');
        command.m_strPreviewPackageId = fixture.m_input.m_strPreviewPackage;
        command.m_u64PreviewVersion = fixture.m_input.m_u64PreviewVersion;
        command.m_strPreviewManifestDigest = fixture.m_input.previewManifestDigest();
        command.m_strEpisodeId = "7";
        command.m_u64EpisodeDurationUs = 9000000;
        command.m_u64StartUs = 0;
        command.m_u64EndUs = 5000000;
        command.m_target.m_eKind = ai::AiTaskKind::kAnnotationCandidate;
        command.m_target.m_annotation.m_u64LabelRevision = 5;
        command.m_strModelProfileId = "openai-config";
        command.m_u64ModelProfileRevision = fixture.m_u64ConfigRevision;
        command.m_strPromptId = "ai-default";
        command.m_u64PromptRevision = 1;
        command.m_strServiceConfigDigest = fixture.m_strConfigDigest;
        command.m_strRequestParametersDigest = digestOf('2');
        command.m_strConsentDigest = digestOf('3');
        if (bFrozen) {
            ai::AiFrozenExecutionDescriptor descriptor;
            descriptor.m_strTaskId = strTaskId;
            descriptor.m_strWindowId = strWindowId;
            descriptor.m_eKind = ai::AiTaskKind::kAnnotationCandidate;
            descriptor.m_strEpisodeId = "7";
            descriptor.m_u64StartUs = 0;
            descriptor.m_u64EndUs = 5000000;
            descriptor.m_source = command.m_source;
            descriptor.m_preview = ai::AiFrozenPreviewRef{
                command.m_strPreviewPackageId, command.m_u64PreviewVersion,
                command.m_strPreviewManifestDigest};
            descriptor.m_u64PreviewSourceVersion = 1;
            descriptor.m_previewIndex = ai::AiFrozenPreviewIndexRef{
                fixture.m_input.m_strPreviewIndexBlobId,
                fixture.m_input.previewIndexSha(9000000)};
            descriptor.m_camera = ai::AiFrozenCameraRef{
                "cam_d435", strCameraBlob, sha256Hex("camera-bytes")};
            descriptor.m_strInputManifestDigest = command.m_strInputManifestDigest;
            descriptor.m_strWorkspaceRawDigest = fixture.m_input.rawDigest();
            descriptor.m_model = ai::AiFrozenModelProfile{
                "openai_response", "json_schema", ai::kOpenAiCanonicalBaseUrl, "gpt-4o",
                "gpt-4o", 1024, std::nullopt, "max_tokens"};
            descriptor.m_vIntervalLabelIds = {idOf('9')};
            descriptor.m_vLabelNames = {{idOf('9'), "抓取"}};
            descriptor.m_vArms = {"left"};
            command.m_optFrozenDescriptor = descriptor;
        }
        ai::MetaStateAiTaskStoreIo storeIo(fixture.meta());
        check(ai::createAiTask(storeIo, command).m_eStatus == ai::AiStoreStatus::kApplied,
              "预览重绑：创建任务 " + strTaskId);
    };

    auto claimBody = [&](const std::string &strTaskId, char cLease) {
        return Json{
            {"op", cmd::kAiTaskClaimV1},
            {"cv", cmd::kAiOpenAiCommandVersion},
            {"project_id", fixture.m_strProject},
            {"task_id", strTaskId},
            {"expected_attempt", 0},
            {"lease_digest", digestOf(cLease)},
            {"lease_expires_ms", static_cast<uint64_t>(fixture.m_i64Now + 60000)},
            {"worker_authorization",
             Json{{"project_id", fixture.m_strProject},
                  {"user_id", strWorker},
                  {"session_digest", sp::tokenDigest(strSession)},
                  {"permission", "ai.execute"},
                  {"now_ms", fixture.m_i64Now}}}};
    };

    const std::string strFrozenTask = idOf('7');
    createTask(strFrozenTask, true);
    const Json jsClaim = parseJsonStrict(
        applyCommandForTest(fixture.engine, dumpJson(claimBody(strFrozenTask, '4'))),
        "rebind claim baseline");
    check(jsClaim.value("ok", false) &&
              jsClaim["response"].value("state", std::string()) == "RUNNING",
          "预览重绑：重绑前冻结任务可领取 " + dumpJson(jsClaim));

    const std::string strQueuedTask = idOf('6');
    createTask(strQueuedTask, true);
    const std::string strLegacyTask = idOf('5');
    createTask(strLegacyTask, false);

    // 把工作区重绑到一份新的不可变预览；旧预览冻结的新任务仍是 QUEUED。
    const std::string strPreview2 = "pkg-preview-2";
    const std::string strIndexBlob2 = idOf('d');
    seedPackage(fixture.meta(), fixture.m_strProject, strPreview2, 6);
    seedVersion(fixture.meta(), strPreview2, 6, "PUBLISHED",
                manifestWithEntries({Json{{"path", "previews/index.json"},
                                          {"role", "auxiliary"},
                                          {"blob_id", strIndexBlob2}}}),
                strPreview2, 5, 6);
    seedObject(fixture.meta(), fixture.m_strProject, strIndexBlob2,
               sha256Hex("preview-2-index"));
    seedWorkspace(fixture.meta(), fixture.m_strProject, fixture.m_input.m_strPackage,
                  fixture.m_input.m_u64WorkspaceSourceVersion, fixture.m_input.rawDigest(),
                  strPreview2, 6, strIndexBlob2);

    const Json jsStale = parseJsonStrict(
        applyCommandForTest(fixture.engine, dumpJson(claimBody(strQueuedTask, '3'))),
        "rebind claim stale");
    check(!jsStale.value("ok", true) && jsStale.value("code", std::string()) == "ai_stale",
          "预览重绑：旧预览冻结任务的新领取返回 ai_stale " + dumpJson(jsStale));
    check(fixture.engine.aiGetTask(fixture.m_strProject, strQueuedTask)
                  .m_jsBody.value("state", std::string()) == "QUEUED",
          "预览重绑：被拒绝的领取不改任务状态");

    // 历史命令重放：已领取的任务不因重绑后的工作区预览被重新判为过期。
    const Json jsReplayed = parseJsonStrict(
        applyCommandForTest(fixture.engine, dumpJson(claimBody(strFrozenTask, '4'))),
        "rebind claim replay");
    check(jsReplayed.value("ok", false) &&
              jsReplayed["response"].value("replayed", false),
          "预览重绑：历史领取命令重放不被新预览误判 " + dumpJson(jsReplayed));

    // 描述符less 的历史任务不受新规则影响。
    const Json jsLegacy = parseJsonStrict(
        applyCommandForTest(fixture.engine, dumpJson(claimBody(strLegacyTask, '2'))),
        "rebind claim legacy");
    check(jsLegacy.value("ok", false),
          "预览重绑：无描述符历史任务保持可领取 " + dumpJson(jsLegacy));

    // 重绑回原预览后，冻结任务恢复可领取。
    seedWorkspace(fixture.meta(), fixture.m_strProject, fixture.m_input.m_strPackage,
                  fixture.m_input.m_u64WorkspaceSourceVersion, fixture.m_input.rawDigest(),
                  fixture.m_input.m_strPreviewPackage, fixture.m_input.m_u64PreviewVersion,
                  fixture.m_input.m_strPreviewIndexBlobId);
    const Json jsRestored = parseJsonStrict(
        applyCommandForTest(fixture.engine, dumpJson(claimBody(strQueuedTask, '1'))),
        "rebind claim restored");
    check(jsRestored.value("ok", false) &&
              jsRestored["response"].value("state", std::string()) == "RUNNING",
          "预览重绑：恢复当前预览后冻结任务可领取 " + dumpJson(jsRestored));

    fixture.engine.stop();
    std::filesystem::remove_all(pathRoot, ecRemove);
}

void testAdmissionOverHttp() {
    const fs::path pathRoot = std::filesystem::path("/tmp/opencode") /
                              ("sp-ai-tasks-http-" + std::to_string(static_cast<long long>(
                                                        ::getpid())));
    std::error_code ecRemove;
    std::filesystem::remove_all(pathRoot, ecRemove);
    ServerFixture fixture(pathRoot);
    fixture.start();
    fixture.clearAnnotationBase();
    const std::string strPlainToken = "ai-admission-bearer-token";
    const std::string strOrdinaryToken = "ai-ordinary-bearer-token";
    const std::string strCrossToken = "ai-cross-project-bearer-token";
    fixture.seedBearerAdmin(strPlainToken);
    fixture.seedBearerSession(fixture.m_strProject, fixture.m_strAdmin, strOrdinaryToken);
    check(fixture.engine.registerAiWorkerForTest(
              fixture.m_strProject, fixture.m_strAdmin, sp::tokenDigest(strPlainToken)),
          "HTTP 准入：登记专用 worker 会话");
    check(fixture.engine.enableAiAdmissionForTest(fixture.m_strProject),
          "HTTP 准入：开启 provisional 闸门");
    check(fixture.meta().putProject("project-b",
                                    dumpJson({{"project_id", "project-b"},
                                              {"project_name", "Other Project"}})),
          "HTTP 准入：第二项目");
    check(fixture.engine.enableAiAdmissionForTest("project-b"),
          "HTTP 准入：第二项目闸门");
    check(fixture.engine.registerAiWorkerForTest(
              "project-b", fixture.m_strAdmin, sp::tokenDigest(strCrossToken)),
          "HTTP 准入：第二项目 worker");
    fixture.seedBearerSession("project-b", fixture.m_strAdmin, strCrossToken);
    const Json jsBody = admissionBody(fixture);
    fixture.engine.stop();

    sp::Config config = fixture.m_config;
    config.m_nPort = pickFreeLoopbackPort();
    sp::ApiService api(config);
    std::string strError;
    check(api.startEngine(strError), "HTTP 准入：ApiService 启动引擎 " + strError);
    sp::Router router = api.buildRouter();
    sp::Server server(config, std::move(router), api, &api.store());
    server.start();
    std::thread threadServer([&server]() { server.run(); });

    const RawHttpResponse response = httpRequest(
        config.m_nPort, "POST", "/v1/ai-tasks", strPlainToken, "idem-http-admission",
        dumpJson(jsBody));
    check(response.m_nStatus == 201 &&
              response.m_strBody.find("\"admission\":\"provisional_fixture\"") !=
                  std::string::npos &&
              response.m_strBody.find("\"execution_supported\":false") !=
                  std::string::npos,
          "HTTP 准入：POST 经真实 HTTP 生成任务回执");
    std::string strTaskId;
    std::string strWindowId;
    try {
        const Json jsAdmission = parseJsonStrict(response.m_strBody, "ai http admission");
        strTaskId = jsAdmission.value("task_id", std::string());
        strWindowId = jsAdmission.value("window_id", std::string());
    } catch (const std::exception &) {
    }
    check(!strTaskId.empty() && !strWindowId.empty(),
          "HTTP 准入：回执包含 task_id/window_id");
    const RawHttpResponse getResponse =
        httpRequest(config.m_nPort, "GET", "/v1/ai-tasks/" + strTaskId, strPlainToken,
                    std::string(), std::string());
    check(getResponse.m_nStatus == 200 &&
              getResponse.m_strBody.find("\"task_id\"") != std::string::npos &&
              getResponse.m_strBody.find("manifest_digest") == std::string::npos &&
              getResponse.m_strBody.find("consent_digest") == std::string::npos,
          "HTTP 准入：GET 返回安全任务摘要");

    const std::string strLeaseDigest = digestOf('a');
    const std::string strCallKey = idOf('c');
    const std::string strRequestDigest = digestOf('d');
    const int64_t i64LeaseExpires = currentEpochMs() + 300000;
    Json jsClaim = {{"expected_attempt", 0},
                    {"lease_digest", strLeaseDigest},
                    {"lease_expires_ms", i64LeaseExpires}};
    const RawHttpResponse ordinaryClaim = httpRequest(
        config.m_nPort, "POST", "/v1/ai-tasks/" + strTaskId + "/claim", strOrdinaryToken,
        std::string(), dumpJson(jsClaim));
    check(ordinaryClaim.m_nStatus == 501, "HTTP 执行：普通会话领取被关闭");
    const RawHttpResponse crossClaim = httpRequest(
        config.m_nPort, "POST", "/v1/ai-tasks/" + strTaskId + "/claim", strCrossToken,
        std::string(), dumpJson(jsClaim));
    check(crossClaim.m_nStatus == 404, "HTTP 执行：跨项目领取不可见");

    const RawHttpResponse claim = httpRequest(
        config.m_nPort, "POST", "/v1/ai-tasks/" + strTaskId + "/claim", strPlainToken,
        std::string(), dumpJson(jsClaim));
    check(claim.m_nStatus == 200 &&
              claim.m_strBody.find("\"attempt\":1") != std::string::npos &&
              claim.m_strBody.find("lease_digest") == std::string::npos,
          "HTTP 执行：专用 worker 领取成功且不泄露 lease digest");
    const RawHttpResponse claimReplay = httpRequest(
        config.m_nPort, "POST", "/v1/ai-tasks/" + strTaskId + "/claim", strPlainToken,
        std::string(), dumpJson(jsClaim));
    check(claimReplay.m_nStatus == 200 &&
              claimReplay.m_strBody.find("\"replayed\":true") != std::string::npos,
          "HTTP 执行：同身份领取按回执重放");

    const std::string strBeginPath =
        "/v1/ai-tasks/" + strTaskId + "/windows/" + strWindowId + "/begin-call";
    const Json jsEvidence =
        makeEvidenceManifest(fixture, strTaskId, ai::AiTaskKind::kAnnotationCandidate,
                             nullptr);
    const std::string strEvidenceDigest = jsonDigest(jsEvidence);
    Json jsBegin = {{"attempt", 1},
                    {"lease_digest", strLeaseDigest},
                    {"call_key", strCallKey},
                    {"request_digest", strRequestDigest},
                    {"evidence_digest", strEvidenceDigest},
                    {"evidence_manifest", jsEvidence}};
    Json jsBadTime = jsBegin;
    jsBadTime["evidence_manifest"]["frames"][0]["source_time_us"] = 9000000;
    jsBadTime["evidence_digest"] = jsonDigest(jsBadTime["evidence_manifest"]);
    check(httpRequest(config.m_nPort, "POST", strBeginPath, strPlainToken, std::string(),
                      dumpJson(jsBadTime))
                  .m_nStatus == 400,
          "HTTP 锚：窗口外帧时间被拒");
    Json jsBadPath = jsBegin;
    jsBadPath["evidence_manifest"]["camera"]["preview_blob_id"] = idOf('9');
    jsBadPath["evidence_digest"] = jsonDigest(jsBadPath["evidence_manifest"]);
    check(httpRequest(config.m_nPort, "POST", strBeginPath, strPlainToken, std::string(),
                      dumpJson(jsBadPath))
                  .m_nStatus == 409,
          "HTTP 锚：任意源路径被拒");
    Json jsBadDigest = jsBegin;
    jsBadDigest["evidence_digest"] = digestOf('0');
    check(httpRequest(config.m_nPort, "POST", strBeginPath, strPlainToken, std::string(),
                      dumpJson(jsBadDigest))
                  .m_nStatus == 400,
          "HTTP 锚：摘要不匹配被拒");
    const RawHttpResponse begin = httpRequest(config.m_nPort, "POST", strBeginPath,
                                              strPlainToken, std::string(),
                                              dumpJson(jsBegin));
    check(begin.m_nStatus == 200 &&
              begin.m_strBody.find("\"authorized\":true") != std::string::npos &&
              begin.m_strBody.find("\"call_number\":1") != std::string::npos &&
              begin.m_strBody.find("request_digest") == std::string::npos,
          "HTTP 执行：首次 begin-call 授权一次");
    const RawHttpResponse beginReplay = httpRequest(
        config.m_nPort, "POST", strBeginPath, strPlainToken, std::string(),
        dumpJson(jsBegin));
    check(beginReplay.m_nStatus == 200 &&
              beginReplay.m_strBody.find("\"authorized\":false") != std::string::npos &&
              beginReplay.m_strBody.find("\"replayed\":true") != std::string::npos,
          "HTTP 执行：重复 begin-call 返回 authorized=false");
    Json jsMismatchedAnchor = jsBegin;
    jsMismatchedAnchor["evidence_manifest"]["frames"][0]["jpeg_sha256"] = digestOf('4');
    jsMismatchedAnchor["evidence_digest"] =
        jsonDigest(jsMismatchedAnchor["evidence_manifest"]);
    check(httpRequest(config.m_nPort, "POST", strBeginPath, strPlainToken, std::string(),
                      dumpJson(jsMismatchedAnchor))
                  .m_nStatus == 409,
          "HTTP 锚：同 call key 异锚清单冲突");
    Json jsMisbound = jsBegin;
    jsMisbound["attempt"] = 2;
    const RawHttpResponse misbound = httpRequest(
        config.m_nPort, "POST", strBeginPath, strPlainToken, std::string(),
        dumpJson(jsMisbound));
    check(misbound.m_nStatus == 409, "HTTP 执行：错 attempt 的 begin-call 被拒");
    Json jsBudget = jsBegin;
    jsBudget["call_key"] = idOf('e');
    jsBudget["request_digest"] = digestOf('f');
    const RawHttpResponse budget = httpRequest(
        config.m_nPort, "POST", strBeginPath, strPlainToken, std::string(),
        dumpJson(jsBudget));
    check(budget.m_nStatus == 429, "HTTP 执行：第二次调用预算耗尽");

    const std::string strResultPath = "/v1/ai-tasks/" + strTaskId + "/windows/" +
                                      strWindowId + "/result";
    Json jsBadEvidence = {{"attempt", 1},
                          {"lease_digest", strLeaseDigest},
                          {"call_key", strCallKey},
                          {"outcome", "RETRYABLE"},
                          {"error_code", "arbitrary-provider-error"}};
    const RawHttpResponse badEvidence = httpRequest(
        config.m_nPort, "POST", strResultPath, strPlainToken, std::string(),
        dumpJson(jsBadEvidence));
    check(badEvidence.m_nStatus == 400, "HTTP 结果：非有限 error_code 被拒");
    Json jsOrdinaryResult = {{"attempt", 1},
                             {"lease_digest", strLeaseDigest},
                             {"call_key", strCallKey},
                             {"outcome", "RETRYABLE"},
                             {"error_code", "ai_unknown_cost"}};
    check(httpRequest(config.m_nPort, "POST", strResultPath, strOrdinaryToken,
                      std::string(), dumpJson(jsOrdinaryResult))
                  .m_nStatus == 501,
          "HTTP 结果：普通会话被关闭");
    check(httpRequest(config.m_nPort, "POST", strResultPath, strCrossToken, std::string(),
                      dumpJson(jsOrdinaryResult))
                  .m_nStatus == 404,
          "HTTP 结果：跨项目不可见");
    Json jsWrongAttempt = jsOrdinaryResult;
    jsWrongAttempt["attempt"] = 2;
    check(httpRequest(config.m_nPort, "POST", strResultPath, strPlainToken, std::string(),
                      dumpJson(jsWrongAttempt))
                  .m_nStatus == 409,
          "HTTP 结果：错 attempt 被拒");

    const RawHttpResponse failed = httpRequest(
        config.m_nPort, "POST", strResultPath, strPlainToken, std::string(),
        dumpJson(jsOrdinaryResult));
    check(failed.m_nStatus == 200 &&
              failed.m_strBody.find("\"task_state\":\"FAILED\"") !=
                  std::string::npos &&
              failed.m_strBody.find("\"window_state\":\"RETRYABLE\"") !=
                  std::string::npos &&
              failed.m_strBody.find("result_digest") == std::string::npos,
          "HTTP 结果：未知成本失败结果 + FAILED 终结");
    const RawHttpResponse failedReplay = httpRequest(
        config.m_nPort, "POST", strResultPath, strPlainToken, std::string(),
        dumpJson(jsOrdinaryResult));
    check(failedReplay.m_nStatus == 200 &&
              failedReplay.m_strBody.find("\"replayed\":true") != std::string::npos,
          "HTTP 结果：split finish 可重放");
    Json jsMismatch = jsOrdinaryResult;
    jsMismatch["outcome"] = "INVALID";
    jsMismatch["error_code"] = "ai_invalid_result";
    check(httpRequest(config.m_nPort, "POST", strResultPath, strPlainToken, std::string(),
                      dumpJson(jsMismatch))
                  .m_nStatus == 409,
          "HTTP 结果：同窗口异结果冲突");
    const RawHttpResponse finalGet = httpRequest(
        config.m_nPort, "GET", "/v1/ai-tasks/" + strTaskId, strPlainToken, std::string(),
        std::string());
    check(finalGet.m_nStatus == 200 &&
              finalGet.m_strBody.find("\"state\":\"FAILED\"") != std::string::npos &&
              finalGet.m_strBody.find("result_digest") == std::string::npos,
          "HTTP 结果：GET 显示 FAILED 且无结果摘要");

    // 第二个任务：真正成功的内联结果、原子终结、幂等重放与项目内 GET。
    const RawHttpResponse successAdmission = httpRequest(
        config.m_nPort, "POST", "/v1/ai-tasks", strPlainToken, "idem-http-success",
        dumpJson(jsBody));
    std::string strSuccessTaskId;
    std::string strSuccessWindowId;
    try {
        const Json jsAdmission =
            parseJsonStrict(successAdmission.m_strBody, "ai success admission");
        strSuccessTaskId = jsAdmission.value("task_id", std::string());
        strSuccessWindowId = jsAdmission.value("window_id", std::string());
    } catch (const std::exception &) {
    }
    check(successAdmission.m_nStatus == 201 && !strSuccessTaskId.empty() &&
              !strSuccessWindowId.empty(),
          "HTTP 成功：第二任务准入");
    const std::string strLease2 = digestOf('1');
    const std::string strCall2 = idOf('2');
    const std::string strRequest2 = digestOf('3');
    Json jsClaim2 = {{"expected_attempt", 0},
                     {"lease_digest", strLease2},
                     {"lease_expires_ms", currentEpochMs() + 300000}};
    check(httpRequest(config.m_nPort, "POST",
                      "/v1/ai-tasks/" + strSuccessTaskId + "/claim", strPlainToken,
                      std::string(), dumpJson(jsClaim2))
                  .m_nStatus == 200,
          "HTTP 成功：第二任务领取");
    const Json jsEvidence2 = makeEvidenceManifest(
        fixture, strSuccessTaskId, ai::AiTaskKind::kAnnotationCandidate, nullptr);
    const std::string strEvidence2 = jsonDigest(jsEvidence2);
    Json jsBegin2 = {{"attempt", 1},
                     {"lease_digest", strLease2},
                     {"call_key", strCall2},
                     {"request_digest", strRequest2},
                     {"evidence_digest", strEvidence2},
                     {"evidence_manifest", jsEvidence2}};
    check(httpRequest(config.m_nPort, "POST",
                      "/v1/ai-tasks/" + strSuccessTaskId + "/windows/" +
                          strSuccessWindowId + "/begin-call",
                      strPlainToken, std::string(), dumpJson(jsBegin2))
                  .m_nStatus == 200,
          "HTTP 成功：第二任务 begin-call");
    Json jsResult = {
        {"schema_version", 1},
        {"task_kind", "ANNOTATION_CANDIDATE"},
        {"episode_id", std::to_string(fixture.m_input.m_u64Episode)},
        {"window_id", strSuccessWindowId},
        {"items",
         Json::array({Json{{"kind", "interval"},
                           {"label_id", idOf('9')},
                           {"start_us", 1000000},
                           {"end_us", 2000000},
                           {"attrs", Json{{"arm", "left"}, {"object_id", nullptr}}},
                           {"evidence_ids", Json::array({idOf('8')})},
                           {"rationale", "fixture success"},
                           {"note", "fixture note caption"},
                           {"confidence", 0.5}}})},
        {"limitations", Json::array()}};
    Json jsSuccessBody = {{"attempt", 1},
                          {"lease_digest", strLease2},
                          {"call_key", strCall2},
                          {"outcome", "SUCCEEDED"},
                          {"request_digest", strRequest2},
                          {"evidence_digest", strEvidence2},
                          {"result", jsResult}};
    const std::string strSuccessResultPath =
        "/v1/ai-tasks/" + strSuccessTaskId + "/windows/" + strSuccessWindowId +
        "/result";
    const RawHttpResponse success = httpRequest(
        config.m_nPort, "POST", strSuccessResultPath, strPlainToken, std::string(),
        dumpJson(jsSuccessBody));
    check(success.m_nStatus == 200 &&
              success.m_strBody.find("\"task_state\":\"SUCCEEDED\"") !=
                  std::string::npos &&
              success.m_strBody.find("\"result_digest\"") != std::string::npos,
          "HTTP 成功：内联结果原子终结任务");
    const RawHttpResponse resultGet = httpRequest(
        config.m_nPort, "GET", "/v1/ai-tasks/" + strSuccessTaskId + "/result",
        strPlainToken, std::string(), std::string());
    check(resultGet.m_nStatus == 200 &&
              resultGet.m_strBody.find("\"applicable\":true") != std::string::npos &&
              resultGet.m_strBody.find("\"stale\":false") != std::string::npos &&
              resultGet.m_strBody.find("\"suggestion_id\"") != std::string::npos &&
              resultGet.m_strBody.find("\"locator\"") != std::string::npos &&
              resultGet.m_strBody.find("\"note\":\"fixture note caption\"") !=
                  std::string::npos,
          "HTTP 成功：GET result 返回稳定投影/证据定位/候选 note");
    const RawHttpResponse successReplay = httpRequest(
        config.m_nPort, "POST", strSuccessResultPath, strPlainToken, std::string(),
        dumpJson(jsSuccessBody));
    check(successReplay.m_nStatus == 200 &&
              successReplay.m_strBody.find("\"replayed\":true") != std::string::npos,
          "HTTP 成功：同结果重放不重复写历史");
    Json jsChangedResult = jsSuccessBody;
    jsChangedResult["result"]["items"][0]["label_id"] = idOf('7');
    check(httpRequest(config.m_nPort, "POST", strSuccessResultPath, strPlainToken,
                      std::string(), dumpJson(jsChangedResult))
                  .m_nStatus == 409,
          "HTTP 成功：同 call 异结果冲突");

    server.stop();
    threadServer.join();
    std::filesystem::remove_all(pathRoot, ecRemove);
}

void testQcCreate() {
    const fs::path pathRoot = std::filesystem::path("/tmp/opencode") /
                              ("sp-ai-tasks-qc-" + std::to_string(static_cast<long long>(
                                                       ::getpid())));
    std::error_code ecRemove;
    std::filesystem::remove_all(pathRoot, ecRemove);
    ServerFixture fixture(pathRoot);
    fixture.start();
    const ai::AiTaskInputResult inputResult = fixture.qcInput();
    check(inputResult.m_eStatus == ai::AiTaskInputStatus::kOk,
          "QC 创建：固定输入读取成功（" + inputResult.m_strCode + "）");
    const ai::AiPreviewIndexEvidence evidence = fixture.m_input.evidence(9000000);
    Json jsCommand = makeCreateCommand(
        fixture, ai::AiTaskKind::kQcAdvisory, "idem-task-qc",
        inputResult.m_input, evidence, "quality.review");
    const std::string strCreated = applyCommandForTest(fixture.engine, dumpJson(jsCommand));
    check(parseJsonStrict(strCreated, "ai qc create").value("ok", false),
          "QC 创建：quality.review 成功");
    const std::string strTaskId = jsCommand["task_id"].get<std::string>();
    ai::MetaStateAiTaskStoreIo io(*metaStateForTest(fixture.engine));
    const ai::AiPinReadResult qcPin = ai::getAiPin(
        io, fixture.m_strProject, inputResult.m_input.m_qcRef.m_strPackageId,
        inputResult.m_input.m_qcRef.m_u64Version);
    check(qcPin.m_bFound && qcPin.m_pin.m_vRefs.size() == 1 &&
              qcPin.m_pin.m_vRefs[0].m_strKind == "qc_target",
          "QC 创建：qc_ref 包/版本 pin");
    check(fixture.engine.aiGetTask(fixture.m_strProject, strTaskId)
              .m_jsBody.value("kind", "") == "QC_ADVISORY",
          "QC GET：类型正确");

    // QC 锚：当前 flow qc_ref 必须与冻结 target 逐项一致；变化即 stale。
    check(fixture.engine.enableAiAdmissionForTest(fixture.m_strProject) &&
              fixture.engine.registerAiWorkerForTest(fixture.m_strProject,
                                                     fixture.m_strAdmin,
                                                     fixture.m_strSession),
          "QC 锚：开启专用执行身份");
    const std::string strLease = digestOf('b');
    Json jsClaim = {{"expected_attempt", 0},
                    {"lease_digest", strLease},
                    {"lease_expires_ms", currentEpochMs() + 300000}};
    check(fixture.engine.aiClaimTask(fixture.m_strProject, strTaskId, jsClaim,
                                     fixture.m_strAdmin, fixture.m_strSession)
                  .m_nStatus == 200,
          "QC 锚：领取成功");
    const Json jsQcAnchor =
        makeEvidenceManifest(fixture, strTaskId, ai::AiTaskKind::kQcAdvisory,
                             &inputResult.m_input);
    Json jsBegin = {{"attempt", 1},
                    {"lease_digest", strLease},
                    {"call_key", idOf('c')},
                    {"request_digest", digestOf('d')},
                    {"evidence_digest", jsonDigest(jsQcAnchor)},
                    {"evidence_manifest", jsQcAnchor}};
    const std::string strQcWindow =
        fixture.engine.aiGetTask(fixture.m_strProject, strTaskId)
            .m_jsBody.value("window_id", "");
    const EngineResult qcBeginOk = fixture.engine.aiBeginWindowCall(
        fixture.m_strProject, strTaskId, strQcWindow, jsBegin, fixture.m_strAdmin,
        fixture.m_strSession);
    check(qcBeginOk.m_nStatus == 200 &&
              qcBeginOk.m_jsBody.value("authorized", false),
          "QC 成功：合法 begin-call 后仍保持结果关闭");
    Json jsQcSuccess = {{"attempt", 1},
                        {"lease_digest", strLease},
                        {"call_key", idOf('c')},
                        {"outcome", "SUCCEEDED"},
                        {"request_digest", digestOf('d')},
                        {"evidence_digest", jsonDigest(jsQcAnchor)},
                        {"result", Json::object()}};
    const EngineResult qcSuccess = fixture.engine.aiRecordWindowResult(
        fixture.m_strProject, strTaskId, strQcWindow, jsQcSuccess,
        fixture.m_strAdmin, fixture.m_strSession);
    check(qcSuccess.m_nStatus == 501 &&
              qcSuccess.m_jsBody["error"].value("code", std::string()) ==
                  "ai_result_semantics_unavailable",
          "QC 成功：显式保持 rc 结果关闭，不伪造 segment");

    const auto optFlow = fixture.meta().getGeneric(
        MetaState::cfMeta(),
        workflow::key(fixture.m_strProject, fixture.m_input.m_strPackage,
                      fixture.m_input.m_u64Episode));
    check(optFlow.has_value(), "QC 锚：读取当前 flow");
    Json jsChangedFlow = parseJsonStrict(*optFlow, "qc flow");
    jsChangedFlow["qc_ref"]["report_sha256"] = digestOf('8');
    (void)fixture.meta().putGeneric(
        MetaState::cfMeta(),
        workflow::key(fixture.m_strProject, fixture.m_input.m_strPackage,
                      fixture.m_input.m_u64Episode),
        dumpJson(jsChangedFlow));
    const EngineResult staleQc = fixture.engine.aiBeginWindowCall(
        fixture.m_strProject, strTaskId, fixture.engine.aiGetTask(
            fixture.m_strProject, strTaskId).m_jsBody.value("window_id", ""),
        jsBegin, fixture.m_strAdmin, fixture.m_strSession);
    check(staleQc.m_nStatus == 409 &&
              staleQc.m_jsBody["error"].value("code", std::string()) == "ai_stale",
          "QC 锚：当前 qc_ref 变化返回 stale");

    fixture.engine.stop();
    std::filesystem::remove_all(pathRoot, ecRemove);
}

void testDeleteRejectsPinnedAndExpiryReleases() {
    const fs::path pathRoot = std::filesystem::path("/tmp/opencode") /
                              ("sp-ai-tasks-expire-delete-" + std::to_string(
                                                                static_cast<long long>(
                                                                    ::getpid())));
    std::error_code ecRemove;
    std::filesystem::remove_all(pathRoot, ecRemove);
    ServerFixture fixture(pathRoot);
    fixture.start();
    fixture.clearAnnotationBase();
    const ai::AiTaskInputResult inputResult = fixture.annotationInput();
    check(inputResult.m_eStatus == ai::AiTaskInputStatus::kOk,
          "过期删除：固定输入读取成功");
    const ai::AiPreviewIndexEvidence evidence = fixture.m_input.evidence(9000000);
    Json jsCommand = makeCreateCommand(
        fixture, ai::AiTaskKind::kAnnotationCandidate, "idem-expire-delete",
        inputResult.m_input, evidence, "annotation.edit");
    check(parseJsonStrict(applyCommandForTest(fixture.engine, dumpJson(jsCommand)),
                          "expire delete create")
              .value("ok", false),
          "过期删除：创建 pinned 任务");
    const std::string strTaskId = jsCommand["task_id"].get<std::string>();
    ai::MetaStateAiTaskStoreIo io(*metaStateForTest(fixture.engine));
    const ai::AiTaskReadResult created = ai::getAiTask(io, fixture.m_strProject, strTaskId);
    check(created.m_bOk && created.m_bFound &&
              created.m_task.m_i64ExpiresAtMs > 0,
          "过期删除：读取冻结 deadline");

    const EngineResult pinnedDelete = fixture.engine.deleteVersion(
        fixture.m_strProject, fixture.m_input.m_strPackage, 3);
    check(pinnedDelete.m_nStatus == 409 &&
              pinnedDelete.m_jsBody["error"].value("code", std::string()) ==
                  "referenced_by_ai_task",
          "过期删除：source/preview 仍 pinned 时删除被拒");
    check(ai::getAiPin(io, fixture.m_strProject, fixture.m_input.m_strPackage, 3).m_bFound &&
              ai::getAiPin(io, fixture.m_strProject,
                           fixture.m_input.m_strPreviewPackage,
                           fixture.m_input.m_u64PreviewVersion)
                  .m_bFound,
          "过期删除：source/preview pin 都在");

    Json jsExpire = {{"op", cmd::kAiTaskExpireV1},
                     {"cv", cmd::kAiOpenAiCommandVersion},
                     {"project_id", fixture.m_strProject},
                     {"task_id", strTaskId},
                     {"expected_revision", created.m_task.m_u64Revision},
                     {"deadline_ms", created.m_task.m_i64ExpiresAtMs},
                     {"now_ms", created.m_task.m_i64ExpiresAtMs}};
    check(parseJsonStrict(applyCommandForTest(fixture.engine, dumpJson(jsExpire)),
                          "expire delete apply")
              .value("ok", false),
          "过期删除：确定性过期 applied");
    const ai::AiTaskReadResult expired =
        ai::getAiTask(io, fixture.m_strProject, strTaskId);
    check(expired.m_bOk && expired.m_task.m_eState == ai::AiTaskState::kExpired,
          "过期删除：GET 保留 EXPIRED 历史状态");
    check(!ai::getAiPin(io, fixture.m_strProject, fixture.m_input.m_strPackage, 3)
               .m_bFound &&
              !ai::getAiPin(io, fixture.m_strProject,
                            fixture.m_input.m_strPreviewPackage,
                            fixture.m_input.m_u64PreviewVersion)
                   .m_bFound,
          "过期删除：source/preview pin 已释放");
    check(fixture.meta().getGeneric(
              MetaState::cfMeta(),
              ai::aiTaskTombstoneKey(fixture.m_strProject, strTaskId))
              .has_value(),
          "过期删除：墓碑可读，区分历史与不存在");
    const std::string strRetriedCreate =
        applyCommandForTest(fixture.engine, dumpJson(jsCommand));
    check(strRetriedCreate.find("storage_failure") == std::string::npos &&
              !ai::getAiPin(io, fixture.m_strProject, fixture.m_input.m_strPackage, 3)
                   .m_bFound &&
              !ai::getAiPin(io, fixture.m_strProject,
                            fixture.m_input.m_strPreviewPackage,
                            fixture.m_input.m_u64PreviewVersion)
                   .m_bFound,
          "过期删除：旧创建/回执重试不重建任务 pin");

    check(fixture.engine.deleteVersion(fixture.m_strProject,
                                       fixture.m_input.m_strPackage, 3)
                  .m_nStatus == 204,
          "过期删除：释放后删除成功");
    const EngineResult resultGet = fixture.engine.aiGetTaskResult(
        fixture.m_strProject, strTaskId);
    check(resultGet.m_nStatus == 200 &&
              resultGet.m_jsBody.value("result", Json("x")).is_null() &&
              !resultGet.m_jsBody.value("applicable", true),
          "过期删除：无结果且不可应用");
    check(parseJsonStrict(applyCommandForTest(fixture.engine, dumpJson(jsExpire)),
                          "expire replay")
              .value("response", Json::object())
              .value("replayed", false),
          "过期删除：同 deadline 过期重放");
    check(!ai::getAiPin(io, fixture.m_strProject, fixture.m_input.m_strPackage, 3)
               .m_bFound,
          "过期删除：重放不重建 pin");

    fixture.engine.stop();
    std::filesystem::remove_all(pathRoot, ecRemove);
}

void testQcStaleResult() {
    const fs::path pathRoot = std::filesystem::path("/tmp/opencode") /
                              ("sp-ai-tasks-qc-stale-" + std::to_string(
                                                           static_cast<long long>(
                                                               ::getpid())));
    std::error_code ecRemove;
    std::filesystem::remove_all(pathRoot, ecRemove);
    ServerFixture fixture(pathRoot);
    fixture.start();
    const ai::AiTaskInputResult inputResult = fixture.qcInputWithSegments();
    check(inputResult.m_eStatus == ai::AiTaskInputStatus::kOk &&
              inputResult.m_input.m_vQcSegments.size() == 3,
          "QC stale：真实 annotation JSONL 冻结 3 个 segment");
    check(fixture.engine.enableAiAdmissionForTest(fixture.m_strProject) &&
              fixture.engine.registerAiWorkerForTest(
                  fixture.m_strProject, fixture.m_strAdmin, fixture.m_strSession),
          "QC stale：开启专用执行身份");
    const ai::AiPreviewIndexEvidence evidence = fixture.m_input.evidence(9000000);
    Json jsCommand = makeCreateCommand(
        fixture, ai::AiTaskKind::kQcAdvisory, "idem-qc-stale",
        inputResult.m_input, evidence, "quality.review");
    check(parseJsonStrict(applyCommandForTest(fixture.engine, dumpJson(jsCommand)),
                          "qc stale create")
              .value("ok", false),
          "QC stale：创建带冻结 segment 的任务");
    const std::string strTaskId = jsCommand["task_id"].get<std::string>();
    const std::string strWindowId = jsCommand["window_id"].get<std::string>();
    const std::string strLease = digestOf('6');
    Json jsClaim = {{"expected_attempt", 0},
                    {"lease_digest", strLease},
                    {"lease_expires_ms", currentEpochMs() + 300000}};
    check(fixture.engine.aiClaimTask(fixture.m_strProject, strTaskId, jsClaim,
                                     fixture.m_strAdmin, fixture.m_strSession)
                  .m_nStatus == 200,
          "QC stale：领取");
    const Json jsAnchor = makeEvidenceManifest(
        fixture, strTaskId, ai::AiTaskKind::kQcAdvisory, &inputResult.m_input);
    const std::string strEvidence = jsonDigest(jsAnchor);
    const std::string strCall = idOf('4');
    const std::string strRequest = digestOf('5');
    Json jsBegin = {{"attempt", 1},
                    {"lease_digest", strLease},
                    {"call_key", strCall},
                    {"request_digest", strRequest},
                    {"evidence_digest", strEvidence},
                    {"evidence_manifest", jsAnchor}};
    check(fixture.engine.aiBeginWindowCall(fixture.m_strProject, strTaskId, strWindowId,
                                           jsBegin, fixture.m_strAdmin,
                                           fixture.m_strSession)
                  .m_nStatus == 200,
          "QC stale：begin-call");
    Json jsResult = {
        {"schema_version", 2},
        {"task_kind", "QC_SEGMENT_REVIEW"},
        {"episode_id", std::to_string(fixture.m_input.m_u64Episode)},
        {"window_id", strWindowId},
        {"items",
         Json::array(
             {Json{{"event_id", idOf('a')},
                   {"status", "SUPPORTED"},
                   {"conclusion", "ok"},
                   {"evidence_ids", Json::array({idOf('8')})},
                   {"recommendation", nullptr},
                   {"confidence", 0.5}},
              Json{{"event_id", idOf('b')},
                   {"status", "PROBLEM"},
                   {"conclusion", "bad"},
                   {"evidence_ids", Json::array({idOf('8')})},
                   {"recommendation", "fix"},
                   {"confidence", 0.4}},
              Json{{"event_id", idOf('c')},
                   {"status", "INSUFFICIENT_EVIDENCE"},
                   {"conclusion", "unknown"},
                   {"evidence_ids", Json::array()},
                   {"recommendation", nullptr},
                   {"confidence", nullptr}}})},
        {"limitations", Json::array()}};
    Json jsBody = {{"attempt", 1},
                   {"lease_digest", strLease},
                   {"call_key", strCall},
                   {"outcome", "SUCCEEDED"},
                   {"request_digest", strRequest},
                   {"evidence_digest", strEvidence},
                   {"result", jsResult}};
    const std::string strFlowKey = workflow::key(
        fixture.m_strProject, fixture.m_input.m_strPackage, fixture.m_input.m_u64Episode);
    const auto optFlow = fixture.meta().getGeneric(MetaState::cfMeta(), strFlowKey);
    check(optFlow.has_value(), "QC stale：读取 flow");
    Json jsChanged = parseJsonStrict(*optFlow, "qc stale flow");
    jsChanged["qc_ref"]["report_sha256"] = digestOf('9');
    (void)fixture.meta().putGeneric(MetaState::cfMeta(), strFlowKey, dumpJson(jsChanged));
    const EngineResult stale = fixture.engine.aiRecordWindowResult(
        fixture.m_strProject, strTaskId, strWindowId, jsBody, fixture.m_strAdmin,
        fixture.m_strSession);
    check(stale.m_nStatus == 409 &&
              stale.m_jsBody["error"].value("code", std::string()) == "ai_stale",
          "QC stale：当前 qc_ref report sha 变化拒绝结果");
    fixture.engine.stop();
    std::filesystem::remove_all(pathRoot, ecRemove);
}

void testQcSuccessOverHttp() {
    const fs::path pathRoot = std::filesystem::path("/tmp/opencode") /
                              ("sp-ai-tasks-qc-success-" + std::to_string(
                                                             static_cast<long long>(
                                                                 ::getpid())));
    std::error_code ecRemove;
    std::filesystem::remove_all(pathRoot, ecRemove);
    ServerFixture fixture(pathRoot);
    fixture.start();
    const ai::AiTaskInputResult inputResult = fixture.qcInput();
    check(inputResult.m_eStatus == ai::AiTaskInputStatus::kOk,
          "QC 成功：固定输入读取成功（" + inputResult.m_strCode + "）");
    const std::string strPlainToken = "ai-qc-success-bearer-token";
    fixture.seedBearerAdmin(strPlainToken);
    check(fixture.engine.registerAiWorkerForTest(
              fixture.m_strProject, fixture.m_strAdmin, sp::tokenDigest(strPlainToken)),
          "QC 成功：登记专用 worker");
    check(fixture.engine.enableAiAdmissionForTest(fixture.m_strProject),
          "QC 成功：开启 provisional 闸门");
    fixture.engine.stop();

    sp::Config config = fixture.m_config;
    config.m_nPort = pickFreeLoopbackPort();
    sp::ApiService api(config);
    std::string strError;
    check(api.startEngine(strError), "QC 成功：ApiService 启动引擎 " + strError);
    sp::Router router = api.buildRouter();
    sp::Server server(config, std::move(router), api, &api.store());
    server.start();
    std::thread threadServer([&server]() { server.run(); });

    const RawHttpResponse admission = httpRequest(
        config.m_nPort, "POST", "/v1/ai-tasks", strPlainToken, "idem-qc-success",
        dumpJson(qcAdmissionBody(fixture)));
    std::string strTaskId;
    std::string strWindowId;
    try {
        const Json jsAdmission =
            parseJsonStrict(admission.m_strBody, "qc success admission");
        strTaskId = jsAdmission.value("task_id", std::string());
        strWindowId = jsAdmission.value("window_id", std::string());
    } catch (const std::exception &) {
    }
    check(admission.m_nStatus == 201 && !strTaskId.empty() && !strWindowId.empty(),
          "QC 成功：HTTP 准入从真实 annotation Blob/chunk 冻结 segment");

    const std::string strLease = digestOf('1');
    const std::string strCall = idOf('2');
    const std::string strRequest = digestOf('3');
    Json jsClaim = {{"expected_attempt", 0},
                    {"lease_digest", strLease},
                    {"lease_expires_ms", currentEpochMs() + 300000}};
    check(httpRequest(config.m_nPort, "POST", "/v1/ai-tasks/" + strTaskId + "/claim",
                      strPlainToken, std::string(), dumpJson(jsClaim))
                  .m_nStatus == 200,
          "QC 成功：领取");
    const Json jsAnchor = makeEvidenceManifest(
        fixture, strTaskId, ai::AiTaskKind::kQcAdvisory, &inputResult.m_input);
    const std::string strEvidence = jsonDigest(jsAnchor);
    Json jsBegin = {{"attempt", 1},
                    {"lease_digest", strLease},
                    {"call_key", strCall},
                    {"request_digest", strRequest},
                    {"evidence_digest", strEvidence},
                    {"evidence_manifest", jsAnchor}};
    check(httpRequest(config.m_nPort, "POST",
                      "/v1/ai-tasks/" + strTaskId + "/windows/" + strWindowId +
                          "/begin-call",
                      strPlainToken, std::string(), dumpJson(jsBegin))
                  .m_nStatus == 200,
          "QC 成功：begin-call");

    Json jsGoodResult = {
        {"schema_version", 2},
        {"task_kind", "QC_SEGMENT_REVIEW"},
        {"episode_id", std::to_string(fixture.m_input.m_u64Episode)},
        {"window_id", strWindowId},
        {"items",
         Json::array(
             {Json{{"event_id", idOf('a')},
                   {"status", "SUPPORTED"},
                   {"conclusion", "segment supported"},
                   {"evidence_ids", Json::array({idOf('8')})},
                   {"recommendation", nullptr},
                   {"confidence", 0.5}},
              Json{{"event_id", idOf('b')},
                   {"status", "PROBLEM"},
                   {"conclusion", "segment problem"},
                   {"evidence_ids", Json::array({idOf('8')})},
                   {"recommendation", "review boundary"},
                   {"confidence", 0.4}},
              Json{{"event_id", idOf('c')},
                   {"status", "INSUFFICIENT_EVIDENCE"},
                   {"conclusion", "segment uncovered"},
                   {"evidence_ids", Json::array()},
                   {"recommendation", nullptr},
                   {"confidence", nullptr}}})},
        {"limitations", Json::array()}};
    Json jsBody = {{"attempt", 1},
                   {"lease_digest", strLease},
                   {"call_key", strCall},
                   {"outcome", "SUCCEEDED"},
                   {"request_digest", strRequest},
                   {"evidence_digest", strEvidence},
                   {"result", jsGoodResult}};
    const std::string strResultPath = "/v1/ai-tasks/" + strTaskId + "/windows/" +
                                      strWindowId + "/result";
    Json jsOmitted = jsBody;
    jsOmitted["result"]["items"].erase(jsOmitted["result"]["items"].begin() + 2);
    const RawHttpResponse omitted = httpRequest(
        config.m_nPort, "POST", strResultPath, strPlainToken, std::string(),
        dumpJson(jsOmitted));
    check(omitted.m_nStatus == 400 &&
              omitted.m_strBody.find("ai_result_coverage") != std::string::npos,
          "QC 成功：遗漏事件被拒，不宣称全覆盖");
    Json jsForeign = jsBody;
    jsForeign["result"]["items"][0]["event_id"] = idOf('d');
    const RawHttpResponse foreign = httpRequest(
        config.m_nPort, "POST", strResultPath, strPlainToken, std::string(),
        dumpJson(jsForeign));
    check(foreign.m_nStatus == 400 &&
              foreign.m_strBody.find("ai_result_identity") != std::string::npos,
          "QC 成功：外来事件被拒");

    Json jsBadRef = jsBody;
    jsBadRef["request_digest"] = digestOf('f');
    const RawHttpResponse badRef = httpRequest(
        config.m_nPort, "POST", strResultPath, strPlainToken, std::string(),
        dumpJson(jsBadRef));
    check(badRef.m_nStatus == 409 &&
              badRef.m_strBody.find("ai_result_conflict") != std::string::npos,
          "QC 成功：结果引用的 request/evidence digest 不匹配被拒");
    const RawHttpResponse success = httpRequest(
        config.m_nPort, "POST", strResultPath, strPlainToken, std::string(),
        dumpJson(jsBody));
    check(success.m_nStatus == 200 &&
              success.m_strBody.find("\"task_state\":\"SUCCEEDED\"") !=
                  std::string::npos &&
              success.m_strBody.find("\"result_digest\"") != std::string::npos,
          "QC 成功：三事件全覆盖结果原子终结");
    const RawHttpResponse resultGet = httpRequest(
        config.m_nPort, "GET", "/v1/ai-tasks/" + strTaskId + "/result", strPlainToken,
        std::string(), std::string());
    check(resultGet.m_nStatus == 200 &&
              resultGet.m_strBody.find("\"applicable\":true") != std::string::npos &&
              resultGet.m_strBody.find("\"stale\":false") != std::string::npos &&
              resultGet.m_strBody.find("\"event_id\":\"" + idOf('a') + "\"") !=
                  std::string::npos &&
              resultGet.m_strBody.find("\"finding_id\"") != std::string::npos &&
              resultGet.m_strBody.find("\"conclusion\"") != std::string::npos &&
              resultGet.m_strBody.find("\"evidence_refs\"") != std::string::npos,
          "QC 成功：GET 返回精确事件/结论/证据与适用性");
    const RawHttpResponse replay = httpRequest(
        config.m_nPort, "POST", strResultPath, strPlainToken, std::string(),
        dumpJson(jsBody));
    check(replay.m_nStatus == 200 &&
              replay.m_strBody.find("\"replayed\":true") != std::string::npos,
          "QC 成功：重复回放不重复写历史");

    server.stop();
    threadServer.join();
    std::filesystem::remove_all(pathRoot, ecRemove);
}

// Real HTTP and Raft apply with an independent production approval; the model reply is synthetic.
void testProductionQcOverHttp() {
    const fs::path pathRoot = fs::path("/tmp/opencode") /
        ("sp-ai-qc-production-http-" + std::to_string(static_cast<long long>(::getpid())));
    std::error_code ecRemove;
    fs::remove_all(pathRoot, ecRemove);
    ServerFixture fixture(pathRoot, true);
    fixture.m_input.m_strProject = idOf('3');
    fixture.m_input.m_strPackage = idOf('4');
    fixture.m_input.m_strPreviewPackage = idOf('5');
    fixture.m_input.m_strQcPackage = idOf('7');
    fixture.m_input.m_strHdf5Package = idOf('9');
    fixture.start();
    check(fixture.qcInput().m_eStatus == ai::AiTaskInputStatus::kOk, "cv35：固定规则质检输入");
    const std::string strFlowKey = workflow::key(fixture.m_strProject, fixture.m_input.m_strPackage,
                                                 fixture.m_input.m_u64Episode);
    Json jsSeededFlow = parseJsonStrict(*fixture.meta().getGeneric(MetaState::cfMeta(), strFlowKey), "cv35 flow seed");
    jsSeededFlow["machine_decision"] = "PASS";
    seedFlow(fixture.meta(), fixture.m_strProject, fixture.m_input.m_strPackage,
             fixture.m_input.m_u64Episode, jsSeededFlow);
    const std::string strReviewerToken(128, 'a');
    const std::string strReviewLease(64, 'd');
    const std::string strCsrf(64, 'b');
    WebSessionRecord reviewer;
    reviewer.m_strDigest = tokenDigest(strReviewerToken);
    reviewer.m_strUserId = fixture.m_strAdmin;
    reviewer.m_strProjectId = fixture.m_strProject;
    reviewer.m_strKind = "browser";
    reviewer.m_strCsrfDigest = tokenDigest(strCsrf);
    reviewer.i64CreatedAtMs = fixture.m_i64Now - 1000;
    reviewer.i64LastSeenAtMs = fixture.m_i64Now - 1000;
    reviewer.i64AbsoluteExpiresMs = 0;
    check(fixture.meta().putGeneric(MetaState::cfMeta(), keyWebSession(reviewer.m_strDigest),
                                    encodeWebSession(reviewer)), "cv35：无绝对期限的真实浏览器会话");
    const std::string strEpisodeKey = keyAnnotationEpisode(
        fixture.m_strProject, fixture.m_input.m_strPackage, fixture.m_input.m_u64Episode);
    auto episode = decodeAnnotationEpisode(*fixture.meta().getGeneric(MetaState::cfMeta(), strEpisodeKey));
    check(episode.has_value(), "cv35：标注集有审核记录");
    episode->m_strLeasePurpose = "review";
    episode->m_strLeaseUserId = fixture.m_strAdmin;
    episode->m_strLeaseTokenDigest = tokenDigest(strReviewLease);
    episode->i64LeaseExpiresMs = fixture.m_i64Now + 300000;
    check(fixture.meta().putGeneric(MetaState::cfMeta(), strEpisodeKey,
                                    encodeAnnotationEpisode(*episode)), "cv35：封存审核租约");

    const std::string strCameraPath = "previews/000007/front.mp4";
    const std::string strCameraBlob = idOf('8');
    const std::string strCameraBytes = "dummy camera bytes for the transport fixture";
    fixture.storeBlob(strCameraBlob, strCameraBytes);
    Json jsIndex = fixture.m_input.previewIndexJson(9000000);
    jsIndex["episodes"][0]["cameras"]["front"] = strCameraPath;
    jsIndex["episodes"][0]["camera_durations_us"]["front"] = 9000000;
    const std::string strIndexBytes = dumpJson(jsIndex);
    fixture.storeBlob(fixture.m_input.m_strPreviewIndexBlobId, strIndexBytes);
    Json jsPreviewManifest = fixture.m_input.previewManifest();
    jsPreviewManifest["entries"].push_back(Json{{"path", strCameraPath}, {"role", "raw"},
                                                  {"blob_id", strCameraBlob}});
    seedVersion(fixture.meta(), fixture.m_input.m_strPreviewPackage,
                fixture.m_input.m_u64PreviewVersion, "PUBLISHED", jsPreviewManifest,
                fixture.m_input.m_strPackage, 1, fixture.m_input.m_u64PreviewVersion);

    Json jsModel{{"base_url", ai::kOpenAiNamedBaseUrl},
                 {"protocol", ai::kOpenAiChatCompletionsProtocol},
                 {"model", "deepseek-v4.1-flash"}, {"expected_response_model", "deepseek-v4.1-flash"},
                 {"output_mode", ai::kOpenAiOutputModePromptJson},
                 {"chat_token_field", ai::kOpenAiChatTokenFieldMaxTokens}};
    Json jsSave = jsModel;
    jsSave["expected_revision"] = fixture.m_u64ConfigRevision;
    check(fixture.engine.aiOpenAiConfigPut(fixture.m_strAdmin, fixture.m_strSession,
                                          jsSave, "cv35-qc-model").m_nStatus == 200,
          "cv35：保存标注所用的 R4 Chat 模型");
    const auto saved = fixture.engine.aiOpenAiConfigGet();
    jsModel["revision"] = saved.m_jsBody.at("revision");
    jsModel["sha256"] = saved.m_jsBody.at("activation_sha256");
    const std::string strWorkerUser = idOf('6');
    (void)applyCommandForTest(fixture.engine, cmd::encodeCreateWebUser(
        strWorkerUser, "qc-worker", "qc-worker", "unused-hash", "QC Worker", fixture.m_i64Now, false));
    WebUserProjectRecord grant;
    grant.m_strUserId = strWorkerUser;
    grant.m_strProjectId = fixture.m_strProject;
    grant.m_jsPermissions = Json::array({"data.read", "data.convert"});
    grant.m_bCanWrite = true;
    check(fixture.meta().putGeneric(MetaState::cfMeta(), keyUserProject(strWorkerUser, fixture.m_strProject),
                                    encodeUserProject(grant)), "cv35：Worker 项目权限");
    const auto registration = fixture.engine.aiRegisterWorker(fixture.m_strAdmin, fixture.m_strSession,
        Json{{"user_id", strWorkerUser}, {"project_id", fixture.m_strProject}, {"enabled", true}}, "cv35-qc-register");
    check(registration.m_nStatus == 201, "cv35：登记非管理员 Worker");
    const auto strWorkerId = registration.m_jsBody.at("worker_registration_id").get<std::string>();
    const auto u64Revision = registration.m_jsBody.at("revision").get<std::uint64_t>();
    const std::string strGeneration = std::to_string(u64Revision);
    const Json jsActivation{
        {"expected_revision", 0}, {"authorization_generation", "1"},
        {"profile", {{"id", "recorded-qc"}, {"kind", "qc"}}}, {"config", jsModel},
        {"worker", {{"registration_id", strWorkerId}, {"registration_revision", u64Revision},
                    {"credential_generation", strGeneration}}}, {"camera", "front"}, {"labels", Json::array()},
        {"window", {{"window_us", 5000000}, {"input_mode", "image"}, {"max_calls_per_attempt", 1},
                    {"max_output_tokens", 4096}}},
        {"evidence", {{"source", "local_admin_provisioned"}, {"kind", "operator_declaration"},
                       {"artifact_sha256", digestOf('e')}, {"attested_by", fixture.m_strAdmin},
                       {"attested_at_ms", fixture.m_i64Now - 1000}, {"expires_at_ms", fixture.m_i64Now + 3600000},
                       {"base_url", jsModel.at("base_url")}, {"model", jsModel.at("model")},
                       {"config_sha256", jsModel.at("sha256")}, {"credential_generation", strGeneration}}}};
    const auto activated = fixture.engine.aiProjectActivationPut(fixture.m_strAdmin, fixture.m_strSession,
        fixture.m_strProject, jsActivation, "cv35-qc-activate", true);
    check(activated.m_nStatus == 200, "cv35：独立激活 QC " + dumpJson(activated.m_jsBody));
    const Json jsLegacyCredential{{"expected_registration_revision", u64Revision},
                                  {"expires_at_ms", fixture.m_i64Now + 300000}};
    check(fixture.engine.aiWorkerCredentialIssue(fixture.m_strAdmin, fixture.m_strSession,
          strWorkerId, jsLegacyCredential, "cv35-qc-credential-legacy").m_nStatus != 201,
          "cv35：旧标注凭据签发语义不识别 QC 授权");
    Json jsQcCredential = jsLegacyCredential;
    jsQcCredential["purpose"] = "qc";
    const auto credential = fixture.engine.aiWorkerCredentialIssue(fixture.m_strAdmin, fixture.m_strSession,
        strWorkerId, jsQcCredential, "cv35-qc-credential");
    check(credential.m_nStatus == 201, "cv35：签发专用 Worker 凭据");
    const auto strWorkerToken = credential.m_jsBody.at("token").get<std::string>();
    const auto credentialReplay = fixture.engine.aiWorkerCredentialIssue(fixture.m_strAdmin, fixture.m_strSession,
        strWorkerId, jsQcCredential, "cv35-qc-credential");
    check(!credentialReplay.m_jsBody.contains("token"), "cv35：签发重放不返回明文凭据");
    check(fixture.meta().putGeneric(MetaState::cfMeta(), "feature/project_permissions_v1",
                                   R"({"enabled":true})"), "cv35：启用通用项目权限封套");
    fixture.engine.stop();

    auto config = fixture.m_config;
    config.m_nPort = pickFreeLoopbackPort();
    sp::ApiService api(config);
    std::string strError;
    check(api.startEngine(strError), "cv35：HTTP 引擎 " + strError);
    sp::Server server(config, api.buildRouter(), api, &api.store());
    server.start();
    std::thread threadServer([&server]() { server.run(); });
    const std::vector<std::pair<std::string, std::string>> vReviewerHeaders{
        {"Cookie", config.m_strWebAuthCookieName + "=" + strReviewerToken}, {"X-CSRF-Token", strCsrf}};
    auto request = [&](const std::string &strMethod, const std::string &strPath, bool bWorker,
                       const Json &jsBody = nullptr, const std::string &strKey = "") {
        const std::string strBody = jsBody.is_null() ? "" : dumpJson(jsBody);
        if (bWorker) return httpRequest(config.m_nPort, strMethod, strPath, strWorkerToken, strKey, strBody);
        return httpRequest(config.m_nPort, strMethod, strPath, "", strKey, strBody, vReviewerHeaders);
    };
    try {
        const auto cap = request("GET", "/v1/ai/capability", false);
        const auto jsCap = parseJsonStrict(cap.m_strBody, "cv35 capability");
        check(cap.m_nStatus == 200 && jsCap.value("qc_enabled", false) &&
              !jsCap.value("annotation_enabled", true), "cv35：质检启用，不解锁标注");
        check(!jsCap.contains("qc_scope") && jsCap.value("qc_max_items", uint64_t{0}) == 3,
              "cv35：短窗策略保持无 episode scope 且 3 段上限");
        check(request("GET", "/v1/ai-tasks/next-qc", false).m_nStatus == 403,
              "cv35：审核账号不能读专用队列");
        check(request("GET", "/v1/ai-tasks/next-qc", true).m_nStatus == 204, "cv35：专用 Worker 初始队列为空");
        const std::string strFlowPath = "/v1/quality/packages/" + fixture.m_input.m_strPackage +
            "/episodes/" + std::to_string(fixture.m_input.m_u64Episode);
        const auto jsFlowBefore = parseJsonStrict(request("GET", strFlowPath, false).m_strBody,
                                                  "cv35 flow before inference");
        check(jsFlowBefore.value("state", std::string()) == "AWAITING_REVIEW" && jsFlowBefore.contains("qc_ref"),
              "cv35：读取实际待审核基线");
        Json jsCreate = qcAdmissionBody(fixture);
        jsCreate["start_us"] = 1000000;
        jsCreate["end_us"] = 4000000;
        jsCreate["modalities"] = Json::array({"image"});
        jsCreate["config_revision"] = jsModel.at("revision");
        jsCreate["activation_policy_digest"] = jsCap.at("qc_activation_policy_digest");
        jsCreate["activation_generation"] = jsCap.at("qc_activation_generation");
        jsCreate["qc_target"] = {{"submission_id", fixture.m_input.m_strSubmissionId}, {"round", 2},
                                 {"annotation_digest", fixture.m_input.m_strAnnotationDigest},
                                 {"qc_ref_sha256", fixture.m_input.m_strReportSha}};
        jsCreate["lease_token"] = std::string(64, 'b');
        check(request("POST", "/v1/ai-tasks", false, jsCreate, "cv35-bad-review-lease").m_nStatus == 409,
              "cv35：拒绝无效审核租约");
        jsCreate["lease_token"] = strReviewLease;
        Json jsStaleCreate = jsCreate;
        jsStaleCreate["qc_target"]["qc_ref_sha256"] = digestOf('6');
        check(request("POST", "/v1/ai-tasks", false, jsStaleCreate, "cv35-stale-target").m_nStatus == 409,
              "cv35：拒绝与现行规则报告不同的确认基线");
        const auto created = request("POST", "/v1/ai-tasks", false, jsCreate, "cv35-valid-qc");
        check(created.m_nStatus == 201, "cv35：非零 QC 窗口入队 " + created.m_strBody);
        const auto jsCreated = parseJsonStrict(created.m_strBody, "cv35 create");
        const auto strTaskId = jsCreated.at("task_id").get<std::string>();
        const auto strWindowId = jsCreated.at("window_id").get<std::string>();
        const std::string strTaskPath = "/v1/ai-tasks/" + strTaskId;
        const std::string strWindowPath = strTaskPath + "/windows/" + strWindowId;
        const auto candidate = request("GET", "/v1/ai-tasks/next-qc", true);
        check(candidate.m_nStatus == 200 && parseJsonStrict(candidate.m_strBody, "cv35 queue") == Json{{"task_id", strTaskId}},
              "cv35：自动领取队列只返回任务 ID");
        check(httpRequest(config.m_nPort, "GET", "/v1/ai-tasks/next-qc", strWorkerToken, "", "",
                          {{"X-Project-ID", idOf('f')}}).m_nStatus == 403,
              "cv35：Worker 不能覆盖其固定项目");
        const auto claimed = request("POST", strTaskPath + "/claim", true, Json{{"schema_version", 2}});
        check(claimed.m_nStatus == 200, "cv35：专用 Worker 原子领取");
        const auto jsClaimed = parseJsonStrict(claimed.m_strBody, "cv35 claim");
        const auto strTaskLease = jsClaimed.at("lease_token").get<std::string>();
        check(request("POST", strTaskPath + "/claim", true, Json{{"schema_version", 2}}).m_nStatus == 409,
              "cv35：重复领取不下发租约");
        const std::vector<std::pair<std::string, std::string>> vHeaders{
            {"X-AI-Task-ID", strTaskId}, {"X-AI-Lease-Token", strTaskLease}};
        const auto camera = httpRequest(config.m_nPort, "GET", "/v1/blobs/" + strCameraBlob,
                                        strWorkerToken, "", "", vHeaders);
        check(camera.m_nStatus == 200 && camera.m_strBody == strCameraBytes, "cv35：任务租约限定的媒体读取");
        check(request("GET", "/v1/blobs/" + strCameraBlob, true).m_nStatus == 403,
              "cv35：Worker 专用凭据不能读取普通 Blob");
        Json jsEvidence = makeEvidenceManifest(fixture, strTaskId, AiTaskKind::kQcAdvisory, nullptr);
        jsEvidence["window"] = {{"start_us", 1000000}, {"end_us", 4000000}};
        jsEvidence["preview"]["manifest_digest"] = manifestDigestOf(jsPreviewManifest);
        jsEvidence["preview_index"]["sha256"] = sha256Hex(strIndexBytes);
        jsEvidence["camera"] = {{"camera_key", "front"}, {"preview_blob_id", strCameraBlob},
                                {"preview_sha256", sha256Hex(strCameraBytes)}};
        const Json jsBegin{{"attempt", 1}, {"lease_digest", sha256Hex(strTaskLease)},
                           {"call_key", idOf('2')}, {"request_digest", digestOf('3')},
                           {"evidence_digest", jsonDigest(jsEvidence)}, {"evidence_manifest", jsEvidence}};
        const auto started = request("POST", strWindowPath + "/begin-call", true, jsBegin);
        check(started.m_nStatus == 200 && parseJsonStrict(started.m_strBody, "cv35 call").value("authorized", false),
              "cv35：审批和审核租约一致，允许首次外发");
        const auto duplicate = request("POST", strWindowPath + "/begin-call", true, jsBegin);
        check(duplicate.m_nStatus == 200 && !parseJsonStrict(duplicate.m_strBody, "cv35 replay").value("authorized", true),
              "cv35：重复 begin 不允许二次外发");
        Json jsResult = jsBegin;
        jsResult.erase("evidence_manifest");
        jsResult["outcome"] = "SUCCEEDED";
        jsResult["result"] = {{"schema_version", 2}, {"task_kind", "QC_SEGMENT_REVIEW"},
            {"episode_id", std::to_string(fixture.m_input.m_u64Episode)}, {"window_id", strWindowId},
            {"items", Json::array({Json{{"event_id", idOf('a')}, {"status", "SUPPORTED"},
                                       {"conclusion", "synthetic evidence"}, {"evidence_ids", Json::array({idOf('8')})},
                                       {"recommendation", nullptr}, {"confidence", 0.5}},
                                   Json{{"event_id", idOf('b')}, {"status", "INSUFFICIENT_EVIDENCE"},
                                       {"conclusion", "needs review"}, {"evidence_ids", Json::array()},
                                       {"recommendation", nullptr}, {"confidence", nullptr}}})},
            {"limitations", Json::array()}};
        const auto recorded = request("POST", strWindowPath + "/result", true, jsResult);
        check(recorded.m_nStatus == 200, "cv35：回传真实 HTTP 结果封套 " + recorded.m_strBody);
        const auto projected = request("GET", strTaskPath + "/result", false);
        const auto jsResultView = parseJsonStrict(projected.m_strBody, "cv35 projection");
        check(projected.m_nStatus == 200 && jsResultView.value("applicable", false) &&
              jsResultView.at("items").size() == 2, "cv35：当前审核结果包含所选窗口的两段证据");
        const auto jsFlowAfter = parseJsonStrict(request("GET", strFlowPath, false).m_strBody,
                                                 "cv35 flow after inference");
        for (const char *szField : {"state", "revision", "qc_ref", "machine_decision"}) {
            check(jsFlowBefore.contains(szField) == jsFlowAfter.contains(szField) &&
                  (!jsFlowBefore.contains(szField) || jsFlowBefore.at(szField) == jsFlowAfter.at(szField)),
                  std::string("cv35：不改变规则质检或审核状态：") + szField);
        }
        // The browser session already selected this project. The global admin commands must
        // keep their own authorization instead of inheriting the selected project from HTTP.
        const auto disabled = request("POST", "/v1/admin/projects/" + fixture.m_strProject +
            "/ai-qc-activation/disable", false, Json{{"expected_revision", 1}}, "cv35-http-disable");
        check(disabled.m_nStatus == 200, "cv35：已选项目的管理员可停用质检 " + disabled.m_strBody);
        const auto revoked = request("POST", "/v1/admin/ai-workers/" + strWorkerId +
            "/credential/revoke", false, Json{{"session_digest", tokenDigest(strWorkerToken)},
                                               {"expected_generation", u64Revision}}, "cv35-http-revoke");
        check(revoked.m_nStatus == 200, "cv35：已选项目的管理员可撤销 Worker 凭据");
        check(request("GET", "/v1/ai-tasks/next-qc", true).m_nStatus == 403,
              "cv35：HTTP 撤销后凭据不能读取队列");
        jsSave["expected_revision"] = jsModel.at("revision");
        const auto updated = request("PUT", "/v1/admin/ai/openai-config", false,
                                     jsSave, "cv35-http-update-model");
        check(updated.m_nStatus == 200, "cv35：已选项目的管理员可保存模型配置 " + updated.m_strBody);
    } catch (const std::exception &exception) {
        check(false, std::string("cv35：生产 QC HTTP 链未闭环：") + exception.what());
    }
    server.stop();
    threadServer.join();
    fs::remove_all(pathRoot, ecRemove);
}

void testProductionEpisodeQcOverHttp() {
    const fs::path pathRoot = fs::path("/tmp/opencode") /
        ("sp-ai-qc-episode-http-" + std::to_string(static_cast<long long>(::getpid())));
    std::error_code ecRemove;
    fs::remove_all(pathRoot, ecRemove);
    ServerFixture fixture(pathRoot, true);
    fixture.m_input.m_strProject = idOf('3');
    fixture.m_input.m_strPackage = idOf('4');
    fixture.m_input.m_strPreviewPackage = idOf('5');
    fixture.m_input.m_strQcPackage = idOf('7');
    fixture.m_input.m_strHdf5Package = idOf('9');
    fixture.m_input.m_u64EpisodeDurationUs = 15949000;
    fixture.m_input.m_vEpisodeEvents = Json::array(
        {Json{{"event_id", idOf('a')}, {"kind", "interval"},
              {"label_id", idOf('9')}, {"start_us", 500000}, {"end_us", 2500000},
              {"attrs", Json{{"arm", "left"}}}},
         Json{{"event_id", idOf('b')}, {"kind", "interval"},
              {"label_id", idOf('9')}, {"start_us", 5000000}, {"end_us", 7000000}},
         Json{{"event_id", idOf('e')}, {"kind", "interval"},
              {"label_id", idOf('9')}, {"start_us", 7500000}, {"end_us", 8500000}},
         Json{{"event_id", idOf('c')}, {"kind", "interval"},
              {"label_id", idOf('9')}, {"start_us", 9000000}, {"end_us", 11000000}},
         Json{{"event_id", idOf('d')}, {"kind", "interval"},
              {"label_id", idOf('9')}, {"start_us", 12000000}, {"end_us", 15000000}}});
    fixture.m_input.m_strAnnotationDigest =
        sha256Hex(fixture.m_input.annotationJsonl());
    fixture.start();
    check(fixture.qcInput().m_eStatus == ai::AiTaskInputStatus::kOk,
          "cv36：整段 QC 固定规则质检输入");
    const std::string strFlowKey = workflow::key(fixture.m_strProject, fixture.m_input.m_strPackage,
                                                 fixture.m_input.m_u64Episode);
    Json jsSeededFlow = parseJsonStrict(*fixture.meta().getGeneric(MetaState::cfMeta(), strFlowKey), "cv36 flow seed");
    jsSeededFlow["machine_decision"] = "PASS";
    seedFlow(fixture.meta(), fixture.m_strProject, fixture.m_input.m_strPackage,
             fixture.m_input.m_u64Episode, jsSeededFlow);
    const std::string strReviewerToken(128, 'a');
    const std::string strReviewLease(64, 'd');
    const std::string strCsrf(64, 'b');
    WebSessionRecord reviewer;
    reviewer.m_strDigest = tokenDigest(strReviewerToken);
    reviewer.m_strUserId = fixture.m_strAdmin;
    reviewer.m_strProjectId = fixture.m_strProject;
    reviewer.m_strKind = "browser";
    reviewer.m_strCsrfDigest = tokenDigest(strCsrf);
    reviewer.i64CreatedAtMs = fixture.m_i64Now - 1000;
    reviewer.i64LastSeenAtMs = fixture.m_i64Now - 1000;
    reviewer.i64AbsoluteExpiresMs = 0;
    check(fixture.meta().putGeneric(MetaState::cfMeta(), keyWebSession(reviewer.m_strDigest),
                                    encodeWebSession(reviewer)), "cv36：真实浏览器审核会话");
    const std::string strEpisodeKey = keyAnnotationEpisode(
        fixture.m_strProject, fixture.m_input.m_strPackage, fixture.m_input.m_u64Episode);
    auto episode = decodeAnnotationEpisode(*fixture.meta().getGeneric(MetaState::cfMeta(), strEpisodeKey));
    check(episode.has_value(), "cv36：标注集有审核记录");
    episode->m_strLeasePurpose = "review";
    episode->m_strLeaseUserId = fixture.m_strAdmin;
    episode->m_strLeaseTokenDigest = tokenDigest(strReviewLease);
    episode->i64LeaseExpiresMs = fixture.m_i64Now + 300000;
    check(fixture.meta().putGeneric(MetaState::cfMeta(), strEpisodeKey,
                                    encodeAnnotationEpisode(*episode)), "cv36：封存审核租约");

    const std::string strCameraPath = "previews/000007/front.mp4";
    const std::string strCameraBlob = idOf('8');
    const std::string strCameraBytes = "dummy camera bytes for the episode fixture";
    fixture.storeBlob(strCameraBlob, strCameraBytes);
    Json jsIndex = fixture.m_input.previewIndexJson(15949000);
    jsIndex["episodes"][0]["cameras"]["front"] = strCameraPath;
    jsIndex["episodes"][0]["camera_durations_us"]["front"] = 15949000;
    const std::string strIndexBytes = dumpJson(jsIndex);
    fixture.storeBlob(fixture.m_input.m_strPreviewIndexBlobId, strIndexBytes);
    Json jsPreviewManifest = fixture.m_input.previewManifest();
    jsPreviewManifest["entries"].push_back(Json{{"path", strCameraPath}, {"role", "raw"},
                                                  {"blob_id", strCameraBlob}});
    seedVersion(fixture.meta(), fixture.m_input.m_strPreviewPackage,
                fixture.m_input.m_u64PreviewVersion, "PUBLISHED", jsPreviewManifest,
                fixture.m_input.m_strPackage, 1, fixture.m_input.m_u64PreviewVersion);

    Json jsModel{{"base_url", ai::kOpenAiNamedBaseUrl},
                 {"protocol", ai::kOpenAiChatCompletionsProtocol},
                 {"model", "deepseek-v4.1-flash"}, {"expected_response_model", "deepseek-v4.1-flash"},
                 {"output_mode", ai::kOpenAiOutputModePromptJson},
                 {"chat_token_field", ai::kOpenAiChatTokenFieldMaxTokens}};
    Json jsSave = jsModel;
    jsSave["expected_revision"] = fixture.m_u64ConfigRevision;
    check(fixture.engine.aiOpenAiConfigPut(fixture.m_strAdmin, fixture.m_strSession,
                                          jsSave, "cv36-qc-model").m_nStatus == 200,
          "cv36：保存标注所用的 R4 Chat 模型");
    const auto saved = fixture.engine.aiOpenAiConfigGet();
    jsModel["revision"] = saved.m_jsBody.at("revision");
    jsModel["sha256"] = saved.m_jsBody.at("activation_sha256");
    const std::string strWorkerUser = idOf('6');
    (void)applyCommandForTest(fixture.engine, cmd::encodeCreateWebUser(
        strWorkerUser, "qc-worker", "qc-worker", "unused-hash", "QC Worker", fixture.m_i64Now, false));
    WebUserProjectRecord grant;
    grant.m_strUserId = strWorkerUser;
    grant.m_strProjectId = fixture.m_strProject;
    grant.m_jsPermissions = Json::array({"data.read", "data.convert"});
    grant.m_bCanWrite = true;
    check(fixture.meta().putGeneric(MetaState::cfMeta(), keyUserProject(strWorkerUser, fixture.m_strProject),
                                    encodeUserProject(grant)), "cv36：Worker 项目权限");
    const auto registration = fixture.engine.aiRegisterWorker(fixture.m_strAdmin, fixture.m_strSession,
        Json{{"user_id", strWorkerUser}, {"project_id", fixture.m_strProject}, {"enabled", true}}, "cv36-qc-register");
    check(registration.m_nStatus == 201, "cv36：登记非管理员 Worker");
    const auto strWorkerId = registration.m_jsBody.at("worker_registration_id").get<std::string>();
    const auto u64Revision = registration.m_jsBody.at("revision").get<std::uint64_t>();
    const std::string strGeneration = std::to_string(u64Revision);
    const Json jsActivation{
        {"expected_revision", 0}, {"authorization_generation", "1"},
        {"profile", {{"id", "recorded-qc"}, {"kind", "qc"}}}, {"config", jsModel},
        {"worker", {{"registration_id", strWorkerId}, {"registration_revision", u64Revision},
                    {"credential_generation", strGeneration}}}, {"camera", "front"}, {"labels", Json::array()},
        {"window", {{"window_us", 15949000}, {"input_mode", "image"}, {"max_calls_per_attempt", 1},
                    {"max_output_tokens", 4096}}},
        {"evidence", {{"source", "local_admin_provisioned"}, {"kind", "operator_declaration"},
                       {"artifact_sha256", digestOf('e')}, {"attested_by", fixture.m_strAdmin},
                       {"attested_at_ms", fixture.m_i64Now - 1000}, {"expires_at_ms", fixture.m_i64Now + 3600000},
                       {"base_url", jsModel.at("base_url")}, {"model", jsModel.at("model")},
                       {"config_sha256", jsModel.at("sha256")}, {"credential_generation", strGeneration}}}};
    const auto activated = fixture.engine.aiProjectActivationPut(fixture.m_strAdmin, fixture.m_strSession,
        fixture.m_strProject, jsActivation, "cv36-qc-activate", true);
    check(activated.m_nStatus == 200, "cv36：整段 QC 激活 " + dumpJson(activated.m_jsBody));
    Json jsTooWide = jsActivation;
    jsTooWide["expected_revision"] = 1;
    jsTooWide["authorization_generation"] = "2";
    jsTooWide["window"]["window_us"] = 20000001;
    check(fixture.engine.aiProjectActivationPut(fixture.m_strAdmin, fixture.m_strSession,
                                                fixture.m_strProject, jsTooWide,
                                                "cv36-qc-too-wide", true).m_nStatus == 400,
          "cv36：20 秒以上策略被拒");
    Json jsQcCredential{{"expected_registration_revision", u64Revision},
                        {"expires_at_ms", fixture.m_i64Now + 300000}, {"purpose", "qc"}};
    const auto credential = fixture.engine.aiWorkerCredentialIssue(fixture.m_strAdmin, fixture.m_strSession,
        strWorkerId, jsQcCredential, "cv36-qc-credential");
    check(credential.m_nStatus == 201, "cv36：签发 QC Worker 凭据");
    const auto strWorkerToken = credential.m_jsBody.at("token").get<std::string>();
    fixture.engine.stop();

    auto config = fixture.m_config;
    config.m_nPort = pickFreeLoopbackPort();
    sp::ApiService api(config);
    std::string strError;
    check(api.startEngine(strError), "cv36：HTTP 引擎 " + strError);
    sp::Server server(config, api.buildRouter(), api, &api.store());
    server.start();
    std::thread threadServer([&server]() { server.run(); });
    const std::vector<std::pair<std::string, std::string>> vReviewerHeaders{
        {"Cookie", config.m_strWebAuthCookieName + "=" + strReviewerToken}, {"X-CSRF-Token", strCsrf}};
    auto request = [&](const std::string &strMethod, const std::string &strPath, bool bWorker,
                       const Json &jsBody = nullptr, const std::string &strKey = "") {
        const std::string strBody = jsBody.is_null() ? "" : dumpJson(jsBody);
        if (bWorker) return httpRequest(config.m_nPort, strMethod, strPath, strWorkerToken, strKey, strBody);
        return httpRequest(config.m_nPort, strMethod, strPath, "", strKey, strBody, vReviewerHeaders);
    };
    try {
        const auto cap = request("GET", "/v1/ai/capability", false);
        const auto jsCap = parseJsonStrict(cap.m_strBody, "cv36 capability");
        check(cap.m_nStatus == 200 && jsCap.value("qc_enabled", false) &&
              jsCap.value("qc_scope", std::string()) == "episode" &&
              jsCap.value("qc_max_window_us", uint64_t{0}) == 15949000 &&
              jsCap.value("qc_max_items", uint64_t{0}) == ai::kAiTaskStoreMaxQcSegments,
              "cv36：整集能力使用公共任务协议容量");
        const std::string strFlowPath = "/v1/quality/packages/" + fixture.m_input.m_strPackage +
            "/episodes/" + std::to_string(fixture.m_input.m_u64Episode);
        const auto jsFlowBefore = parseJsonStrict(request("GET", strFlowPath, false).m_strBody,
                                                  "cv36 flow before inference");
        Json jsCreate = qcAdmissionBody(fixture);
        jsCreate["end_us"] = 15949000;
        jsCreate["modalities"] = Json::array({"image"});
        jsCreate["config_revision"] = jsModel.at("revision");
        jsCreate["activation_policy_digest"] = jsCap.at("qc_activation_policy_digest");
        jsCreate["activation_generation"] = jsCap.at("qc_activation_generation");
        jsCreate["qc_target"] = {{"submission_id", fixture.m_input.m_strSubmissionId}, {"round", 2},
                                 {"annotation_digest", fixture.m_input.m_strAnnotationDigest},
                                 {"qc_ref_sha256", fixture.m_input.m_strReportSha}};
        jsCreate["lease_token"] = strReviewLease;
        Json jsBadStart = jsCreate;
        jsBadStart["start_us"] = 1000000;
        check(request("POST", "/v1/ai-tasks", false, jsBadStart, "cv36-bad-start").m_nStatus == 400,
              "cv36：整段 QC 拒绝非零起点");
        Json jsBadEnd = jsCreate;
        jsBadEnd["end_us"] = 15948000;
        check(request("POST", "/v1/ai-tasks", false, jsBadEnd, "cv36-bad-end").m_nStatus == 400,
              "cv36：整段 QC 拒绝不到集时长");
        const auto created = request("POST", "/v1/ai-tasks", false, jsCreate, "cv36-valid-qc");
        check(created.m_nStatus == 201, "cv36：5 段整集 QC 入队 " + created.m_strBody);
        const auto jsCreated = parseJsonStrict(created.m_strBody, "cv36 create");
        const auto strTaskId = jsCreated.at("task_id").get<std::string>();
        const auto strWindowId = jsCreated.at("window_id").get<std::string>();
        const std::string strTaskPath = "/v1/ai-tasks/" + strTaskId;
        const std::string strWindowPath = strTaskPath + "/windows/" + strWindowId;
        const auto candidate = request("GET", "/v1/ai-tasks/next-qc", true);
        check(candidate.m_nStatus == 200 &&
              parseJsonStrict(candidate.m_strBody, "cv36 queue") == Json{{"task_id", strTaskId}},
              "cv36：队列返回整段任务 ID");
        const auto claimed = request("POST", strTaskPath + "/claim", true, Json{{"schema_version", 2}});
        check(claimed.m_nStatus == 200, "cv36：整段任务原子领取");
        const auto jsClaimed = parseJsonStrict(claimed.m_strBody, "cv36 claim");
        check(jsClaimed.at("execution").at("qc_segments").size() == 5,
              "cv36：执行描述符完整冻结 5 段");
        const auto strTaskLease = jsClaimed.at("lease_token").get<std::string>();
        const std::vector<std::pair<std::string, std::string>> vHeaders{
            {"X-AI-Task-ID", strTaskId}, {"X-AI-Lease-Token", strTaskLease}};
        const auto camera = httpRequest(config.m_nPort, "GET", "/v1/blobs/" + strCameraBlob,
                                        strWorkerToken, "", "", vHeaders);
        check(camera.m_nStatus == 200 && camera.m_strBody == strCameraBytes,
              "cv36：整段任务租约限定媒体读取");
        Json jsEvidence = makeEvidenceManifest(fixture, strTaskId, AiTaskKind::kQcAdvisory, nullptr);
        jsEvidence["window"] = {{"start_us", 0}, {"end_us", 15949000}};
        jsEvidence["preview"]["manifest_digest"] = manifestDigestOf(jsPreviewManifest);
        jsEvidence["preview_index"]["sha256"] = sha256Hex(strIndexBytes);
        jsEvidence["camera"] = {{"camera_key", "front"}, {"preview_blob_id", strCameraBlob},
                                {"preview_sha256", sha256Hex(strCameraBytes)}};
        const Json jsBegin{{"attempt", 1}, {"lease_digest", sha256Hex(strTaskLease)},
                           {"call_key", idOf('2')}, {"request_digest", digestOf('3')},
                           {"evidence_digest", jsonDigest(jsEvidence)}, {"evidence_manifest", jsEvidence}};
        const auto started = request("POST", strWindowPath + "/begin-call", true, jsBegin);
        check(started.m_nStatus == 200 && parseJsonStrict(started.m_strBody, "cv36 call").value("authorized", false),
              "cv36：整集窗口一次 begin-call");
        Json jsResult = jsBegin;
        jsResult.erase("evidence_manifest");
        jsResult["outcome"] = "SUCCEEDED";
        Json jsItems = Json::array();
        for (const char cEvent : {'a', 'b', 'c', 'd', 'e'}) {
            jsItems.push_back(Json{{"event_id", idOf(cEvent)}, {"status", "SUPPORTED"},
                                   {"conclusion", "synthetic evidence"},
                                   {"evidence_ids", Json::array({idOf('8')})},
                                   {"recommendation", nullptr}, {"confidence", 0.5}});
        }
        jsResult["result"] = {{"schema_version", 2}, {"task_kind", "QC_SEGMENT_REVIEW"},
            {"episode_id", std::to_string(fixture.m_input.m_u64Episode)}, {"window_id", strWindowId},
            {"items", jsItems}, {"limitations", Json::array()}};
        const auto recorded = request("POST", strWindowPath + "/result", true, jsResult);
        check(recorded.m_nStatus == 200, "cv36：整段结果封套回传 " + recorded.m_strBody);
        const auto projected = request("GET", strTaskPath + "/result", false);
        const auto jsResultView = parseJsonStrict(projected.m_strBody, "cv36 projection");
        check(projected.m_nStatus == 200 && jsResultView.value("applicable", false) &&
              jsResultView.at("items").size() == 5,
              "cv36：当前审核结果包含整集 5 条事件");
        const auto jsFlowAfter = parseJsonStrict(request("GET", strFlowPath, false).m_strBody,
                                                 "cv36 flow after inference");
        for (const char *szField : {"state", "revision", "qc_ref", "machine_decision"}) {
            check(jsFlowBefore.contains(szField) == jsFlowAfter.contains(szField) &&
                  (!jsFlowBefore.contains(szField) || jsFlowBefore.at(szField) == jsFlowAfter.at(szField)),
                  std::string("cv36：不改变规则质检或审核状态：") + szField);
        }
    } catch (const std::exception &exception) {
        check(false, std::string("cv36：整段 QC HTTP 链未闭环：") + exception.what());
    }
    server.stop();
    threadServer.join();
    fs::remove_all(pathRoot, ecRemove);
}

void testProductionSyncQcOverHttp() {
    const fs::path pathRoot = fs::path("/tmp/opencode") /
        ("sp-ai-qc-sync-http-" + std::to_string(static_cast<long long>(::getpid())));
    std::error_code ecRemove;
    fs::remove_all(pathRoot, ecRemove);
    ServerFixture fixture(pathRoot, true);
    fixture.m_input.m_strProject = idOf('3');
    fixture.m_input.m_strPackage = idOf('4');
    fixture.m_input.m_strPreviewPackage = idOf('5');
    fixture.m_input.m_strQcPackage = idOf('7');
    fixture.m_input.m_strHdf5Package = idOf('9');
    fixture.m_input.m_u64EpisodeDurationUs = 15949000;
    fixture.m_input.m_vEpisodeEvents = Json::array(
        {Json{{"event_id", idOf('e')}, {"kind", "point"},
              {"label_id", idOf('9')}, {"start_us", 0}, {"end_us", 0}},
         Json{{"event_id", idOf('a')}, {"kind", "interval"},
              {"label_id", idOf('9')}, {"start_us", 500000}, {"end_us", 2500000},
              {"attrs", Json{{"arm", "left"}}}},
         Json{{"event_id", idOf('b')}, {"kind", "interval"},
              {"label_id", idOf('9')}, {"start_us", 5000000}, {"end_us", 7000000}},
         Json{{"event_id", idOf('c')}, {"kind", "interval"},
              {"label_id", idOf('9')}, {"start_us", 9000000}, {"end_us", 11000000}},
         Json{{"event_id", idOf('d')}, {"kind", "interval"},
              {"label_id", idOf('9')}, {"start_us", 12000000}, {"end_us", 15000000}}});
    const std::string strExtraEvents = "01234567";
    for (std::size_t nIndex = 0; nIndex < strExtraEvents.size(); ++nIndex) {
        fixture.m_input.m_vEpisodeEvents.push_back(
            Json{{"event_id", idOf(strExtraEvents[nIndex])}, {"kind", "interval"},
                 {"label_id", idOf('9')}, {"start_us", 12100000 + nIndex * 100000},
                 {"end_us", 14500000}});
    }
    fixture.m_input.m_strAnnotationDigest =
        sha256Hex(fixture.m_input.annotationJsonl());
    fixture.start();
    check(fixture.qcInput().m_eStatus == ai::AiTaskInputStatus::kOk,
          "cv37：三路同步整集固定规则质检输入");
    const std::string strFlowKey = workflow::key(fixture.m_strProject, fixture.m_input.m_strPackage,
                                                 fixture.m_input.m_u64Episode);
    Json jsSeededFlow = parseJsonStrict(*fixture.meta().getGeneric(MetaState::cfMeta(), strFlowKey), "cv37 flow seed");
    jsSeededFlow["machine_decision"] = "PASS";
    seedFlow(fixture.meta(), fixture.m_strProject, fixture.m_input.m_strPackage,
             fixture.m_input.m_u64Episode, jsSeededFlow);
    const std::string strReviewerToken(128, 'a');
    const std::string strReviewLease(64, 'd');
    const std::string strCsrf(64, 'b');
    WebSessionRecord reviewer;
    reviewer.m_strDigest = tokenDigest(strReviewerToken);
    reviewer.m_strUserId = fixture.m_strAdmin;
    reviewer.m_strProjectId = fixture.m_strProject;
    reviewer.m_strKind = "browser";
    reviewer.m_strCsrfDigest = tokenDigest(strCsrf);
    reviewer.i64CreatedAtMs = fixture.m_i64Now - 1000;
    reviewer.i64LastSeenAtMs = fixture.m_i64Now - 1000;
    reviewer.i64AbsoluteExpiresMs = 0;
    check(fixture.meta().putGeneric(MetaState::cfMeta(), keyWebSession(reviewer.m_strDigest),
                                    encodeWebSession(reviewer)), "cv37：真实浏览器审核会话");
    const std::string strEpisodeKey = keyAnnotationEpisode(
        fixture.m_strProject, fixture.m_input.m_strPackage, fixture.m_input.m_u64Episode);
    auto episode = decodeAnnotationEpisode(*fixture.meta().getGeneric(MetaState::cfMeta(), strEpisodeKey));
    check(episode.has_value(), "cv37：标注集有审核记录");
    episode->m_strLeasePurpose = "review";
    episode->m_strLeaseUserId = fixture.m_strAdmin;
    episode->m_strLeaseTokenDigest = tokenDigest(strReviewLease);
    episode->i64LeaseExpiresMs = fixture.m_i64Now + 300000;
    check(fixture.meta().putGeneric(MetaState::cfMeta(), strEpisodeKey,
                                    encodeAnnotationEpisode(*episode)), "cv37：封存审核租约");

    const std::vector<std::string> vCameraKeys{
        "base_0_rgb", "left_wrist_0_rgb", "right_wrist_0_rgb"};
    const std::vector<std::string> vCameraPaths{
        "previews/000007/base.mp4", "previews/000007/left.mp4",
        "previews/000007/right.mp4"};
    const std::vector<std::string> vCameraBlobs{idOf('8'), idOf('9'), idOf('a')};
    const std::vector<std::string> vCameraBytes{
        "dummy base camera bytes", "dummy left camera bytes", "dummy right camera bytes"};
    std::vector<std::string> vCameraShas;
    Json jsCameras = Json::array();
    Json jsIndex = fixture.m_input.previewIndexJson(15949000);
    Json jsPreviewManifest = fixture.m_input.previewManifest();
    for (std::size_t nIndex = 0; nIndex < vCameraKeys.size(); ++nIndex) {
        fixture.storeBlob(vCameraBlobs[nIndex], vCameraBytes[nIndex]);
        const std::string strSha = sha256Hex(vCameraBytes[nIndex]);
        vCameraShas.push_back(strSha);
        jsIndex["episodes"][0]["cameras"][vCameraKeys[nIndex]] = vCameraPaths[nIndex];
        jsIndex["episodes"][0]["camera_durations_us"][vCameraKeys[nIndex]] = 15949000;
        jsPreviewManifest["entries"].push_back(Json{{"path", vCameraPaths[nIndex]},
                                                    {"role", "raw"},
                                                    {"blob_id", vCameraBlobs[nIndex]}});
        jsCameras.push_back(Json{{"camera_key", vCameraKeys[nIndex]},
                                 {"preview_blob_id", vCameraBlobs[nIndex]},
                                 {"preview_sha256", strSha}});
    }
    const std::string strIndexBytes = dumpJson(jsIndex);
    fixture.storeBlob(fixture.m_input.m_strPreviewIndexBlobId, strIndexBytes);
    seedVersion(fixture.meta(), fixture.m_input.m_strPreviewPackage,
                fixture.m_input.m_u64PreviewVersion, "PUBLISHED", jsPreviewManifest,
                fixture.m_input.m_strPackage, 1, fixture.m_input.m_u64PreviewVersion);

    Json jsModel{{"base_url", ai::kOpenAiNamedBaseUrl},
                 {"protocol", ai::kOpenAiChatCompletionsProtocol},
                 {"model", "deepseek-v4.1-flash"}, {"expected_response_model", "deepseek-v4.1-flash"},
                 {"output_mode", ai::kOpenAiOutputModePromptJson},
                 {"chat_token_field", ai::kOpenAiChatTokenFieldMaxTokens}};
    Json jsSave = jsModel;
    jsSave["expected_revision"] = fixture.m_u64ConfigRevision;
    check(fixture.engine.aiOpenAiConfigPut(fixture.m_strAdmin, fixture.m_strSession,
                                          jsSave, "cv37-qc-model").m_nStatus == 200,
          "cv37：保存同步 QC 所用 R4 Chat 模型");
    const auto saved = fixture.engine.aiOpenAiConfigGet();
    jsModel["revision"] = saved.m_jsBody.at("revision");
    jsModel["sha256"] = saved.m_jsBody.at("activation_sha256");
    const std::string strWorkerUser = idOf('6');
    (void)applyCommandForTest(fixture.engine, cmd::encodeCreateWebUser(
        strWorkerUser, "qc-worker", "qc-worker", "unused-hash", "QC Worker", fixture.m_i64Now, false));
    WebUserProjectRecord grant;
    grant.m_strUserId = strWorkerUser;
    grant.m_strProjectId = fixture.m_strProject;
    grant.m_jsPermissions = Json::array({"data.read", "data.convert"});
    grant.m_bCanWrite = true;
    check(fixture.meta().putGeneric(MetaState::cfMeta(), keyUserProject(strWorkerUser, fixture.m_strProject),
                                    encodeUserProject(grant)), "cv37：Worker 项目权限");
    const auto registration = fixture.engine.aiRegisterWorker(fixture.m_strAdmin, fixture.m_strSession,
        Json{{"user_id", strWorkerUser}, {"project_id", fixture.m_strProject}, {"enabled", true}}, "cv37-qc-register");
    check(registration.m_nStatus == 201, "cv37：登记非管理员 Worker");
    const auto strWorkerId = registration.m_jsBody.at("worker_registration_id").get<std::string>();
    const auto u64Revision = registration.m_jsBody.at("revision").get<std::uint64_t>();
    const std::string strGeneration = std::to_string(u64Revision);
    const Json jsActivation{
        {"expected_revision", 0}, {"authorization_generation", "1"},
        {"profile", {{"id", "recorded-qc-sync"}, {"kind", "qc"}}}, {"config", jsModel},
        {"worker", {{"registration_id", strWorkerId}, {"registration_revision", u64Revision},
                    {"credential_generation", strGeneration}}},
        {"camera_keys", Json::array({vCameraKeys[0], vCameraKeys[1], vCameraKeys[2]})},
        {"labels", Json::array()},
        {"window", {{"window_us", 15949000}, {"input_mode", "image"}, {"max_calls_per_attempt", 1},
                    {"max_output_tokens", 4096}}},
        {"evidence", {{"source", "local_admin_provisioned"}, {"kind", "operator_declaration"},
                       {"artifact_sha256", digestOf('e')}, {"attested_by", fixture.m_strAdmin},
                       {"attested_at_ms", fixture.m_i64Now - 1000}, {"expires_at_ms", fixture.m_i64Now + 3600000},
                       {"base_url", jsModel.at("base_url")}, {"model", jsModel.at("model")},
                       {"config_sha256", jsModel.at("sha256")}, {"credential_generation", strGeneration}}}};
    const auto activated = fixture.engine.aiProjectActivationPut(fixture.m_strAdmin, fixture.m_strSession,
        fixture.m_strProject, jsActivation, "cv37-qc-activate", true);
    check(activated.m_nStatus == 200, "cv37：三路同步整集激活 " + dumpJson(activated.m_jsBody));
    Json jsTooManyCameras = jsActivation;
    jsTooManyCameras["expected_revision"] = 1;
    jsTooManyCameras["authorization_generation"] = "2";
    jsTooManyCameras["camera_keys"] = Json::array({vCameraKeys[0], vCameraKeys[1], vCameraKeys[2], "extra"});
    check(fixture.engine.aiProjectActivationPut(fixture.m_strAdmin, fixture.m_strSession,
                                                fixture.m_strProject, jsTooManyCameras,
                                                "cv37-qc-too-many-cameras", true).m_nStatus == 400,
          "cv37：相机不是恰好三路被拒");
    Json jsQcCredential{{"expected_registration_revision", u64Revision},
                        {"expires_at_ms", fixture.m_i64Now + 300000}, {"purpose", "qc"}};
    const auto credential = fixture.engine.aiWorkerCredentialIssue(fixture.m_strAdmin, fixture.m_strSession,
        strWorkerId, jsQcCredential, "cv37-qc-credential");
    check(credential.m_nStatus == 201, "cv37：签发 QC Worker 凭据");
    const auto strWorkerToken = credential.m_jsBody.at("token").get<std::string>();
    fixture.engine.stop();

    auto config = fixture.m_config;
    config.m_nPort = pickFreeLoopbackPort();
    sp::ApiService api(config);
    std::string strError;
    check(api.startEngine(strError), "cv37：HTTP 引擎 " + strError);
    sp::Server server(config, api.buildRouter(), api, &api.store());
    server.start();
    std::thread threadServer([&server]() { server.run(); });
    const std::vector<std::pair<std::string, std::string>> vReviewerHeaders{
        {"Cookie", config.m_strWebAuthCookieName + "=" + strReviewerToken}, {"X-CSRF-Token", strCsrf}};
    auto request = [&](const std::string &strMethod, const std::string &strPath, bool bWorker,
                       const Json &jsBody = nullptr, const std::string &strKey = "") {
        const std::string strBody = jsBody.is_null() ? "" : dumpJson(jsBody);
        if (bWorker) return httpRequest(config.m_nPort, strMethod, strPath, strWorkerToken, strKey, strBody);
        return httpRequest(config.m_nPort, strMethod, strPath, "", strKey, strBody, vReviewerHeaders);
    };
    try {
        const auto cap = request("GET", "/v1/ai/capability", false);
        const auto jsCap = parseJsonStrict(cap.m_strBody, "cv37 capability");
        check(cap.m_nStatus == 200 && jsCap.value("qc_enabled", false) &&
              jsCap.value("qc_scope", std::string()) == "episode_sync" &&
              jsCap.contains("qc_camera_keys") && jsCap.at("qc_camera_keys").size() == 3 &&
              jsCap.value("qc_max_window_us", uint64_t{0}) == 15949000 &&
              jsCap.value("qc_max_items", uint64_t{0}) == ai::kAiTaskStoreMaxQcSegments,
              "cv37：三路整集能力使用公共任务协议容量");
        const std::string strFlowPath = "/v1/quality/packages/" + fixture.m_input.m_strPackage +
            "/episodes/" + std::to_string(fixture.m_input.m_u64Episode);
        const auto jsFlowBefore = parseJsonStrict(request("GET", strFlowPath, false).m_strBody,
                                                  "cv37 flow before inference");
        Json jsCreate = qcAdmissionBody(fixture);
        jsCreate["end_us"] = 15949000;
        jsCreate["modalities"] = Json::array({"image"});
        jsCreate["config_revision"] = jsModel.at("revision");
        jsCreate["activation_policy_digest"] = jsCap.at("qc_activation_policy_digest");
        jsCreate["activation_generation"] = jsCap.at("qc_activation_generation");
        jsCreate["qc_target"] = {{"submission_id", fixture.m_input.m_strSubmissionId}, {"round", 2},
                                 {"annotation_digest", fixture.m_input.m_strAnnotationDigest},
                                 {"qc_ref_sha256", fixture.m_input.m_strReportSha}};
        jsCreate["lease_token"] = strReviewLease;
        jsCreate["qc_scope"] = "episode_sync";
        Json jsMissingScope = jsCreate;
        jsMissingScope.erase("qc_scope");
        check(request("POST", "/v1/ai-tasks", false, jsMissingScope,
                      "cv37-missing-scope").m_nStatus == 400,
              "cv37：同步策略下未显式携带 qc_scope=episode_sync 被拒");
        Json jsBadStart = jsCreate;
        jsBadStart["start_us"] = 1000000;
        check(request("POST", "/v1/ai-tasks", false, jsBadStart, "cv37-bad-start").m_nStatus == 400,
              "cv37：同步整集拒绝非零起点");
        const auto created = request("POST", "/v1/ai-tasks", false, jsCreate, "cv37-valid-qc");
        check(created.m_nStatus == 201, "cv37：十三段三路同步任务入队 " + created.m_strBody);
        const auto jsCreated = parseJsonStrict(created.m_strBody, "cv37 create");
        const auto strTaskId = jsCreated.at("task_id").get<std::string>();
        const auto strWindowId = jsCreated.at("window_id").get<std::string>();
        const std::string strTaskPath = "/v1/ai-tasks/" + strTaskId;
        const std::string strWindowPath = strTaskPath + "/windows/" + strWindowId;

        // 旧 Worker 发现（无 schema 3 头）必须跳过同步任务；新发现返回 schema 3。
        const auto oldDiscovery = request("GET", "/v1/ai-tasks/next-qc", true);
        check(oldDiscovery.m_nStatus == 204, "cv37：旧发现跳过三路同步任务");
        const auto syncDiscovery = httpRequest(
            config.m_nPort, "GET", "/v1/ai-tasks/next-qc", strWorkerToken, "", "",
            {{"X-AI-Claim-Schema", "3"}});
        const auto jsCandidate = parseJsonStrict(syncDiscovery.m_strBody, "cv37 queue");
        check(syncDiscovery.m_nStatus == 200 &&
              jsCandidate.value("task_id", std::string()) == strTaskId &&
              jsCandidate.value("claim_schema_version", 0) == 3,
              "cv37：新发现返回 schema 3 候选");
        const auto oldClaim = request("POST", strTaskPath + "/claim", true,
                                      Json{{"schema_version", 2}});
        check(oldClaim.m_nStatus == 400 &&
              parseJsonStrict(oldClaim.m_strBody, "cv37 old claim")["error"].value(
                  "code", std::string()) == "ai_claim_schema_mismatch",
              "cv37：旧 Worker schema 2 领取同步任务被拒");
        const auto claimed = request("POST", strTaskPath + "/claim", true,
                                     Json{{"schema_version", 3}});
        check(claimed.m_nStatus == 200, "cv37：同步任务 schema 3 领取");
        const auto jsClaimed = parseJsonStrict(claimed.m_strBody, "cv37 claim");
        check(jsClaimed.value("schema_version", 0) == 3 &&
              jsClaimed.at("execution").at("cameras").size() == 3 &&
              jsClaimed.at("execution").at("qc_segments").size() == 13,
              "cv37：描述符含三路 cameras 和全部 13 段");
        const auto strTaskLease = jsClaimed.at("lease_token").get<std::string>();
        const std::vector<std::pair<std::string, std::string>> vHeaders{
            {"X-AI-Task-ID", strTaskId}, {"X-AI-Lease-Token", strTaskLease}};
        for (std::size_t nIndex = 0; nIndex < vCameraBlobs.size(); ++nIndex) {
            const auto camera = httpRequest(config.m_nPort, "GET",
                                            "/v1/blobs/" + vCameraBlobs[nIndex],
                                            strWorkerToken, "", "", vHeaders);
            check(camera.m_nStatus == 200 && camera.m_strBody == vCameraBytes[nIndex],
                  "cv37：租约允许读取授权相机 " + std::to_string(nIndex));
        }
        const auto foreign = httpRequest(config.m_nPort, "GET", "/v1/blobs/" + idOf('f'),
                                         strWorkerToken, "", "", vHeaders);
        check(foreign.m_nStatus == 403, "cv37：租约拒绝授权范围外 Blob");

        const std::vector<std::uint64_t> vSampleTimes{
            0, 1000000, 6000000, 10000000, 13000000};
        Json jsEvidence{
            {"schema_version", 2},
            {"task_id", strTaskId},
            {"task_kind", ai::aiTaskKindCode(AiTaskKind::kQcAdvisory)},
            {"prompt_task_kind", "QC_SEGMENT_REVIEW"},
            {"episode_id", std::to_string(fixture.m_input.m_u64Episode)},
            {"window", Json{{"start_us", 0}, {"end_us", 15949000}}},
            {"source", Json{{"package_id", fixture.m_input.m_strPackage}, {"version", 3},
                            {"manifest_digest", manifestDigestOf(fixture.m_input.annotationManifest())}}},
            {"preview", Json{{"package_id", fixture.m_input.m_strPreviewPackage},
                             {"version", fixture.m_input.m_u64PreviewVersion},
                             {"manifest_digest", manifestDigestOf(jsPreviewManifest)}}},
            {"preview_index", Json{{"blob_id", fixture.m_input.m_strPreviewIndexBlobId},
                                   {"sha256", sha256Hex(strIndexBytes)}}},
            {"cameras", jsCameras},
            {"frame_count", vSampleTimes.size() * 3},
            {"frames", Json::array()},
            {"extractor_version", "ai-materializer@1.0.0"}};
        auto evidenceId = [](std::size_t nIndex) {
            return sha256Hex("sync-evidence-" + std::to_string(nIndex)).substr(0, 32);
        };
        for (std::size_t nTriplet = 0; nTriplet < vSampleTimes.size(); ++nTriplet) {
            for (std::size_t nCamera = 0; nCamera < 3; ++nCamera) {
                const std::size_t nFrame = nTriplet * 3 + nCamera;
                // 合法偏移：source-sample=40ms、media-source=30ms（media-sample=70ms）。
                // 旧“media vs sample”会误拒；新校验分别对 source/sample、media/source。
                const std::uint64_t u64SourceTime = vSampleTimes[nTriplet] + 40000;
                const std::uint64_t u64MediaPts = u64SourceTime + 30000;
                jsEvidence["frames"].push_back(Json{
                    {"evidence_id", evidenceId(nFrame)},
                    {"part_ordinal", nFrame + 1},
                    {"source_frame_index", nFrame},
                    {"source_time_us", u64SourceTime},
                    {"media_pts_us", u64MediaPts},
                    {"jpeg_sha256", digestOf('3')},
                    {"width", 8},
                    {"height", 8},
                    {"camera_key", vCameraKeys[nCamera]},
                    {"sample_time_us", vSampleTimes[nTriplet]}});
            }
        }
        const Json jsGoodEvidence = jsEvidence;
        Json jsWrongCamera = jsEvidence;
        std::swap(jsWrongCamera["cameras"][0], jsWrongCamera["cameras"][1]);
        Json jsWrongBegin{{"attempt", 1}, {"lease_digest", sha256Hex(strTaskLease)},
                          {"call_key", idOf('2')}, {"request_digest", digestOf('3')},
                          {"evidence_digest", jsonDigest(jsWrongCamera)},
                          {"evidence_manifest", jsWrongCamera}};
        const auto wrongBegin = httpRequest(
            config.m_nPort, "POST", strWindowPath + "/begin-call", strWorkerToken, "",
            dumpJson(jsWrongBegin), {{"X-AI-Claim-Schema", "3"}});
        check(wrongBegin.m_nStatus == 409,
              "cv37：相机顺序错误的证据清单被拒");
        Json jsMissingCoverage = jsEvidence;
        jsMissingCoverage["frames"] = Json::array();
        for (std::size_t nFrame = 0; nFrame < 12; ++nFrame) {
            jsMissingCoverage["frames"].push_back(jsEvidence["frames"][nFrame]);
        }
        jsMissingCoverage["frame_count"] = 12;
        Json jsMissingBegin{{"attempt", 1}, {"lease_digest", sha256Hex(strTaskLease)},
                            {"call_key", idOf('2')}, {"request_digest", digestOf('3')},
                            {"evidence_digest", jsonDigest(jsMissingCoverage)},
                            {"evidence_manifest", jsMissingCoverage}};
        const auto missingBegin = httpRequest(
            config.m_nPort, "POST", strWindowPath + "/begin-call", strWorkerToken, "",
            dumpJson(jsMissingBegin), {{"X-AI-Claim-Schema", "3"}});
        check(missingBegin.m_nStatus == 409,
              "cv37：缺少末段采样点的证据清单被拒（不是只看相机）");
        // 媒体 PTS 伪装：单帧均在共享采样 40ms 内，但三元组内两两差 80ms，必须拒绝。
        Json jsForgedMedia = jsEvidence;
        jsForgedMedia["frames"][10]["media_pts_us"] = 10040000;
        jsForgedMedia["frames"][11]["media_pts_us"] = 9960000;
        Json jsForgedBegin{{"attempt", 1}, {"lease_digest", sha256Hex(strTaskLease)},
                           {"call_key", idOf('2')}, {"request_digest", digestOf('3')},
                           {"evidence_digest", jsonDigest(jsForgedMedia)},
                           {"evidence_manifest", jsForgedMedia}};
        const auto forgedBegin = httpRequest(
            config.m_nPort, "POST", strWindowPath + "/begin-call", strWorkerToken, "",
            dumpJson(jsForgedBegin), {{"X-AI-Claim-Schema", "3"}});
        check(forgedBegin.m_nStatus == 409,
              "cv37：三元组媒体 PTS 伪造 80ms 差被拒");
        const Json jsBegin{{"attempt", 1}, {"lease_digest", sha256Hex(strTaskLease)},
                           {"call_key", idOf('2')}, {"request_digest", digestOf('3')},
                           {"evidence_digest", jsonDigest(jsGoodEvidence)},
                           {"evidence_manifest", jsGoodEvidence}};
        const auto started = httpRequest(
            config.m_nPort, "POST", strWindowPath + "/begin-call", strWorkerToken, "",
            dumpJson(jsBegin), {{"X-AI-Claim-Schema", "3"}});
        check(started.m_nStatus == 200 &&
                  parseJsonStrict(started.m_strBody, "cv37 call").value("authorized", false),
              "cv37：15 帧证据三元组一次 begin 覆盖 13 段");
        Json jsResult = jsBegin;
        jsResult.erase("evidence_manifest");
        jsResult["outcome"] = "SUCCEEDED";
        const std::string strEvents = "eabcd" + strExtraEvents;
        const std::vector<std::size_t> vEvidenceFrame{1, 3, 7, 11, 14};
        Json jsItems = Json::array();
        for (std::size_t nIndex = 0; nIndex < strEvents.size(); ++nIndex) {
            const std::size_t nFrame = nIndex < vEvidenceFrame.size() ? vEvidenceFrame[nIndex] : 14;
            jsItems.push_back(Json{
                {"event_id", idOf(strEvents[nIndex])},
                {"status", "SUPPORTED"},
                {"conclusion", "synthetic evidence"},
                {"evidence_ids", Json::array({evidenceId(nFrame)})},
                {"recommendation", nullptr},
                {"confidence", 0.5}});
        }
        jsResult["result"] = {{"schema_version", 2}, {"task_kind", "QC_SEGMENT_REVIEW"},
            {"episode_id", std::to_string(fixture.m_input.m_u64Episode)}, {"window_id", strWindowId},
            {"items", jsItems}, {"limitations", Json::array()}};
        const auto recorded = request("POST", strWindowPath + "/result", true, jsResult);
        check(recorded.m_nStatus == 200, "cv37：同步结果封套回传 " + recorded.m_strBody);
        const auto projected = request("GET", strTaskPath + "/result", false);
        const auto jsResultView = parseJsonStrict(projected.m_strBody, "cv37 projection");
        bool bLocalized = projected.m_nStatus == 200 &&
                          jsResultView.value("applicable", false) &&
                          jsResultView.at("items").size() == 13;
        if (bLocalized) {
            std::map<std::string, std::string> mapCamera;
            for (const Json &jsItem : jsResultView.at("items")) {
                const auto &jsRef = jsItem.at("evidence_refs").at(0);
                mapCamera[jsItem.value("event_id", std::string())] =
                    jsRef.at("source").value("camera_key", std::string());
            }
            bLocalized = mapCamera[idOf('e')] == vCameraKeys[1] &&
                         mapCamera[idOf('c')] == vCameraKeys[2] &&
                         mapCamera[idOf('d')] == vCameraKeys[2];
        }
        check(bLocalized,
              "cv37：结果证据按帧相机逐条定位（非全局单相机）");
        const auto jsFlowAfter = parseJsonStrict(request("GET", strFlowPath, false).m_strBody,
                                                 "cv37 flow after inference");
        for (const char *szField : {"state", "revision", "qc_ref", "machine_decision"}) {
            check(jsFlowBefore.contains(szField) == jsFlowAfter.contains(szField) &&
                  (!jsFlowBefore.contains(szField) || jsFlowBefore.at(szField) == jsFlowAfter.at(szField)),
                  std::string("cv37：不改变规则质检或审核状态：") + szField);
        }
    } catch (const std::exception &exception) {
        check(false, std::string("cv37：三路同步整集 HTTP 链未闭环：") + exception.what());
    }
    server.stop();
    threadServer.join();
    fs::remove_all(pathRoot, ecRemove);
}

// 标注整集授权：宽窗口创建、超过批准窗口拒绝，以及换代后的旧任务绑定 stale。
void testProductionAnnotationWideWindowAndStale() {
    const fs::path pathRoot = fs::path("/tmp/opencode") /
        ("sp-ai-annotation-wide-" + std::to_string(static_cast<long long>(::getpid())));
    std::error_code ecRemove;
    fs::remove_all(pathRoot, ecRemove);
    ServerFixture fixture(pathRoot, true);
    fixture.m_input.m_strProject = idOf('4');
    fixture.m_input.m_strPackage = idOf('5');
    fixture.m_input.m_strPreviewPackage = idOf('6');
    fixture.m_input.m_strQcPackage = idOf('7');
    fixture.m_input.m_strHdf5Package = idOf('9');
    fixture.m_input.m_u64EpisodeDurationUs = 15949000;
    fixture.m_input.m_vEpisodeEvents = Json::array(
        {Json{{"event_id", idOf('a')}, {"kind", "interval"},
              {"label_id", idOf('9')}, {"start_us", 500000}, {"end_us", 2500000},
              {"attrs", Json{{"arm", "left"}}}},
         Json{{"event_id", idOf('b')}, {"kind", "interval"},
              {"label_id", idOf('9')}, {"start_us", 5000000}, {"end_us", 7000000}},
         Json{{"event_id", idOf('c')}, {"kind", "interval"},
              {"label_id", idOf('9')}, {"start_us", 9000000}, {"end_us", 11000000}},
         Json{{"event_id", idOf('d')}, {"kind", "interval"},
              {"label_id", idOf('9')}, {"start_us", 12000000}, {"end_us", 15000000}}});
    fixture.m_input.m_strAnnotationDigest =
        sha256Hex(fixture.m_input.annotationJsonl());
    fixture.start();
    fixture.clearAnnotationBase();

    const std::string strCameraPath = "previews/000007/front.mp4";
    const std::string strCameraBlob = idOf('8');
    fixture.storeBlob(strCameraBlob, "wide annotation camera bytes");
    Json jsIndex = fixture.m_input.previewIndexJson(15949000);
    jsIndex["episodes"][0]["cameras"]["front"] = strCameraPath;
    jsIndex["episodes"][0]["camera_durations_us"]["front"] = 15949000;
    fixture.storeBlob(fixture.m_input.m_strPreviewIndexBlobId, dumpJson(jsIndex));
    Json jsPreviewManifest = fixture.m_input.previewManifest();
    jsPreviewManifest["entries"].push_back(
        Json{{"path", strCameraPath}, {"role", "raw"}, {"blob_id", strCameraBlob}});
    seedVersion(fixture.meta(), fixture.m_input.m_strPreviewPackage,
                fixture.m_input.m_u64PreviewVersion, "PUBLISHED", jsPreviewManifest,
                fixture.m_input.m_strPackage, 1, fixture.m_input.m_u64PreviewVersion);

    Json jsModel{{"base_url", ai::kOpenAiNamedBaseUrl},
                 {"protocol", ai::kOpenAiChatCompletionsProtocol},
                 {"model", "deepseek-v4.1-flash"},
                 {"expected_response_model", "deepseek-v4.1-flash"},
                 {"output_mode", ai::kOpenAiOutputModePromptJson},
                 {"chat_token_field", ai::kOpenAiChatTokenFieldMaxTokens}};
    Json jsSave = jsModel;
    jsSave["expected_revision"] = fixture.m_u64ConfigRevision;
    check(fixture.engine.aiOpenAiConfigPut(fixture.m_strAdmin, fixture.m_strSession,
                                          jsSave, "wide-annotation-model")
                  .m_nStatus == 200,
          "宽标注：保存 R4 Chat 配置");
    const auto saved = fixture.engine.aiOpenAiConfigGet();
    jsModel["revision"] = saved.m_jsBody.at("revision");
    jsModel["sha256"] = saved.m_jsBody.at("activation_sha256");

    const std::string strWorkerUser = idOf('3');
    (void)applyCommandForTest(fixture.engine, cmd::encodeCreateWebUser(
        strWorkerUser, "wide-worker", "wide-worker", "unused-hash", "Wide Worker",
        fixture.m_i64Now, false));
    WebUserProjectRecord grant;
    grant.m_strUserId = strWorkerUser;
    grant.m_strProjectId = fixture.m_strProject;
    grant.m_jsPermissions = Json::array({"data.read", "data.convert"});
    grant.m_bCanWrite = true;
    check(fixture.meta().putGeneric(MetaState::cfMeta(),
                                    keyUserProject(strWorkerUser, fixture.m_strProject),
                                    encodeUserProject(grant)),
          "宽标注：Worker 项目权限");
    const auto registration = fixture.engine.aiRegisterWorker(
        fixture.m_strAdmin, fixture.m_strSession,
        Json{{"user_id", strWorkerUser}, {"project_id", fixture.m_strProject},
             {"enabled", true}},
        "wide-annotation-register");
    check(registration.m_nStatus == 201, "宽标注：登记专用 Worker");
    const auto strWorkerId =
        registration.m_jsBody.at("worker_registration_id").get<std::string>();
    const auto u64Revision = registration.m_jsBody.at("revision").get<std::uint64_t>();
    const std::string strGeneration = std::to_string(u64Revision);
    Json jsActivation{
        {"expected_revision", 0}, {"authorization_generation", "1"},
        {"profile", {{"id", "wide-annotation"}, {"kind", "annotation"}}},
        {"config", jsModel},
        {"worker", {{"registration_id", strWorkerId},
                    {"registration_revision", u64Revision},
                    {"credential_generation", strGeneration}}},
        {"camera", "front"},
        {"labels", Json::array({Json{{"label_id", idOf('9')}, {"kind", "interval"}}})},
        {"window", {{"window_us", 15949000},
                    {"input_mode", "image"},
                    {"max_calls_per_attempt", 1},
                    {"max_output_tokens", 4096}}},
        {"evidence", {{"source", "local_admin_provisioned"},
                       {"kind", "operator_declaration"},
                       {"artifact_sha256", digestOf('e')},
                       {"attested_by", fixture.m_strAdmin},
                       {"attested_at_ms", fixture.m_i64Now - 1000},
                       {"expires_at_ms", fixture.m_i64Now + 3600000},
                       {"base_url", jsModel.at("base_url")},
                       {"model", jsModel.at("model")},
                       {"config_sha256", jsModel.at("sha256")},
                       {"credential_generation", strGeneration}}}};
    const auto activated = fixture.engine.aiProjectActivationPut(
        fixture.m_strAdmin, fixture.m_strSession, fixture.m_strProject, jsActivation,
        "wide-annotation-activate");
    check(activated.m_nStatus == 200,
          "宽标注：15.949 秒授权写入 " + dumpJson(activated.m_jsBody));
    auto activationGet = fixture.engine.aiProjectActivationGet(fixture.m_strProject);
    check(activationGet.m_nStatus == 200 &&
              activationGet.m_jsBody.value("enabled", false) &&
              activationGet.m_jsBody.at("window").value("window_us", uint64_t{0}) ==
                  15949000,
          "宽标注：授权读取保留实际窗口");
    const auto capability = fixture.engine.aiCapability(fixture.m_strProject);
    check(capability.m_nStatus == 200 &&
              capability.m_jsBody.value("max_window_us", uint64_t{0}) == 15949000,
          "宽标注：能力投影返回已批准窗口而非 60 秒上限，便于工作台识别越权 "
          + dumpJson(capability.m_jsBody));

    Json jsCreate{
        {"package_id", fixture.m_input.m_strPackage},
        {"source_version", 3},
        {"source_manifest_digest", manifestDigestOf(fixture.m_input.annotationManifest())},
        {"episode_index", fixture.m_input.m_u64Episode},
        {"task_kind", "ANNOTATION_CANDIDATE"},
        {"start_us", 0},
        {"end_us", 15949000},
        {"modalities", Json::array({"image"})},
        {"config_revision", jsModel.at("revision")},
        {"outbound_consent", true},
        {"activation_policy_digest", activationGet.m_jsBody.at("policy_digest")},
        {"activation_generation", "1"}};
    const auto created = fixture.engine.aiCreateTaskAdmission(
        fixture.m_strProject, jsCreate, fixture.m_strAdmin, fixture.m_strSession,
        "wide-annotation-create");
    check(created.m_nStatus == 201,
          "宽标注：整集窗口创建任务 " + dumpJson(created.m_jsBody));
    const std::string strTaskId = created.m_jsBody.value("task_id", std::string());
    check(!strTaskId.empty(), "宽标注：创建响应包含任务 ID");

    Json jsNextGeneration = jsActivation;
    jsNextGeneration["expected_revision"] = 1;
    jsNextGeneration["authorization_generation"] = "2";
    check(fixture.engine
                  .aiProjectActivationPut(fixture.m_strAdmin, fixture.m_strSession,
                                          fixture.m_strProject, jsNextGeneration,
                                          "wide-annotation-generation")
                  .m_nStatus == 200,
          "宽标注：同材料换代成功");
    Json jsCredential{{"expected_registration_revision", u64Revision},
                      {"expires_at_ms", fixture.m_i64Now + 300000}};
    const auto credential = fixture.engine.aiWorkerCredentialIssue(
        fixture.m_strAdmin, fixture.m_strSession, strWorkerId, jsCredential,
        "wide-annotation-credential");
    check(credential.m_nStatus == 201, "宽标注：签发专用 Worker 凭据");
    const auto claim = fixture.engine.aiClaimTaskV2(
        fixture.m_strProject, strTaskId, Json{{"schema_version", 2}}, strWorkerUser,
        tokenDigest(credential.m_jsBody.at("token").get<std::string>()));
    check(claim.m_nStatus == 409 && claim.m_jsBody.contains("error") &&
              claim.m_jsBody["error"].value("code", std::string()) == "ai_stale",
          "宽标注：旧代际绑定的任务领取返回 ai_stale " + dumpJson(claim.m_jsBody));

    Json jsNarrower = jsNextGeneration;
    jsNarrower["expected_revision"] = 2;
    jsNarrower["authorization_generation"] = "3";
    jsNarrower["window"]["window_us"] = 10000000;
    check(fixture.engine
                  .aiProjectActivationPut(fixture.m_strAdmin, fixture.m_strSession,
                                          fixture.m_strProject, jsNarrower,
                                          "wide-annotation-narrower")
                  .m_nStatus == 200,
          "宽标注：缩小批准窗口需要新代际并成功");
    activationGet = fixture.engine.aiProjectActivationGet(fixture.m_strProject);
    Json jsOverApproved = jsCreate;
    jsOverApproved["activation_policy_digest"] =
        activationGet.m_jsBody.at("policy_digest");
    jsOverApproved["activation_generation"] = "3";
    const auto rejected = fixture.engine.aiCreateTaskAdmission(
        fixture.m_strProject, jsOverApproved, fixture.m_strAdmin, fixture.m_strSession,
        "wide-annotation-over-approved");
    check(rejected.m_nStatus == 400 && rejected.m_jsBody.contains("error") &&
              rejected.m_jsBody["error"].value("message", std::string()).find(
                  "批准上限") != std::string::npos,
          "宽标注：任务窗口超过批准窗口拒绝 " + dumpJson(rejected.m_jsBody));

    fixture.engine.stop();
    fs::remove_all(pathRoot, ecRemove);
}

void testResultWrongVersionHalt() {
    check(cmd::minimumCommandVersionForOp(cmd::kAiTaskClaimV1) ==
              cmd::kAiOpenAiCommandVersion &&
              cmd::minimumCommandVersionForOp(cmd::kAiWindowBeginCallV1) ==
                  cmd::kAiOpenAiCommandVersion &&
              cmd::minimumCommandVersionForOp(cmd::kAiWindowResultV1) ==
                  cmd::kAiOpenAiCommandVersion,
          "cv27：claim/begin-call/result 精确登记");
    const fs::path pathRoot = std::filesystem::path("/tmp/opencode") /
                              ("sp-ai-tasks-result-cv-" + std::to_string(static_cast<long long>(
                                                             ::getpid())));
    std::error_code ecRemove;
    std::filesystem::remove_all(pathRoot, ecRemove);
    sp::Config config = makeEngineConfig(pathRoot / "cv");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "result cv：引擎启动");
    waitEngineLeader(engine, "result cv");
    const std::string strHalted = applyCommandForTest(
        engine, dumpJson(Json{{"op", cmd::kAiWindowResultV1}, {"cv", 26}}));
    check(strHalted.find("apply_halted") != std::string::npos && engine.applyHalted(),
          "cv27：ai_window_result_v1 的 cv26 halt");
    engine.stop();
    std::filesystem::remove_all(pathRoot, ecRemove);
}

void testWrongVersionHalt() {
    const fs::path pathRoot = std::filesystem::path("/tmp/opencode") /
                              ("sp-ai-tasks-cv-" + std::to_string(static_cast<long long>(
                                                     ::getpid())));
    std::error_code ecRemove;
    std::filesystem::remove_all(pathRoot, ecRemove);
    sp::Config config = makeEngineConfig(pathRoot / "cv");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "cv：引擎启动");
    waitEngineLeader(engine, "cv");
    const std::string strHalted = applyCommandForTest(
        engine, dumpJson(Json{{"op", cmd::kAiTaskCreateV1}, {"cv", 26}}));
    check(strHalted.find("apply_halted") != std::string::npos && engine.applyHalted(),
          "cv：ai_task_create_v1 只接受 cv27，cv26 halt");
    engine.stop();
    std::filesystem::remove_all(pathRoot, ecRemove);
}

// ---------------------------------------------------------------------------
// 录制的隔离服务（--serve-recorded）：只从 owner-only staging 读取真实资产，
// 在一次性 mkdtemp 存储里播种已发布数据，然后以精确回环端口启动真实 ApiService。
//
// 边界：
//   - 不打开任何既有存储；调用方不能指定 STORAGE_ROOT。
//   - 不访问外部网络、不读取 R4 凭据、不写入 :18080/:5173 等保留端口。
//   - 程序令牌只写入 0600 文件，绝不写 stdout/stderr。
//   - 不预建 AI 任务；创建仍走真实 POST /v1/ai-tasks。
// ---------------------------------------------------------------------------

namespace {

volatile std::sig_atomic_t g_nRecordedServeStop = 0;

void recordedServeStopHandler(int) { g_nRecordedServeStop = 1; }

int recordedServeFail(const std::string &strMessage) {
    std::cerr << "serve-recorded: " << strMessage << "\n";
    return 1;
}

bool isLowerHexN(const std::string &strValue, std::size_t nLength) {
    if (strValue.size() != nLength) return false;
    for (const unsigned char byValue : strValue) {
        if (!((byValue >= '0' && byValue <= '9') ||
              (byValue >= 'a' && byValue <= 'f'))) {
            return false;
        }
    }
    return true;
}

std::optional<uint64_t> jsonUint(const Json &jsValue) {
    if (jsValue.is_number_unsigned()) return jsValue.get<uint64_t>();
    if (jsValue.is_number_integer()) {
        const int64_t i64Value = jsValue.get<int64_t>();
        if (i64Value >= 0) return static_cast<uint64_t>(i64Value);
    }
    return std::nullopt;
}

bool isSafeRelativePath(const std::string &strValue) {
    if (strValue.empty() || strValue.front() == '/' || strValue.front() == '\\') return false;
    if (strValue.find('\\') != std::string::npos ||
        strValue.find("://") != std::string::npos) {
        return false;
    }
    for (const unsigned char byValue : strValue) {
        if (byValue < 0x20 || byValue > 0x7e) return false;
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

bool checkOwnerOnlyDir(const fs::path &pathDir, std::string &strError) {
    struct stat stDir{};
    if (::lstat(pathDir.c_str(), &stDir) != 0) {
        strError = "staging 目录不可访问";
        return false;
    }
    if (!S_ISDIR(stDir.st_mode)) {
        strError = "staging 必须是目录（不接受符号链接）";
        return false;
    }
    if (stDir.st_uid != ::geteuid()) {
        strError = "staging 目录不属于当前用户";
        return false;
    }
    if ((stDir.st_mode & 077u) != 0u) {
        strError = "staging 目录必须是 owner-only（0700）";
        return false;
    }
    return true;
}

bool readOwnerOnlyFile(const fs::path &pathFile, std::size_t nMaxBytes, std::string &strOut,
                       std::string &strError) {
    struct stat stFile{};
    if (::lstat(pathFile.c_str(), &stFile) != 0) {
        strError = "资产文件不可访问：" + pathFile.string();
        return false;
    }
    if (!S_ISREG(stFile.st_mode)) {
        strError = "资产必须是普通文件（不接受符号链接）：" + pathFile.string();
        return false;
    }
    if (stFile.st_uid != ::geteuid()) {
        strError = "资产文件不属于当前用户：" + pathFile.string();
        return false;
    }
    if ((stFile.st_mode & 077u) != 0u) {
        strError = "资产文件必须是 owner-only（0600）：" + pathFile.string();
        return false;
    }
    if (stFile.st_size <= 0 ||
        static_cast<uint64_t>(stFile.st_size) > static_cast<uint64_t>(nMaxBytes)) {
        strError = "资产大小超出上限：" + pathFile.string();
        return false;
    }
    const int nFd = ::open(pathFile.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (nFd < 0) {
        strError = "资产打开失败：" + pathFile.string();
        return false;
    }
    strOut.resize(static_cast<std::size_t>(stFile.st_size));
    std::size_t nRead = 0;
    while (nRead < strOut.size()) {
        const ssize_t nChunk = ::read(nFd, strOut.data() + nRead, strOut.size() - nRead);
        if (nChunk < 0) {
            if (errno == EINTR) continue;
            (void)::close(nFd);
            strError = "资产读取失败：" + pathFile.string();
            return false;
        }
        if (nChunk == 0) break;
        nRead += static_cast<std::size_t>(nChunk);
    }
    (void)::close(nFd);
    if (nRead != strOut.size()) {
        strError = "资产读取不完整：" + pathFile.string();
        return false;
    }
    return true;
}

bool writeOwnerOnlyFile(const fs::path &pathFile, const std::string &strBytes,
                        std::string &strError) {
    const int nFd = ::open(pathFile.c_str(),
                           O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (nFd < 0) {
        strError = "输出文件已存在或无法创建：" + pathFile.string();
        return false;
    }
    if (::fchmod(nFd, 0600) != 0) {
        (void)::close(nFd);
        (void)::unlink(pathFile.c_str());
        strError = "输出文件权限设置失败：" + pathFile.string();
        return false;
    }
    std::size_t nWritten = 0;
    while (nWritten < strBytes.size()) {
        const ssize_t nChunk = ::write(nFd, strBytes.data() + nWritten,
                                      strBytes.size() - nWritten);
        if (nChunk < 0) {
            if (errno == EINTR) continue;
            (void)::close(nFd);
            (void)::unlink(pathFile.c_str());
            strError = "输出文件写入失败：" + pathFile.string();
            return false;
        }
        nWritten += static_cast<std::size_t>(nChunk);
    }
    if (::fsync(nFd) != 0) {
        (void)::close(nFd);
        (void)::unlink(pathFile.c_str());
        strError = "输出文件落盘失败：" + pathFile.string();
        return false;
    }
    (void)::close(nFd);
    return true;
}

bool readRandomProgramToken(std::string &strToken, std::string &strError) {
    const int nFd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (nFd < 0) {
        strError = "/dev/urandom 不可用";
        return false;
    }
    unsigned char arrBytes[64];
    std::size_t nRead = 0;
    while (nRead < sizeof(arrBytes)) {
        const ssize_t nChunk = ::read(nFd, arrBytes + nRead, sizeof(arrBytes) - nRead);
        if (nChunk < 0) {
            if (errno == EINTR) continue;
            (void)::close(nFd);
            strError = "随机令牌读取失败";
            return false;
        }
        if (nChunk == 0) break;
        nRead += static_cast<std::size_t>(nChunk);
    }
    (void)::close(nFd);
    if (nRead != sizeof(arrBytes)) {
        strError = "随机令牌字节不足";
        return false;
    }
    static const char *szHex = "0123456789abcdef";
    strToken.clear();
    strToken.reserve(128);
    for (const unsigned char byValue : arrBytes) {
        strToken.push_back(szHex[(byValue >> 4) & 0x0fu]);
        strToken.push_back(szHex[byValue & 0x0fu]);
    }
    return true;
}

std::string deriveRecordedId(const std::string &strLabel) {
    return sha256Hex("sp-ai-recorded-browser/" + strLabel).substr(0, 32);
}

int runRecordedServe(const std::string &strStagingArg, int nPort, bool bProductionMode) {
    const fs::path pathStaging(strStagingArg);
    if (!pathStaging.is_absolute()) {
        return recordedServeFail("staging 必须是绝对路径");
    }
    std::string strError;
    if (!checkOwnerOnlyDir(pathStaging, strError)) return recordedServeFail(strError);
    if (nPort < 1024 || nPort > 65535) {
        return recordedServeFail("端口必须是 1024-65535 的高位回环端口");
    }
    if (nPort == 18080 || nPort == 5173 || nPort == 4173 || nPort == 15173) {
        return recordedServeFail("拒绝保留端口");
    }

    const fs::path pathVideo = pathStaging / "episode.mp4";
    const fs::path pathEpisode = pathStaging / "episode-index.json";
    const fs::path pathLabels = pathStaging / "labels.json";
    const fs::path pathAnnotation = pathStaging / "annotation.jsonl";
    std::string strVideoBytes;
    std::string strEpisodeBytes;
    std::string strLabelsBytes;
    std::string strAnnotationBytes;
    if (!readOwnerOnlyFile(pathVideo, 64ULL << 20, strVideoBytes, strError)) {
        return recordedServeFail(strError);
    }
    if (!readOwnerOnlyFile(pathEpisode, 4ULL << 20, strEpisodeBytes, strError)) {
        return recordedServeFail(strError);
    }
    if (!readOwnerOnlyFile(pathLabels, 1ULL << 20, strLabelsBytes, strError)) {
        return recordedServeFail(strError);
    }
    if (!readOwnerOnlyFile(pathAnnotation, 16ULL << 20, strAnnotationBytes, strError)) {
        return recordedServeFail(strError);
    }

    Json jsEpisode;
    Json jsLabels;
    AnnotationJsonlDoc annotationDoc;
    try {
        jsEpisode = parseJsonStrict(strEpisodeBytes, "episode-index");
        jsLabels = parseJsonStrict(strLabelsBytes, "labels");
        annotationDoc = parseAnnotationJsonl(strAnnotationBytes);
    } catch (const std::exception &errorParse) {
        return recordedServeFail(std::string("夹具资产 JSON 非法：") + errorParse.what());
    }
    if (!jsEpisode.is_object()) return recordedServeFail("episode-index 必须是对象");
    if (!jsLabels.is_array() || jsLabels.empty()) {
        return recordedServeFail("labels 必须是非空数组");
    }
    if (!annotationDoc.m_bHasEpisodeRecord || annotationDoc.m_jsEvents.empty()) {
        return recordedServeFail("annotation.jsonl 缺少 episode 记录或事件");
    }

    const auto optEpisodeIndex = jsEpisode.contains("episode_index")
                                     ? jsonUint(jsEpisode["episode_index"])
                                     : std::nullopt;
    if (!optEpisodeIndex.has_value() || *optEpisodeIndex != 0) {
        return recordedServeFail("episode-index.episode_index 必须为 0");
    }
    const auto optDuration = jsEpisode.contains("duration_us")
                                 ? jsonUint(jsEpisode["duration_us"])
                                 : std::nullopt;
    if (!optDuration.has_value() || *optDuration != 5000000) {
        return recordedServeFail("episode-index.duration_us 必须为 5000000");
    }
    const auto optFrameCount = jsEpisode.contains("frame_count")
                                   ? jsonUint(jsEpisode["frame_count"])
                                   : std::nullopt;
    if (!optFrameCount.has_value() || *optFrameCount == 0) {
        return recordedServeFail("episode-index.frame_count 非法");
    }
    const auto iterFrames = jsEpisode.find("frame_timestamps_us");
    if (iterFrames == jsEpisode.end() || !iterFrames->is_array() ||
        iterFrames->empty()) {
        return recordedServeFail("episode-index.frame_timestamps_us 必须是非空数组");
    }
    Json jsFrames = Json::array();
    uint64_t u64LastFrame = 0;
    bool bFirstFrame = true;
    for (const Json &jsFrame : *iterFrames) {
        const auto optFrame = jsonUint(jsFrame);
        if (!optFrame.has_value()) return recordedServeFail("frame_timestamps_us 含非法值");
        if (!bFirstFrame && *optFrame <= u64LastFrame) {
            return recordedServeFail("frame_timestamps_us 必须严格升序");
        }
        bFirstFrame = false;
        u64LastFrame = *optFrame;
        jsFrames.push_back(*optFrame);
    }
    if (jsFrames.size() != *optFrameCount) {
        return recordedServeFail("frame_timestamps_us 数量与 frame_count 不一致");
    }
    const auto iterCameras = jsEpisode.find("cameras");
    if (iterCameras == jsEpisode.end() || !iterCameras->is_object() ||
        iterCameras->size() != 1u) {
        return recordedServeFail("episode-index.cameras 必须恰好包含一个相机");
    }
    std::string strCameraKey;
    std::string strCameraPath;
    for (const auto &item : iterCameras->items()) {
        if (!item.value().is_string() ||
            !isSafeRelativePath(item.value().get<std::string>())) {
            return recordedServeFail("episode-index.cameras 路径非法");
        }
        strCameraKey = item.key();
        strCameraPath = item.value().get<std::string>();
    }
    if (strCameraKey.empty() || strCameraPath.empty()) {
        return recordedServeFail("episode-index.cameras 为空");
    }
    const uint64_t u64DurationUs = *optDuration;

    const std::string strProject = deriveRecordedId("project");
    const std::string strAdmin = deriveRecordedId("admin");
    const std::string strCreator = deriveRecordedId("creator");
    const std::string strWorker = deriveRecordedId("worker");
    const std::string strDatasetPackage = deriveRecordedId("dataset-package");
    const std::string strSourcePackage = deriveRecordedId("source-package");
    const std::string strPreviewPackage = deriveRecordedId("preview-package");
    const std::string strQcPackage = deriveRecordedId("qc-package");
    const std::string strVideoBlob = deriveRecordedId("video-blob");
    const std::string strAnnotationBlob = deriveRecordedId("annotation-blob");
    const std::string strIndexBlob = deriveRecordedId("index-blob");
    const std::string strReportBlob = deriveRecordedId("report-blob");
    const std::string strConversionReportBlob =
        deriveRecordedId("conversion-report-blob");
    const std::string strSubmissionId = deriveRecordedId("submission");
    const std::set<std::string> setIds = {
        strProject,       strAdmin,          strCreator,     strWorker,
        strDatasetPackage, strSourcePackage, strPreviewPackage, strQcPackage,
        strVideoBlob,     strAnnotationBlob, strIndexBlob,   strReportBlob,
        strConversionReportBlob, strSubmissionId};
    if (setIds.size() != 14u || !isLowerHexN(strProject, 32)) {
        return recordedServeFail("派生 ID 冲突或形状非法");
    }

    AnnotationLabelSetRecord labelSet;
    labelSet.m_strProjectId = strProject;
    labelSet.m_u64Revision = 1;
    std::set<std::string> setLabelIds;
    for (const Json &jsLabel : jsLabels) {
        if (!jsLabel.is_object() || !jsLabel.contains("label_id") ||
            !jsLabel["label_id"].is_string() ||
            !isLowerHexN(jsLabel["label_id"].get<std::string>(), 32) ||
            !jsLabel.contains("name") || !jsLabel["name"].is_string() ||
            jsLabel["name"].get<std::string>().empty()) {
            return recordedServeFail("labels 条目非法");
        }
        if (!setLabelIds.insert(jsLabel["label_id"].get<std::string>()).second) {
            return recordedServeFail("labels 含重复 label_id");
        }
        AnnotationLabel label;
        label.m_strLabelId = jsLabel["label_id"].get<std::string>();
        label.m_strName = jsLabel["name"].get<std::string>();
        label.m_strColor = jsLabel.contains("color") && jsLabel["color"].is_string()
                               ? jsLabel["color"].get<std::string>()
                               : "#888888";
        label.m_bActive = !(jsLabel.contains("active") && jsLabel["active"].is_boolean() &&
                            !jsLabel["active"].get<bool>());
        labelSet.m_vLabels.push_back(label);
    }

    std::set<std::string> setEventIds;
    for (const Json &jsEvent : annotationDoc.m_jsEvents) {
        const auto optStart = jsEvent.contains("start_us") ? jsonUint(jsEvent["start_us"])
                                                           : std::nullopt;
        const auto optEnd = jsEvent.contains("end_us") ? jsonUint(jsEvent["end_us"])
                                                       : std::nullopt;
        if (!optStart.has_value() || !optEnd.has_value()) {
            return recordedServeFail("annotation.jsonl 事件缺少起止时间");
        }
        const uint64_t u64Start = *optStart;
        const uint64_t u64End = *optEnd;
        const std::string strEventId = jsEvent.value("event_id", std::string());
        const std::string strLabelId = jsEvent.value("label_id", std::string());
        const std::string strKind = jsEvent.value("kind", std::string());
        if (!isLowerHexN(strEventId, 32) || !isLowerHexN(strLabelId, 32) ||
            setLabelIds.find(strLabelId) == setLabelIds.end() ||
            (strKind != "interval" && strKind != "point") || u64Start > u64End ||
            u64End > u64DurationUs ||
            (strKind == "point" && u64Start != u64End) ||
            (strKind == "interval" && u64Start == u64End)) {
            return recordedServeFail("annotation.jsonl 事件非法");
        }
        if (!setEventIds.insert(strEventId).second) {
            return recordedServeFail("annotation.jsonl 事件 ID 重复");
        }
    }

    const std::string strAnnotationPath = "annotations/v2/episode-000000.jsonl";
    const std::string strRawVideoPath =
        "videos/" + strCameraKey + "/episode_000000.mp4";
    if (!isSafeRelativePath(strRawVideoPath)) {
        return recordedServeFail("相机键不能构成安全 raw 路径");
    }
    const std::string strAnnotationSha = sha256Hex(strAnnotationBytes);
    const std::string strVideoSha = sha256Hex(strVideoBytes);

    char arrTemplate[] = "/tmp/opencode/sp-ai-recorded-serve-XXXXXX";
    char *szTempRoot = ::mkdtemp(arrTemplate);
    if (szTempRoot == nullptr) return recordedServeFail("mkdtemp 失败");
    const fs::path pathTempRoot(szTempRoot);
    const fs::path pathEngineRoot = pathTempRoot / "engine";
    (void)::chmod(pathTempRoot.c_str(), 0700);

    ServerFixture fixture(pathEngineRoot, bProductionMode);
    fixture.m_strProject = strProject;
    if (!fixture.engine.start()) return recordedServeFail("播种引擎启动失败");
    waitEngineLeader(fixture.engine, "录制服务播种");
    std::string strReadyDetail;
    if (!fixture.engine.ready(strReadyDetail)) {
        fixture.engine.stop();
        return recordedServeFail("播种引擎未就绪：" + strReadyDetail);
    }
    fixture.m_i64Now = currentEpochMs();
    const int64_t i64Now = fixture.m_i64Now;
    const auto pairAdmin = seedAdminAndSession(fixture.engine, strAdmin, "recorded-admin",
                                               i64Now - 1000, i64Now + 3600000);
    const std::string strAdminSession = pairAdmin.second;
    if (!fixture.meta().putProject(strProject,
                                   dumpJson({{"project_id", strProject},
                                             {"project_name", "Recorded AI Browser Fixture"}}))) {
        fixture.engine.stop();
        return recordedServeFail("项目记录写入失败");
    }
    (void)applyCommandForTest(
        fixture.engine, cmd::encodeCreateWebUser(strCreator, "recorded-creator",
                                                 "recorded-creator", "unused-hash",
                                                 "Recorded Creator", i64Now - 1000, false));
    (void)applyCommandForTest(
        fixture.engine, cmd::encodeCreateWebUser(strWorker, "recorded-worker",
                                                 "recorded-worker", "unused-hash",
                                                 "Recorded Worker", i64Now - 1000, false));
    const EngineResult creatorGrant = fixture.engine.workflowRequest(
        strProject, strAdmin, strAdminSession, "user-permissions",
        Json{{"user_id", strCreator},
             {"target_project_id", strProject},
             {"permissions", Json::array({"annotation.edit", "quality.review"})}},
        "idem-recorded-grant-creator");
    if (creatorGrant.m_nStatus != 200) {
        fixture.engine.stop();
        return recordedServeFail("creator 项目权限授予失败");
    }
    const EngineResult workerGrant = fixture.engine.workflowRequest(
        strProject, strAdmin, strAdminSession, "user-permissions",
        Json{{"user_id", strWorker},
             {"target_project_id", strProject},
             {"permissions", Json::array({"data.convert"})}},
        "idem-recorded-grant-worker");
    if (workerGrant.m_nStatus != 200) {
        fixture.engine.stop();
        return recordedServeFail("worker data.convert 授予失败");
    }

    std::string strCreatorToken;
    std::string strWorkerToken;
    if (!readRandomProgramToken(strCreatorToken, strError)) {
        fixture.engine.stop();
        return recordedServeFail(strError);
    }
    if (!bProductionMode) {
        if (!readRandomProgramToken(strWorkerToken, strError)) {
            fixture.engine.stop();
            return recordedServeFail(strError);
        }
        if (strCreatorToken == strWorkerToken) {
            fixture.engine.stop();
            return recordedServeFail("程序令牌重复");
        }
        fixture.seedBearerSession(strProject, strWorker, strWorkerToken);
    }
    fixture.seedBearerSession(strProject, strCreator, strCreatorToken);

    const Json jsConfigBody = {
        {"expected_revision", 0},
        {"base_url", ai::kOpenAiNamedBaseUrl},
        {"protocol", ai::kOpenAiChatCompletionsProtocol},
        {"model", "deepseek-v4.1-flash"},
        {"expected_response_model", "deepseek-v4.1-flash"},
        {"output_mode", ai::kOpenAiOutputModePromptJson},
        {"chat_token_field", ai::kOpenAiChatTokenFieldMaxTokens}};
    const EngineResult configResult = fixture.engine.aiOpenAiConfigPut(
        strAdmin, strAdminSession, jsConfigBody, "idem-recorded-config");
    if (configResult.m_nStatus != 200) {
        fixture.engine.stop();
        return recordedServeFail("R4/chat_completions 配置写入失败");
    }
    const auto optConfig = fixture.meta().getGeneric(MetaState::cfMeta(),
                                                     ai::kOpenAiConfigCurrentKey);
    if (!optConfig.has_value()) {
        fixture.engine.stop();
        return recordedServeFail("配置记录读取失败");
    }
    Json jsStoredConfig;
    try {
        jsStoredConfig = parseJsonStrict(*optConfig, "ai config");
    } catch (const std::exception &) {
        fixture.engine.stop();
        return recordedServeFail("配置记录不可解析");
    }
    const uint64_t u64ConfigRevision = jsStoredConfig.value("revision", uint64_t{0});
    if (u64ConfigRevision == 0 ||
        jsStoredConfig.value("protocol", std::string()) !=
            ai::kOpenAiChatCompletionsProtocol ||
        jsStoredConfig.value("output_mode", std::string()) !=
            ai::kOpenAiOutputModePromptJson ||
        jsStoredConfig.value("chat_token_field", std::string()) !=
            ai::kOpenAiChatTokenFieldMaxTokens ||
        jsStoredConfig.value("base_url", std::string()) != ai::kOpenAiNamedBaseUrl ||
        jsStoredConfig.value("model", std::string()) != "deepseek-v4.1-flash") {
        fixture.engine.stop();
        return recordedServeFail("配置记录与预期 R4/chat_completions 不一致");
    }
    const std::string strConfigDigest = jsonDigest(jsStoredConfig);

    const EngineResult featureRead = fixture.engine.aiGetFeatures();
    const uint64_t u64FeatureRevision =
        featureRead.m_nStatus == 200 ? featureRead.m_jsBody.value("revision", uint64_t{0})
                                     : 0;
    const EngineResult featureResult = fixture.engine.aiSetFeatures(
        strAdmin, strAdminSession,
        Json{{"expected_revision", u64FeatureRevision},
             {"profile_enabled", true},
             {"annotation_enabled", true},
             {"qc_enabled", true}},
        "idem-recorded-features");
    if (featureResult.m_nStatus != 200) {
        fixture.engine.stop();
        return recordedServeFail("AI 能力开关写入失败");
    }
    if (!bProductionMode &&
        !fixture.engine.enableAiIsolatedExecutionForTest(strProject)) {
        fixture.engine.stop();
        return recordedServeFail("隔离执行测试闸门写入失败");
    }
    const EngineResult workerResult = fixture.engine.aiRegisterWorker(
        strAdmin, strAdminSession,
        Json{{"user_id", strWorker},
             {"project_id", strProject},
             {"enabled", true},
             {"can_check_profiles", false}},
        "idem-recorded-worker");
    if (workerResult.m_nStatus != 201) {
        fixture.engine.stop();
        return recordedServeFail("worker 登记失败");
    }
    if (bProductionMode) {
        const std::string strRegistrationId =
            workerResult.m_jsBody.value("worker_registration_id", std::string());
        const uint64_t u64RegistrationRevision =
            workerResult.m_jsBody.value("revision", uint64_t{0});
        if (!isLowerHexN(strRegistrationId, 32) || u64RegistrationRevision == 0) {
            fixture.engine.stop();
            return recordedServeFail("worker 登记响应缺少 ID/revision");
        }
        const std::string strGeneration = std::to_string(u64RegistrationRevision);
        ai::AiProjectConfigSnapshot configSnapshot;
        configSnapshot.m_u64Revision = u64ConfigRevision;
        configSnapshot.m_strBaseUrl = jsStoredConfig.value("base_url", std::string());
        configSnapshot.m_strProtocol = jsStoredConfig.value("protocol", std::string());
        configSnapshot.m_strModel = jsStoredConfig.value("model", std::string());
        configSnapshot.m_strExpectedResponseModel =
            jsStoredConfig.value("expected_response_model", std::string());
        configSnapshot.m_strOutputMode = jsStoredConfig.value("output_mode", std::string());
        configSnapshot.m_strChatTokenField =
            jsStoredConfig.value("chat_token_field", std::string());
        configSnapshot.m_strSha256 = ai::aiProjectConfigDigest(configSnapshot);
        Json jsActivationLabels = Json::array();
        for (const AnnotationLabel &label : labelSet.m_vLabels) {
            if (!label.m_bActive) continue;
            jsActivationLabels.push_back(
                Json{{"label_id", label.m_strLabelId}, {"kind", "interval"}});
        }
        const Json jsActivationBody = {
            {"expected_revision", 0},
            {"authorization_generation", "1"},
            {"profile",
             Json{{"id", "recorded-production-annotation"},
                  {"kind", ai::kAiProjectActivationProfileKindAnnotation}}},
            {"config",
             Json{{"revision", configSnapshot.m_u64Revision},
                  {"sha256", configSnapshot.m_strSha256},
                  {"base_url", configSnapshot.m_strBaseUrl},
                  {"protocol", configSnapshot.m_strProtocol},
                  {"model", configSnapshot.m_strModel},
                  {"expected_response_model", configSnapshot.m_strExpectedResponseModel},
                  {"output_mode", configSnapshot.m_strOutputMode},
                  {"chat_token_field", configSnapshot.m_strChatTokenField}}},
            {"worker",
             Json{{"registration_id", strRegistrationId},
                  {"registration_revision", u64RegistrationRevision},
                  {"credential_generation", strGeneration}}},
            {"camera", strCameraKey},
            {"labels", jsActivationLabels},
            {"window",
             Json{{"window_us", u64DurationUs},
                  {"input_mode", ai::kAiProjectActivationInputModeImage},
                  {"max_calls_per_attempt", 1},
                  {"max_output_tokens", 256}}},
            {"evidence",
             Json{{"source", ai::kAiProjectActivationEvidenceSourceLocalAdmin},
                  {"kind", ai::kAiProjectActivationEvidenceKindOperatorDeclaration},
                  {"artifact_sha256",
                   sha256Hex("sp-ai-recorded-production-operator-declaration")},
                  {"attested_by", strAdmin},
                  {"attested_at_ms", i64Now - 1000},
                  {"expires_at_ms", i64Now + 3600000},
                  {"base_url", configSnapshot.m_strBaseUrl},
                  {"model", configSnapshot.m_strModel},
                  {"config_sha256", configSnapshot.m_strSha256},
                  {"credential_generation", strGeneration}}}};
        const EngineResult activationResult = fixture.engine.aiProjectActivationPut(
            strAdmin, strAdminSession, strProject, jsActivationBody,
            "idem-recorded-activation");
        if (activationResult.m_nStatus != 200) {
            fixture.engine.stop();
            return recordedServeFail("cv33 项目激活写入失败（" +
                                     std::to_string(activationResult.m_nStatus) + "）");
        }
        const EngineResult activationGet =
            fixture.engine.aiProjectActivationGet(strProject);
        if (activationGet.m_nStatus != 200 ||
            !activationGet.m_jsBody.value("enabled", false)) {
            fixture.engine.stop();
            return recordedServeFail("cv33 项目激活读取未启用");
        }
        const EngineResult credentialResult = fixture.engine.aiWorkerCredentialIssue(
            strAdmin, strAdminSession, strRegistrationId,
            Json{{"expected_registration_revision", u64RegistrationRevision},
                 {"expires_at_ms", i64Now + 3600000}},
            "idem-recorded-credential");
        if (credentialResult.m_nStatus != 201) {
            fixture.engine.stop();
            return recordedServeFail("专用 worker 凭据签发失败（" +
                                     std::to_string(credentialResult.m_nStatus) + "）");
        }
        strWorkerToken = credentialResult.m_jsBody.value("token", std::string());
        if (!isLowerHexN(strWorkerToken, 128)) {
            fixture.engine.stop();
            return recordedServeFail("专用 worker 凭据形状非法");
        }
    }

    const std::string strReportBytes = [&annotationDoc, &strProject, &strSourcePackage,
                                        &strAnnotationSha, u64DurationUs]() {
        Json jsSegments = Json::array();
        for (const Json &jsEvent : annotationDoc.m_jsEvents) {
            jsSegments.push_back(Json{{"event_id", jsEvent.value("event_id", "")},
                                      {"start_us", jsEvent.value("start_us", uint64_t{0})},
                                      {"end_us", jsEvent.value("end_us", uint64_t{0})}});
        }
        (void)u64DurationUs;
        return dumpJson(
            Json{{"schema_version", 1},
                 {"kind", "qc_report"},
                 {"mode", "recorded_fixture_baseline"},
                 {"generated_by", "sp-recorded-serve"},
                 {"note", "Isolated seeded QC reference derived from the staged "
                          "annotation JSONL; not model output."},
                 {"project_id", strProject},
                 {"package_id", strSourcePackage},
                 {"version", 1},
                 {"episode_index", 0},
                 {"annotation_digest", strAnnotationSha},
                 {"segments", jsSegments}});
    }();
    const std::string strReportSha = sha256Hex(strReportBytes);
    const std::string strConversionReportBytes = dumpJson(Json{
        {"schema_version", 1},
        {"kind", "conversion_report"},
        {"mode", "recorded_fixture_baseline"},
        {"note", "Fixture provenance only: digests cover the staged assets. "
                 "This is not a real HDF5 conversion."},
        {"provenance",
         Json{{"hdf5_digest", strVideoSha},
              {"lerobot_digest", strAnnotationSha},
              {"converter_version", "hdf5-to-lerobot-v3@1.0.0"}}}});

    fixture.storeBlob(strVideoBlob, strVideoBytes);
    fixture.storeBlob(strAnnotationBlob, strAnnotationBytes);
    fixture.storeBlob(strReportBlob, strReportBytes);
    fixture.storeBlob(strConversionReportBlob, strConversionReportBytes);

    const Json jsRawEntry = Json{{"path", strRawVideoPath},
                                 {"role", "raw"},
                                 {"blob_id", strVideoBlob}};
    const Json jsAnnotationEntry = Json{{"path", strAnnotationPath},
                                        {"role", kAnnotationRole},
                                        {"blob_id", strAnnotationBlob}};
    const Json jsConversionReportEntry = Json{
        {"path", "conversion/report.json"},
        {"role", "report"},
        {"blob_id", strConversionReportBlob}};
    Json jsSourceManifest =
        manifestWithEntries({jsRawEntry, jsAnnotationEntry, jsConversionReportEntry});
    jsSourceManifest["metadata"] =
        Json{{"tags", Json{{"converted_by", "hdf5-to-lerobot-v3@1.0.0"}}}};
    std::string strRawDigest;
    try {
        strRawDigest = rawMappingDigest(jsSourceManifest["entries"]);
    } catch (const std::exception &errorDigest) {
        fixture.engine.stop();
        return recordedServeFail(std::string("源 Manifest 指纹失败：") + errorDigest.what());
    }

    Json jsIndexEpisode = jsEpisode;
    jsIndexEpisode["episode_index"] = 0;
    const Json jsPreviewIndex = {
        {"schema_version", 1},
        {"source",
         Json{{"package_id", strSourcePackage},
              {"version", 1},
              {"raw_digest", strRawDigest}}},
        {"episodes", Json::array({jsIndexEpisode})}};
    const std::string strIndexBytes = dumpJson(jsPreviewIndex);
    fixture.storeBlob(strIndexBlob, strIndexBytes);
    const std::string strIndexSha = sha256Hex(strIndexBytes);

    auto fnBlobOk = [&fixture, &strProject](const std::string &strBlobId,
                                            const std::string &strBytes) {
        const auto optObject = fixture.meta().getObject(strBlobId);
        return optObject.has_value() && optObject->m_strTenant == strProject &&
               optObject->m_eState == ObjectState::kCommitted &&
               optObject->m_strSha256 == sha256Hex(strBytes) &&
               optObject->m_u64Size == strBytes.size();
    };
    if (!fnBlobOk(strVideoBlob, strVideoBytes) ||
        !fnBlobOk(strAnnotationBlob, strAnnotationBytes) ||
        !fnBlobOk(strReportBlob, strReportBytes) ||
        !fnBlobOk(strConversionReportBlob, strConversionReportBytes) ||
        !fnBlobOk(strIndexBlob, strIndexBytes)) {
        fixture.engine.stop();
        return recordedServeFail("Blob 对象元数据与真实摘要不一致");
    }

    seedPackage(fixture.meta(), strProject, strDatasetPackage, 1);
    seedVersion(fixture.meta(), strDatasetPackage, 1, "PUBLISHED",
                manifestWithEntries({jsRawEntry}), strDatasetPackage, 1, 1);
    seedPackage(fixture.meta(), strProject, strSourcePackage, 1);
    seedVersion(fixture.meta(), strSourcePackage, 1, "PUBLISHED", jsSourceManifest,
                strDatasetPackage, 1, 1);
    const Json jsPreviewManifest = manifestWithEntries(
        {Json{{"path", "previews/index.json"},
              {"role", "auxiliary"},
              {"blob_id", strIndexBlob}},
         Json{{"path", strCameraPath}, {"role", "raw"}, {"blob_id", strVideoBlob}}});
    seedPackage(fixture.meta(), strProject, strPreviewPackage, 1);
    seedVersion(fixture.meta(), strPreviewPackage, 1, "PUBLISHED", jsPreviewManifest,
                strSourcePackage, 1, 1);
    const Json jsQcManifest = manifestWithEntries(
        {Json{{"path", "qc/episodes/000000/report.json"},
              {"role", "report"},
              {"blob_id", strReportBlob}}});
    seedPackage(fixture.meta(), strProject, strQcPackage, 1);
    seedVersion(fixture.meta(), strQcPackage, 1, "PUBLISHED", jsQcManifest,
                strSourcePackage, 1, 1);
    seedWorkspace(fixture.meta(), strProject, strSourcePackage, 1, strRawDigest,
                  strPreviewPackage, 1, strIndexBlob, "READY");
    seedEpisode(fixture.meta(), strProject, strSourcePackage, 0, 1);
    if (!fixture.meta().putGeneric(MetaState::cfMeta(), keyAnnotationLabels(strProject),
                                   encodeAnnotationLabels(labelSet))) {
        fixture.engine.stop();
        return recordedServeFail("标签集写入失败");
    }

    Json jsFlow = submissionFlow(strProject, strSourcePackage, 0, "AWAITING_REVIEW", 1,
                                 strSubmissionId, strAnnotationSha, 1, strAnnotationPath);
    jsFlow["qc_ref"] = qcRefFor(strQcPackage, 1, strSourcePackage, 1, strAnnotationSha,
                                strReportSha, strReportBlob, "recorded-fixture-rules-v1");
    seedFlow(fixture.meta(), strProject, strSourcePackage, 0, jsFlow);

    const Json jsFixture = {
        {"mode", "live"},
        {"fixture_label", "测试夹具 · 实时模型"},
        {"project_id", strProject},
        {"user_id", strCreator},
        {"worker_user_id", strWorker},
        {"package_id", strSourcePackage},
        {"version", 1},
        {"source_version", 1},
        {"episode", 0},
        {"duration_us", u64DurationUs},
        {"frames", jsFrames},
        {"frame_count", *optFrameCount},
        {"labels", jsLabels},
        {"qc_flow", jsFlow},
        {"segments", annotationDoc.m_jsEvents},
        {"preview_video_file", pathVideo.string()}};
    const fs::path pathFixture = pathStaging / "fixture.json";
    const fs::path pathCreatorAuth = pathStaging / "creator-auth.json";
    const fs::path pathWorkerSession = pathStaging / "worker-session";
    if (!writeOwnerOnlyFile(pathFixture, dumpJson(jsFixture), strError)) {
        fixture.engine.stop();
        return recordedServeFail(strError);
    }
    const Json jsCreatorAuth = {{"bearer", strCreatorToken}};
    if (!writeOwnerOnlyFile(pathCreatorAuth, dumpJson(jsCreatorAuth), strError) ||
        !writeOwnerOnlyFile(pathWorkerSession, strWorkerToken, strError)) {
        fixture.engine.stop();
        return recordedServeFail(strError);
    }

    fixture.engine.stop();
    sp::Config config = fixture.m_config;
    config.m_strListenAddress = "127.0.0.1";
    config.m_nPort = nPort;
    sp::ApiService api(config);
    std::string strApiError;
    if (!api.startEngine(strApiError)) {
        return recordedServeFail("ApiService 引擎启动失败：" + strApiError);
    }
    sp::Router router = api.buildRouter();
    sp::Server server(config, std::move(router), api, &api.store());
    try {
        server.start();
    } catch (const std::exception &errorStart) {
        return recordedServeFail(std::string("回环端口绑定失败：") + errorStart.what());
    }
    std::thread threadServer([&server]() { server.run(); });

    const RawHttpResponse sourceVersionResponse = httpRequest(
        nPort, "GET", "/v1/packages/" + strSourcePackage + "/versions/1",
        strCreatorToken, std::string(), std::string());
    const RawHttpResponse qcVersionResponse = httpRequest(
        nPort, "GET", "/v1/packages/" + strQcPackage + "/versions/1", strCreatorToken,
        std::string(), std::string());
    const RawHttpResponse capabilityResponse = httpRequest(
        nPort, "GET", "/v1/ai/capability", strCreatorToken, std::string(), std::string());
    if (sourceVersionResponse.m_nStatus != 200 || qcVersionResponse.m_nStatus != 200 ||
        capabilityResponse.m_nStatus != 200) {
        server.stop();
        threadServer.join();
        return recordedServeFail("本地回环夹具路由自检失败（source=" +
                                 std::to_string(sourceVersionResponse.m_nStatus) +
                                 " qc=" + std::to_string(qcVersionResponse.m_nStatus) +
                                 " capability=" +
                                 std::to_string(capabilityResponse.m_nStatus) + ")");
    }
    Json jsCapability;
    try {
        jsCapability = parseJsonStrict(capabilityResponse.m_strBody, "capability");
    } catch (const std::exception &) {
        jsCapability = Json::object();
    }
    std::vector<std::string> vCapabilityGaps;
    for (const char *szKey : {"config_revision", "base_url", "model", "max_window_us"}) {
        if (!jsCapability.contains(szKey)) vCapabilityGaps.emplace_back(szKey);
    }
    if (!vCapabilityGaps.empty()) {
        std::cerr << "serve-recorded: warning: capability 缺少 "
                  << [&vCapabilityGaps]() {
                         std::string strOut;
                         for (const std::string &strKey : vCapabilityGaps) {
                             if (!strOut.empty()) strOut += ",";
                             strOut += strKey;
                         }
                         return strOut;
                     }()
                  << "（主引擎 lane 依赖；本地路由本身已 200）\n";
    }

    const Json jsServeInfo = {
        {"ready", true},
        {"port", nPort},
        {"listen", "127.0.0.1"},
        {"store_root", pathEngineRoot.string()},
        {"fixture_file", pathFixture.string()},
        {"creator_auth_file", pathCreatorAuth.string()},
        {"worker_session_file", pathWorkerSession.string()},
        {"project_id", strProject},
        {"user_id", strCreator},
        {"worker_user_id", strWorker},
        {"package_id", strSourcePackage},
        {"preview_package_id", strPreviewPackage},
        {"qc_package_id", strQcPackage},
        {"source_version", 1},
        {"config_revision", u64ConfigRevision},
        {"protocol", ai::kOpenAiChatCompletionsProtocol},
        {"output_mode", ai::kOpenAiOutputModePromptJson},
        {"base_url", ai::kOpenAiNamedBaseUrl},
        {"model", "deepseek-v4.1-flash"}};
    if (!writeOwnerOnlyFile(pathStaging / "serve-info.json", dumpJson(jsServeInfo),
                            strError)) {
        server.stop();
        threadServer.join();
        return recordedServeFail(strError);
    }

    std::cerr << "serve-recorded: ready on 127.0.0.1:" << nPort << " fixture="
              << pathFixture.string() << " store=" << pathEngineRoot.string() << "\n";
    g_nRecordedServeStop = 0;
    (void)std::signal(SIGINT, recordedServeStopHandler);
    (void)std::signal(SIGTERM, recordedServeStopHandler);
    while (g_nRecordedServeStop == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    server.stop();
    threadServer.join();
    std::cerr << "serve-recorded: stopped\n";
    return 0;
}

}  // namespace

int runEngineAiTasksUnitTests(const fs::path &pathRoot) {
    (void)pathRoot;
    testCreateAnnotationAndGet();
    testAdmissionMethod();
    testAdmissionOverHttp();
    testIsolatedClaimScopedBlobHttp();
    testFrozenPreviewRebindClaim();
    testQcCreate();
    testQcStaleResult();
    testDeleteRejectsPinnedAndExpiryReleases();
    testQcSuccessOverHttp();
    testProductionQcOverHttp();
    testProductionEpisodeQcOverHttp();
    testProductionSyncQcOverHttp();
    testProductionAnnotationWideWindowAndStale();
    testWrongVersionHalt();
    testResultWrongVersionHalt();
    std::cout << (g_nEngineFailures == 0 ? "引擎全部通过" : "引擎存在失败") << ": "
              << g_nEngineChecks << " 项检查，失败 " << g_nEngineFailures << " 项\n";
    return g_nEngineFailures;
}

}  // namespace

int main(int argc, char **argv) {
    if (argc == 2 && std::string(argv[1]) == "--frozen-preview-rebind") {
        logConfigure("", "", LogLevel::kWarn);
        testFrozenPreviewRebindClaim();
        const int nCode = g_nEngineFailures == 0 ? 0 : 1;
        if (nCode == 0) std::cout << "preview-rebind: " << g_nEngineChecks << " checks passed\n";
        logShutdown();
        return nCode;
    }
    if (argc == 2 && std::string(argv[1]) == "--production-qc") {
        logConfigure("", "", LogLevel::kWarn);
        testProductionQcOverHttp();
        const int nCode = g_nEngineFailures == 0 ? 0 : 1;
        if (nCode == 0) std::cout << "cv35: " << g_nEngineChecks << " checks passed\n";
        logShutdown();
        return nCode;
    }
    if (argc == 2 && std::string(argv[1]) == "--production-qc-episode") {
        logConfigure("", "", LogLevel::kWarn);
        testProductionEpisodeQcOverHttp();
        const int nCode = g_nEngineFailures == 0 ? 0 : 1;
        if (nCode == 0) std::cout << "cv36: " << g_nEngineChecks << " checks passed\n";
        logShutdown();
        return nCode;
    }
    if (argc == 2 && std::string(argv[1]) == "--production-qc-sync-episode") {
        logConfigure("", "", LogLevel::kWarn);
        testProductionSyncQcOverHttp();
        const int nCode = g_nEngineFailures == 0 ? 0 : 1;
        if (nCode == 0) std::cout << "cv37: " << g_nEngineChecks << " checks passed\n";
        logShutdown();
        return nCode;
    }
    if (argc == 4 && (std::string(argv[1]) == "--serve-recorded" ||
                      std::string(argv[1]) == "--serve-recorded-production")) {
        const bool bProductionMode =
            std::string(argv[1]) == "--serve-recorded-production";
        errno = 0;
        char *szEnd = nullptr;
        const long nParsedPort = std::strtol(argv[3], &szEnd, 10);
        if (errno != 0 || szEnd == nullptr || *szEnd != '\0' || nParsedPort < 0 ||
            nParsedPort > 65535) {
            std::cerr << "usage: engine-ai-tasks-unit "
                         "{--serve-recorded|--serve-recorded-production} "
                         "<owner-only-absolute-staging-dir> <high-loopback-port>\n";
            return 2;
        }
        return runRecordedServe(argv[2], static_cast<int>(nParsedPort), bProductionMode);
    }
    if (const char *szFailStopRoot = std::getenv("SP_ENGINE_UNIT_TICKER_FAILSTOP");
        szFailStopRoot != nullptr && *szFailStopRoot != '\0') {
        return runEngineUnitTickerFailStopChild(std::filesystem::path(szFailStopRoot));
    }
    if (seedLegacyProjectsForTest() || seedRepairSnapshotForTest() ||
        seedLegacyManifestForTest()) {
        return 0;
    }
    const char *szRoot = std::getenv("SP_ENGINE_UNIT_ROOT");
    const std::filesystem::path pathRoot =
        (szRoot != nullptr && *szRoot != '\0') ? std::filesystem::path(szRoot)
                                               : std::filesystem::path("/tmp/sp-engine-unit");
    return runEngineAiTasksUnitTests(pathRoot) == 0 ? 0 : 1;
}
