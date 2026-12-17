/**
 * @file engine_lineage_projection_unit.cpp
 * @brief 真实 MetaState 上的血缘投影 builder/写入回归（非运行期接线）。
 *
 * 覆盖：
 *   - 有序 canonical 行（visible/hidden tag）分页至 entity/edge 双 EOF；
 *   - EOF 之后同批写入 accepted canonical 变更 + mirror（游标之后插入、关闭边）；
 *   - 首迁移、repeat rebuild、严格递增目标与 exact selector CAS；
 *   - 两次 flip、失败 finish/retirement 批重试、非零旧 active 的退役记录安装；
 *   - 有界 CAS 退役删除、页进度持久化、同页重放 no-write、EOF 清除记录；
 *   - flip + 真实退役 cleanup 期间同一读快照的旧读者；
 *   - canonical/other-project/CV24 键保留；
 *   - malformed / EOF / mismatch 不产生写。
 *
 * 仅证明 builder + RocksDB 同批原子性，不证明生产接线、feature activation 或 online
 * cutover。使用外部 RocksDB 8.9.1 构建；本文件不注册 CMake、不修改共享 query lane。
 */

#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iostream>
#include <string>
#include <unistd.h>
#include <vector>

#include "common/config.h"
#include "common/jsonutil.h"
#include "engine/keycodec.h"
#include "engine/lineage_projection.h"
#include "engine/metastate.h"

namespace fs = std::filesystem;
using namespace sp;
using namespace sp::engine;
using namespace sp::engine::lineage_projection;

namespace {

int g_nFailures = 0;

void check(bool bCondition, const std::string &strWhat) {
    if (!bCondition) {
        std::cerr << "FAIL: " << strWhat << "\n";
        ++g_nFailures;
    }
}

std::string rowId(char chFill) { return std::string(32, chFill); }

std::string entityKey(const std::string &strProject, const std::string &strId) {
    return "lineage/entity/" + encodeSegment(strProject) + "/" + strId;
}

std::string edgeKey(const std::string &strProject, const std::string &strId) {
    return "lineage/edge/" + encodeSegment(strProject) + "/" + strId;
}

std::string projectionGenerationPrefix(const std::string &strProject,
                                       std::uint64_t u64Generation) {
    return std::string(kLineageProjectionNamespace) + encodeSegment(strProject) +
           "/generation/" + encodeUint64(u64Generation) + "/";
}

std::string projectionKey(const std::string &strProject, std::uint64_t u64Generation,
                          ProjectionRowFamily eFamily, const std::string &strId) {
    const char *szFamily = eFamily == ProjectionRowFamily::kEntity ? "entity/" : "edge/";
    return projectionGenerationPrefix(strProject, u64Generation) + szFamily +
           encodeSegment(strId);
}

std::string jobKey(const std::string &strProject, const std::string &strJobId) {
    return std::string(kLineageProjectionJobNamespace) + encodeSegment(strProject) + "/" +
           encodeSegment(strJobId);
}

std::string retireKey(const std::string &strProject) {
    return std::string(kLineageProjectionRetireNamespace) + encodeSegment(strProject);
}

Json readJsonOrNull(MetaState &meta, const std::string &strKey) {
    const auto optValue = meta.getGeneric(MetaState::cfMeta(), strKey);
    if (!optValue.has_value()) {
        return Json();
    }
    try {
        return parseJsonStrict(*optValue, strKey);
    } catch (const std::exception &) {
        return Json();
    }
}

std::string entityValue(const std::string &strId, std::uint64_t u64Generation,
                        const std::string &strRevisions) {
    return R"({"schema_version":1,"node_id":")" + strId +
           R"(","ref":{"kind":"episode","id":"episode-main"},"state":"KNOWN","first_seq":1,"generation":)" +
           std::to_string(u64Generation) + R"(,"revisions":)" + strRevisions + "}";
}

std::string edgeValue(const std::string &strId, std::uint64_t u64Generation,
                      const std::string &strValidTo, const std::string &strFactSha) {
    return R"({"schema_version":1,"relation_id":")" + strId +
           R"(","type":"stored_as","from_node_id":")" + rowId('f') +
           R"(","to_node_id":")" + rowId('e') +
           R"(","scope":"RECORD","input_roles":[],"record_type":"platform_package","record_id":"record-1","producer_component":"platform/package","evidence_id":"evidence-1","fact_sha256":")" +
           strFactSha + R"(","valid_from_seq":1,"valid_to_seq":)" + strValidTo +
           R"(,"generation":)" + std::to_string(u64Generation) + "}";
}

bool applyWrites(MetaState &meta, const std::vector<MetaState::RawWrite> &vWrites,
                 const std::string &strWhat) {
    if (vWrites.empty()) {
        return true;
    }
    const bool bOk = meta.applyBatch(vWrites);
    check(bOk, strWhat);
    return bOk;
}

bool readString(MetaState &meta, const std::string &strKey, std::string &strOut) {
    const auto optValue = meta.getGeneric(MetaState::cfMeta(), strKey);
    if (!optValue.has_value()) {
        return false;
    }
    strOut = *optValue;
    return true;
}

bool readString(const MetaStateReadSnapshot &snapshot, const std::string &strKey,
                std::string &strOut) {
    return snapshot.get(MetaState::cfMeta(), strKey, strOut) ==
           MetaStateReadSnapshot::LookupStatus::kOk;
}

struct PageLoopResult {
    bool m_bComplete = false;
    ProjectionCursor m_cursor;
    std::uint64_t m_u64NextPageSeq = 0;
    std::size_t m_nRows = 0;
    std::size_t m_nPuts = 0;
    std::size_t m_nDeletes = 0;
    std::size_t m_nPages = 0;
};

PageLoopResult runPages(MetaState &meta, const ProjectionJobIdentity &identity,
                        std::size_t nMaxRows) {
    PageLoopResult result;
    std::uint64_t u64ExpectedPageSeq = 0;
    while (!result.m_bComplete && result.m_nPages < 64) {
        const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
        ProjectionPageRequest request;
        request.m_identity = identity;
        request.m_u64ExpectedPageSeq = u64ExpectedPageSeq;
        request.m_cursor = result.m_cursor;
        request.m_nMaxRows = nMaxRows;
        request.m_u64MaxBytes = 4096;
        const LineageProjectionWriteResult page =
            buildLineageProjectionPage(snapshot, request);
        check(page.m_eStatus == LineageProjectionStatus::kStored,
              "page stored at seq " + std::to_string(u64ExpectedPageSeq));
        if (page.m_eStatus != LineageProjectionStatus::kStored) {
            break;
        }
        check(page.m_nRows == nMaxRows || page.m_bComplete,
              "page scans bounded canonical rows");
        check(page.m_vWrites.size() ==
                  page.m_nPuts + page.m_nDeletes + 1,
              "page writes projection rows plus job record");
        result.m_nRows += page.m_nRows;
        result.m_nPuts += page.m_nPuts;
        result.m_nDeletes += page.m_nDeletes;
        if (!applyWrites(meta, page.m_vWrites, "apply page batch")) {
            break;
        }
        result.m_cursor = page.m_cursor;
        result.m_u64NextPageSeq = page.m_u64NextPageSeq;
        result.m_bComplete = page.m_bComplete;
        u64ExpectedPageSeq = page.m_u64NextPageSeq;
        ++result.m_nPages;
    }
    return result;
}

fs::path uniqueRoot(const std::string &strSuffix) {
    return fs::temp_directory_path() /
           ("sp-lineage-projection-" + std::to_string(::getpid()) + "-" + strSuffix);
}

void runMainFlow(const fs::path &pathRoot) {
    const fs::path pathDb = pathRoot / "main";
    fs::remove_all(pathDb);
    Config config;
    config.m_pathRoot = pathDb;
    MetaState meta(config, "lineage-projection-main");
    meta.open();

    const std::string strProject = "11111111111111111111111111111111";
    const std::string strJob = "job-main";
    const std::uint64_t u64CanonicalTag = 2;
    const std::uint64_t u64Target = 101;
    const std::string strEntityVisible = rowId('1');
    const std::string strEntityHidden = rowId('2');
    const std::string strEdgeVisible = rowId('3');
    const std::string strEdgeHidden = rowId('4');
    const std::string strEntityLaterVisible = rowId('5');
    const std::string strEntityLaterHidden = rowId('6');

    const std::string strRevisions = R"([{"seq":1,"state":"PENDING_REFERENCE"},{"seq":2,"state":"KNOWN"}])";
    const std::string strEntityVisibleValue =
        entityValue(strEntityVisible, u64CanonicalTag, strRevisions);
    const std::string strEntityHiddenValue = entityValue(strEntityHidden, 1, strRevisions);
    const std::string strEdgeVisibleValue =
        edgeValue(strEdgeVisible, u64CanonicalTag, "null", std::string(64, 'a'));
    const std::string strEdgeHiddenValue =
        edgeValue(strEdgeHidden, 1, "null", std::string(64, 'b'));

    std::vector<MetaState::RawWrite> vCanonicalSeed = {
        MetaState::rawPut(MetaState::cfMeta(), entityKey(strProject, strEntityVisible),
                          strEntityVisibleValue),
        MetaState::rawPut(MetaState::cfMeta(), entityKey(strProject, strEntityHidden),
                          strEntityHiddenValue),
        MetaState::rawPut(MetaState::cfMeta(), edgeKey(strProject, strEdgeVisible),
                          strEdgeVisibleValue),
        MetaState::rawPut(MetaState::cfMeta(), edgeKey(strProject, strEdgeHidden),
                          strEdgeHiddenValue),
    };
    check(applyWrites(meta, vCanonicalSeed, "seed ordered canonical rows"),
          "seed canonical");

    const std::uint64_t u64OccupiedTarget = 990;
    check(meta.putGeneric(MetaState::cfMeta(),
                          projectionKey(strProject, u64OccupiedTarget,
                                        ProjectionRowFamily::kEntity, strEntityVisible),
                          strEntityVisibleValue),
          "seed occupied projection namespace");
    {
        const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
        LineageProjectionMigrationRequest migration;
        migration.m_strProjectId = strProject;
        migration.m_u64CanonicalVisibleGeneration = u64CanonicalTag;
        migration.m_u64TargetProjectionGeneration = u64OccupiedTarget;
        const LineageProjectionWriteResult occupied =
            buildLineageProjectionFirstMigrationSelector(snapshot, migration);
        check(occupied.m_eStatus == LineageProjectionStatus::kCasConflict &&
                  occupied.m_vWrites.empty(),
              "first migration rejects an occupied target before allocating it");
        migration.m_u64TargetProjectionGeneration = u64Target;
        const LineageProjectionWriteResult result =
            buildLineageProjectionFirstMigrationSelector(snapshot, migration);
        check(result.m_eStatus == LineageProjectionStatus::kStored,
              "first migration selector stored");
        check(applyWrites(meta, result.m_vWrites, "apply migration selector"),
              "apply migration selector");
    }

    ProjectionJobIdentity identity;
    identity.m_strJobId = strJob;
    identity.m_strProjectId = strProject;
    identity.m_u64TargetProjectionGeneration = u64Target;
    identity.m_u64CanonicalVisibleGeneration = u64CanonicalTag;

    const PageLoopResult firstPages = runPages(meta, identity, 1);
    check(firstPages.m_bComplete, "paging reaches entity and edge EOF");
    check(firstPages.m_cursor.m_eFamily == ProjectionRowFamily::kEdge,
          "EOF cursor is edge family");
    check(firstPages.m_u64NextPageSeq == 4, "four pages consumed");
    check(firstPages.m_nRows == 4, "four canonical rows scanned");
    check(firstPages.m_nPuts == 2 && firstPages.m_nDeletes == 2,
          "visible puts and hidden deletes counted");

    std::string strProjectionValue;
    check(readString(meta,
                     projectionKey(strProject, u64Target, ProjectionRowFamily::kEntity,
                                   strEntityVisible),
                     strProjectionValue) &&
              strProjectionValue == strEntityVisibleValue,
          "visible entity copied byte-for-byte after EOF");
    check(meta.getGeneric(MetaState::cfMeta(),
                          projectionKey(strProject, u64Target,
                                        ProjectionRowFamily::kEntity, strEntityHidden))
              .has_value() == false,
          "hidden entity absent from projection");
    check(readString(meta,
                     projectionKey(strProject, u64Target, ProjectionRowFamily::kEdge,
                                   strEdgeVisible),
                     strProjectionValue) &&
              strProjectionValue == strEdgeVisibleValue,
          "visible edge copied before close");
    check(meta.getGeneric(MetaState::cfMeta(),
                          projectionKey(strProject, u64Target,
                                        ProjectionRowFamily::kEdge, strEdgeHidden))
              .has_value() == false,
          "hidden edge absent from projection");

    // Canonical + mirror batch behind the durable cursor, after EOF.
    const std::string strEntityLaterVisibleValue =
        entityValue(strEntityLaterVisible, u64CanonicalTag, strRevisions);
    const std::string strEntityLaterHiddenValue =
        entityValue(strEntityLaterHidden, 1, strRevisions);
    const std::string strEdgeClosedValue =
        edgeValue(strEdgeVisible, u64CanonicalTag, "9", std::string(64, 'a'));

    LineageProjectionMirrorRequest mirror;
    mirror.m_strProjectId = strProject;
    mirror.m_u64CanonicalVisibleGeneration = u64CanonicalTag;
    mirror.m_u64VisibleProjectionGeneration = 0;  // legacy canonical visible
    mirror.m_u64HiddenProjectionGeneration = u64Target;
    mirror.m_bFeatureActive = true;
    mirror.m_vChanges = {
        {entityKey(strProject, strEntityLaterVisible), strEntityLaterVisibleValue, false},
        {entityKey(strProject, strEntityLaterHidden), strEntityLaterHiddenValue, false},
        {edgeKey(strProject, strEdgeVisible), strEdgeClosedValue, false},
    };
    const LineageProjectionWriteResult mirrorResult =
        buildLineageProjectionMirrorWrites(mirror);
    check(mirrorResult.m_eStatus == LineageProjectionStatus::kStored,
          "behind-cursor mirror stored");
    check(mirrorResult.m_nPuts == 2 && mirrorResult.m_nDeletes == 1,
          "behind-cursor visible puts and hidden delete");

    std::vector<MetaState::RawWrite> vBehindBatch = {
        MetaState::rawPut(MetaState::cfMeta(),
                          entityKey(strProject, strEntityLaterVisible),
                          strEntityLaterVisibleValue),
        MetaState::rawPut(MetaState::cfMeta(),
                          entityKey(strProject, strEntityLaterHidden),
                          strEntityLaterHiddenValue),
        MetaState::rawPut(MetaState::cfMeta(), edgeKey(strProject, strEdgeVisible),
                          strEdgeClosedValue),
    };
    vBehindBatch.insert(vBehindBatch.end(), mirrorResult.m_vWrites.begin(),
                        mirrorResult.m_vWrites.end());
    check(applyWrites(meta, vBehindBatch, "apply canonical + mirror behind cursor"),
          "apply behind-cursor batch");

    check(readString(meta,
                     projectionKey(strProject, u64Target, ProjectionRowFamily::kEntity,
                                   strEntityLaterVisible),
                     strProjectionValue) &&
              strProjectionValue == strEntityLaterVisibleValue,
          "behind-cursor visible insert mirrored exactly");
    check(meta.getGeneric(MetaState::cfMeta(),
                          projectionKey(strProject, u64Target,
                                        ProjectionRowFamily::kEntity,
                                        strEntityLaterHidden))
              .has_value() == false,
          "behind-cursor hidden insert stays hidden");
    check(readString(meta,
                     projectionKey(strProject, u64Target, ProjectionRowFamily::kEdge,
                                   strEdgeVisible),
                     strProjectionValue) &&
              strProjectionValue == strEdgeClosedValue,
          "closed edge mirrored exactly after EOF");

    // First finish failure, then same finish request retried (old active=0, no retirement).
    LineageProjectionFinishRequest finishFirst;
    finishFirst.m_strProjectId = strProject;
    finishFirst.m_strJobId = strJob;
    finishFirst.m_u64TargetProjectionGeneration = u64Target;
    finishFirst.m_u64ExpectedPageSeq = 4;

    {
        const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
        const LineageProjectionWriteResult finishAttempt =
            buildLineageProjectionFinishSelector(snapshot, finishFirst);
        check(finishAttempt.m_eStatus == LineageProjectionStatus::kStored,
              "first finish attempt built");
        check(finishAttempt.m_vWrites.size() == 1,
              "first finish writes selector only");
        meta.failNextBatchForTest();
        check(!meta.applyBatch(finishAttempt.m_vWrites),
              "injected first finish batch failure");
    }
    {
        const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
        const LineageProjectionSelectorRead selector =
            readLineageProjectionSelector(snapshot, strProject);
        check(selector.m_eStatus == LineageProjectionStatus::kOk,
              "selector readable after failed first finish");
        check(selector.m_selector.m_u64CanonicalVisibleGeneration == u64CanonicalTag &&
                  selector.m_selector.m_u64ActiveProjectionGeneration == 0 &&
                  selector.m_selector.m_u64BuildingProjectionGeneration == u64Target,
              "failed first finish leaves legacy selector atomic");
    }
    {
        const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
        const LineageProjectionWriteResult finishRetry =
            buildLineageProjectionFinishSelector(snapshot, finishFirst);
        check(finishRetry.m_eStatus == LineageProjectionStatus::kStored,
              "first finish retry stored");
        check(applyWrites(meta, finishRetry.m_vWrites, "apply first finish retry"),
              "apply first finish retry");
    }
    {
        const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
        const LineageProjectionSelectorRead selector =
            readLineageProjectionSelector(snapshot, strProject);
        check(selector.m_eStatus == LineageProjectionStatus::kOk &&
                  selector.m_selector.m_u64CanonicalVisibleGeneration == u64CanonicalTag &&
                  selector.m_selector.m_u64ActiveProjectionGeneration == u64Target &&
                  selector.m_selector.m_u64BuildingProjectionGeneration == 0,
              "first flip activates target with canonical tag retained");
    }
    check(!meta.getGeneric(MetaState::cfMeta(), retireKey(strProject)).has_value(),
          "first migration finish installs no retirement record");

    // Unrelated project and CV24 building keys must survive retirement untouched.
    const std::string strOtherProject = "44444444444444444444444444444444";
    const std::uint64_t u64OtherProjection = 501;
    const std::string strOtherEntity = rowId('a');
    const std::string strOtherCanonicalValue = entityValue(strOtherEntity, 9, R"([])");
    const std::string strOtherProjectionValue = "other-project-projection";
    const std::string strCv24Key =
        "lineage/building/" + encodeSegment(strProject) + "/77/entity/" + rowId('9');
    const std::string strCv24Value = "cv24-building-row";
    check(applyWrites(meta,
                      {MetaState::rawPut(
                           MetaState::cfMeta(),
                           entityKey(strOtherProject, strOtherEntity),
                           strOtherCanonicalValue),
                       MetaState::rawPut(
                           MetaState::cfMeta(),
                           projectionKey(strOtherProject, u64OtherProjection,
                                         ProjectionRowFamily::kEntity, strOtherEntity),
                           strOtherProjectionValue),
                       MetaState::rawPut(MetaState::cfMeta(), strCv24Key, strCv24Value)},
                      "seed other-project and CV24 preservation fixtures"),
          "seed preservation fixtures");

    // Repeat rebuild from active=101 to target=102.
    const std::uint64_t u64SecondTarget = 102;
    const std::string strJobSecond = "job-second";
    {
        const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
        LineageProjectionRebuildRequest rebuild;
        rebuild.m_strProjectId = strProject;
        rebuild.m_u64CanonicalVisibleGeneration = u64CanonicalTag;
        rebuild.m_u64ExpectedActiveProjectionGeneration = u64Target;
        rebuild.m_u64TargetProjectionGeneration = u64Target;
        const LineageProjectionWriteResult notIncreasing =
            buildLineageProjectionRebuildSelector(snapshot, rebuild);
        check(notIncreasing.m_eStatus == LineageProjectionStatus::kCasConflict &&
                  notIncreasing.m_vWrites.empty(),
              "repeat rebuild rejects non-increasing target");

        rebuild.m_u64TargetProjectionGeneration = u64SecondTarget;
        rebuild.m_u64ExpectedActiveProjectionGeneration = u64Target - 1;
        const LineageProjectionWriteResult wrongActive =
            buildLineageProjectionRebuildSelector(snapshot, rebuild);
        check(wrongActive.m_eStatus == LineageProjectionStatus::kCasConflict &&
                  wrongActive.m_vWrites.empty(),
              "repeat rebuild rejects wrong expected active");

        rebuild.m_u64ExpectedActiveProjectionGeneration = u64Target;
        rebuild.m_u64CanonicalVisibleGeneration = u64CanonicalTag + 1;
        const LineageProjectionWriteResult wrongTag =
            buildLineageProjectionRebuildSelector(snapshot, rebuild);
        check(wrongTag.m_eStatus == LineageProjectionStatus::kCasConflict &&
                  wrongTag.m_vWrites.empty(),
              "repeat rebuild rejects wrong canonical tag");

        rebuild.m_u64CanonicalVisibleGeneration = u64CanonicalTag;
        rebuild.m_u64TargetProjectionGeneration = u64OccupiedTarget;
        const LineageProjectionWriteResult occupied =
            buildLineageProjectionRebuildSelector(snapshot, rebuild);
        check(occupied.m_eStatus == LineageProjectionStatus::kCasConflict &&
                  occupied.m_vWrites.empty(),
              "repeat rebuild rejects an occupied target before allocating it");
    }
    {
        const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
        LineageProjectionRebuildRequest rebuild;
        rebuild.m_strProjectId = strProject;
        rebuild.m_u64CanonicalVisibleGeneration = u64CanonicalTag;
        rebuild.m_u64ExpectedActiveProjectionGeneration = u64Target;
        rebuild.m_u64TargetProjectionGeneration = u64SecondTarget;
        const LineageProjectionWriteResult result =
            buildLineageProjectionRebuildSelector(snapshot, rebuild);
        check(result.m_eStatus == LineageProjectionStatus::kStored,
              "repeat rebuild start stored");
        check(applyWrites(meta, result.m_vWrites, "apply repeat rebuild start"),
              "apply repeat rebuild start");
    }
    {
        const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
        LineageProjectionRebuildRequest rebuild;
        rebuild.m_strProjectId = strProject;
        rebuild.m_u64CanonicalVisibleGeneration = u64CanonicalTag;
        rebuild.m_u64ExpectedActiveProjectionGeneration = u64Target;
        rebuild.m_u64TargetProjectionGeneration = u64SecondTarget;
        const LineageProjectionWriteResult replay =
            buildLineageProjectionRebuildSelector(snapshot, rebuild);
        check(replay.m_eStatus == LineageProjectionStatus::kReplayed &&
                  replay.m_vWrites.empty(),
              "repeat rebuild start replay is no-write");
    }
    {
        const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
        const LineageProjectionSelectorRead selector =
            readLineageProjectionSelector(snapshot, strProject);
        check(selector.m_eStatus == LineageProjectionStatus::kOk &&
                  selector.m_selector.m_u64ActiveProjectionGeneration == u64Target &&
                  selector.m_selector.m_u64BuildingProjectionGeneration == u64SecondTarget &&
                  selector.m_selector.m_u64CanonicalVisibleGeneration == u64CanonicalTag,
              "repeat rebuild registers strictly increasing building target");
    }

    ProjectionJobIdentity identitySecond;
    identitySecond.m_strJobId = strJobSecond;
    identitySecond.m_strProjectId = strProject;
    identitySecond.m_u64TargetProjectionGeneration = u64SecondTarget;
    identitySecond.m_u64CanonicalVisibleGeneration = u64CanonicalTag;
    const PageLoopResult secondPages = runPages(meta, identitySecond, 1);
    check(secondPages.m_bComplete, "second rebuild pages reach EOF");
    check(secondPages.m_u64NextPageSeq == 6, "second rebuild six pages");
    check(secondPages.m_nRows == 6, "second rebuild scans all canonical rows");
    check(secondPages.m_nPuts == 3 && secondPages.m_nDeletes == 3,
          "second rebuild filters visible/hidden rows");

    check(readString(meta,
                     projectionKey(strProject, u64Target, ProjectionRowFamily::kEntity,
                                   strEntityVisible),
                     strProjectionValue) &&
              strProjectionValue == strEntityVisibleValue,
          "old active projection rows remain before retirement");

    // Second finish failure, then retry after opening the reader snapshot.
    LineageProjectionFinishRequest finishSecond;
    finishSecond.m_strProjectId = strProject;
    finishSecond.m_strJobId = strJobSecond;
    finishSecond.m_u64TargetProjectionGeneration = u64SecondTarget;
    finishSecond.m_u64ExpectedPageSeq = 6;
    {
        const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
        const LineageProjectionWriteResult finishAttempt =
            buildLineageProjectionFinishSelector(snapshot, finishSecond);
        check(finishAttempt.m_eStatus == LineageProjectionStatus::kStored,
              "second finish attempt built");
        check(finishAttempt.m_vWrites.size() == 2,
              "second finish writes retirement + selector");
        meta.failNextBatchForTest();
        check(!meta.applyBatch(finishAttempt.m_vWrites),
              "injected second finish batch failure");
    }
    {
        const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
        const LineageProjectionSelectorRead selector =
            readLineageProjectionSelector(snapshot, strProject);
        check(selector.m_eStatus == LineageProjectionStatus::kOk &&
                  selector.m_selector.m_u64ActiveProjectionGeneration == u64Target &&
                  selector.m_selector.m_u64BuildingProjectionGeneration ==
                      u64SecondTarget,
              "failed second finish leaves active/building unchanged");
    }
    check(!meta.getGeneric(MetaState::cfMeta(), retireKey(strProject)).has_value(),
          "failed second finish installs no retirement record");

    {
        const MetaStateReadSnapshot oldSnapshot = meta.beginReadSnapshot();
        const LineageProjectionWriteResult finishRetry =
            buildLineageProjectionFinishSelector(oldSnapshot, finishSecond);
        check(finishRetry.m_eStatus == LineageProjectionStatus::kStored,
              "second finish retry stored");
        check(finishRetry.m_vWrites.size() == 2,
              "second finish retry writes retirement + selector");
        check(applyWrites(meta, finishRetry.m_vWrites, "apply second finish retry"),
              "apply second finish retry");

        const Json jsRetire = readJsonOrNull(meta, retireKey(strProject));
        check(!jsRetire.is_null(), "retirement record installed");
        check(jsRetire.value("retired_generation", std::uint64_t{0}) == u64Target,
              "retirement records exact old active generation");
        check(jsRetire.value("after_key_b64", std::string()).empty(),
              "retirement initial cursor empty");
        check(jsRetire.value("last_page_start_key_b64", std::string()).empty(),
              "retirement initial last-page cursor empty");
        check(jsRetire.value("deleted_keys", std::uint64_t{0}) == 0,
              "retirement initial progress zero");

        {
            const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
            LineageProjectionRebuildRequest pending;
            pending.m_strProjectId = strProject;
            pending.m_u64CanonicalVisibleGeneration = u64CanonicalTag;
            pending.m_u64ExpectedActiveProjectionGeneration = u64SecondTarget;
            pending.m_u64TargetProjectionGeneration = u64SecondTarget + 1;
            const LineageProjectionWriteResult blocked =
                buildLineageProjectionRebuildSelector(snapshot, pending);
            check(blocked.m_eStatus == LineageProjectionStatus::kCasConflict &&
                      blocked.m_vWrites.empty(),
                  "new rebuild blocked while retirement pending");
        }
        {
            const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
            LineageProjectionRetireRequest wrong;
            wrong.m_strProjectId = strProject;
            wrong.m_u64RetiredGeneration = u64Target - 1;
            wrong.m_nMaxKeys = 1;
            const LineageProjectionRetireResult result =
                buildLineageProjectionRetireWrites(snapshot, wrong);
            check(result.m_eStatus == LineageProjectionStatus::kCasConflict &&
                      result.m_vWrites.empty(),
                  "retirement rejects non-recorded generation");
        }
        {
            const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
            LineageProjectionRetireRequest wrong;
            wrong.m_strProjectId = strProject;
            wrong.m_u64RetiredGeneration = u64SecondTarget;
            wrong.m_nMaxKeys = 1;
            const LineageProjectionRetireResult result =
                buildLineageProjectionRetireWrites(snapshot, wrong);
            check(result.m_eStatus == LineageProjectionStatus::kCasConflict &&
                      result.m_vWrites.empty(),
                  "retirement rejects active generation");
        }

        std::string strAfter;
        bool bRetireComplete = false;
        std::size_t nRetirePages = 0;
        bool bFirstPageRetryChecked = false;
        while (!bRetireComplete && nRetirePages < 16) {
            LineageProjectionRetireRequest retire;
            retire.m_strProjectId = strProject;
            retire.m_u64RetiredGeneration = u64Target;
            retire.m_strExpectedAfterKey = strAfter;
            retire.m_nMaxKeys = 1;
            const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
            const LineageProjectionRetireResult page =
                buildLineageProjectionRetireWrites(snapshot, retire);
            check(page.m_eStatus == LineageProjectionStatus::kStored,
                  "retirement page stored");
            if (page.m_eStatus != LineageProjectionStatus::kStored) {
                break;
            }
            check(!page.m_vWrites.empty(), "retirement page writes deletes/progress");
            if (nRetirePages == 0) {
                meta.failNextBatchForTest();
                check(!meta.applyBatch(page.m_vWrites),
                      "injected retirement batch failure");
                const Json jsAfterFailure =
                    readJsonOrNull(meta, retireKey(strProject));
                check(!jsAfterFailure.is_null() &&
                          jsAfterFailure.value("deleted_keys", std::uint64_t{0}) == 0 &&
                          jsAfterFailure.value("after_key_b64", std::string()).empty(),
                      "failed retirement batch leaves progress unchanged");
                check(meta.getGeneric(
                          MetaState::cfMeta(),
                          projectionKey(strProject, u64Target,
                                        ProjectionRowFamily::kEntity,
                                        strEntityVisible))
                          .has_value(),
                      "failed retirement batch leaves retired row");
            }
            if (!applyWrites(meta, page.m_vWrites, "apply retirement page")) {
                break;
            }
            if (!bFirstPageRetryChecked) {
                const Json jsProgress = readJsonOrNull(meta, retireKey(strProject));
                check(!jsProgress.is_null(), "retirement progress persisted");
                check(jsProgress.value("deleted_keys", std::uint64_t{0}) == 1,
                      "retirement progress exact after first page");
                check(!jsProgress.value("after_key_b64", std::string()).empty(),
                      "retirement cursor persisted after first page");
                check(jsProgress.value("last_page_start_key_b64", std::string()).empty(),
                      "first retirement page start cursor empty");

                const MetaStateReadSnapshot retrySnapshot = meta.beginReadSnapshot();
                const LineageProjectionRetireResult retry =
                    buildLineageProjectionRetireWrites(retrySnapshot, retire);
                check(retry.m_eStatus == LineageProjectionStatus::kReplayed &&
                          retry.m_vWrites.empty() &&
                          retry.m_strNextAfterKey == page.m_strNextAfterKey &&
                          !retry.m_bComplete,
                      "same retirement page retry is no-write");
                bFirstPageRetryChecked = true;
            }
            strAfter = page.m_strNextAfterKey;
            bRetireComplete = page.m_bComplete;
            ++nRetirePages;
        }
        check(bRetireComplete, "retirement reaches EOF");
        check(nRetirePages == 3, "retirement deletes three rows in pages");
        check(!meta.getGeneric(MetaState::cfMeta(), retireKey(strProject)).has_value(),
              "retirement record cleared at EOF");

        {
            const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
            LineageProjectionRetireRequest stale;
            stale.m_strProjectId = strProject;
            stale.m_u64RetiredGeneration = u64Target;
            stale.m_strExpectedAfterKey = strAfter;
            stale.m_nMaxKeys = 1;
            const LineageProjectionRetireResult repeat =
                buildLineageProjectionRetireWrites(snapshot, stale);
            check(repeat.m_eStatus == LineageProjectionStatus::kReplayed &&
                      repeat.m_vWrites.empty() && repeat.m_bComplete,
                  "stale retirement repeat after EOF is no-write");
        }
        {
            const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
            LineageProjectionRetireRequest staleFirst;
            staleFirst.m_strProjectId = strProject;
            staleFirst.m_u64RetiredGeneration = u64Target;
            staleFirst.m_nMaxKeys = 1;
            const LineageProjectionRetireResult repeat =
                buildLineageProjectionRetireWrites(snapshot, staleFirst);
            check(repeat.m_eStatus == LineageProjectionStatus::kReplayed &&
                      repeat.m_vWrites.empty() && repeat.m_bComplete,
                  "stale first retirement page after EOF is no-write");
        }
        check(meta.scanGeneric(MetaState::cfMeta(),
                               projectionGenerationPrefix(strProject, u64Target))
                  .empty(),
              "only retired generation namespace deleted");

        const LineageProjectionSelectorRead oldSelector =
            readLineageProjectionSelector(oldSnapshot, strProject);
        check(oldSelector.m_eStatus == LineageProjectionStatus::kOk &&
                  oldSelector.m_selector.m_u64ActiveProjectionGeneration == u64Target &&
                  oldSelector.m_selector.m_u64BuildingProjectionGeneration ==
                      u64SecondTarget &&
                  oldSelector.m_selector.m_u64CanonicalVisibleGeneration ==
                      u64CanonicalTag,
              "old reader not torn by second flip");
        std::string strOldRetiredRow;
        check(readString(oldSnapshot,
                         projectionKey(strProject, u64Target,
                                       ProjectionRowFamily::kEntity,
                                       strEntityVisible),
                         strOldRetiredRow) &&
                  strOldRetiredRow == strEntityVisibleValue,
              "old reader still sees retired generation row after cleanup");
        std::string strOldNewRow;
        check(readString(oldSnapshot,
                         projectionKey(strProject, u64SecondTarget,
                                       ProjectionRowFamily::kEntity,
                                       strEntityVisible),
                         strOldNewRow) &&
                  strOldNewRow == strEntityVisibleValue,
              "old reader sees new generation row built before flip");
    }

    {
        const MetaStateReadSnapshot newSnapshot = meta.beginReadSnapshot();
        const LineageProjectionSelectorRead newSelector =
            readLineageProjectionSelector(newSnapshot, strProject);
        check(newSelector.m_eStatus == LineageProjectionStatus::kOk &&
                  newSelector.m_selector.m_u64ActiveProjectionGeneration ==
                      u64SecondTarget &&
                  newSelector.m_selector.m_u64BuildingProjectionGeneration == 0 &&
                  newSelector.m_selector.m_u64CanonicalVisibleGeneration ==
                      u64CanonicalTag,
              "second flip retains canonical tag and clears building");
        check(newSnapshot.get(MetaState::cfMeta(),
                              projectionKey(strProject, u64Target,
                                            ProjectionRowFamily::kEntity,
                                            strEntityVisible),
                              strProjectionValue) ==
                  MetaStateReadSnapshot::LookupStatus::kAbsent,
              "retired generation gone from new reader");
        check(readString(newSnapshot,
                         projectionKey(strProject, u64SecondTarget,
                                       ProjectionRowFamily::kEntity,
                                       strEntityVisible),
                         strProjectionValue) &&
                  strProjectionValue == strEntityVisibleValue,
              "new active generation remains visible to new reader");
    }

    // Exact current/history/closed-interval bytes after second flip and cleanup.
    std::string strCanonicalValue;
    check(readString(meta, entityKey(strProject, strEntityVisible), strCanonicalValue) &&
              strCanonicalValue == strEntityVisibleValue,
          "canonical visible entity history bytes preserved");
    check(readString(meta,
                     projectionKey(strProject, u64SecondTarget,
                                   ProjectionRowFamily::kEntity, strEntityVisible),
                     strProjectionValue) &&
              strProjectionValue == strCanonicalValue,
          "second projection entity equals canonical bytes");
    check(readString(meta, edgeKey(strProject, strEdgeVisible), strCanonicalValue) &&
              strCanonicalValue == strEdgeClosedValue,
          "canonical closed edge bytes preserved");
    check(readString(meta,
                     projectionKey(strProject, u64SecondTarget,
                                   ProjectionRowFamily::kEdge, strEdgeVisible),
                     strProjectionValue) &&
              strProjectionValue == strCanonicalValue,
          "second projection closed edge equals canonical bytes");
    check(readString(meta, entityKey(strProject, strEntityLaterVisible),
                     strCanonicalValue) &&
              strCanonicalValue == strEntityLaterVisibleValue,
          "behind-cursor canonical row preserved");
    check(readString(meta,
                     projectionKey(strProject, u64SecondTarget,
                                   ProjectionRowFamily::kEntity,
                                   strEntityLaterVisible),
                     strProjectionValue) &&
              strProjectionValue == strCanonicalValue,
          "second projection behind-cursor row equals canonical bytes");
    check(readString(meta, entityKey(strProject, strEntityHidden), strCanonicalValue) &&
              strCanonicalValue == strEntityHiddenValue,
          "hidden canonical entity retained");
    check(readString(meta, edgeKey(strProject, strEdgeHidden), strCanonicalValue) &&
              strCanonicalValue == strEdgeHiddenValue,
          "hidden canonical edge retained");
    check(readString(meta, entityKey(strProject, strEntityLaterHidden),
                     strCanonicalValue) &&
              strCanonicalValue == strEntityLaterHiddenValue,
          "behind-cursor hidden canonical row retained");
    check(meta.getGeneric(MetaState::cfMeta(),
                          projectionKey(strProject, u64SecondTarget,
                                        ProjectionRowFamily::kEntity, strEntityHidden))
              .has_value() == false,
          "hidden entity absent from second projection");
    check(meta.getGeneric(MetaState::cfMeta(),
                          projectionKey(strProject, u64SecondTarget,
                                        ProjectionRowFamily::kEdge, strEdgeHidden))
              .has_value() == false,
          "hidden edge absent from second projection");

    check(readString(meta, entityKey(strOtherProject, strOtherEntity),
                     strCanonicalValue) &&
              strCanonicalValue == strOtherCanonicalValue,
          "other project canonical preserved");
    check(readString(meta,
                     projectionKey(strOtherProject, u64OtherProjection,
                                   ProjectionRowFamily::kEntity, strOtherEntity),
                     strProjectionValue) &&
              strProjectionValue == strOtherProjectionValue,
          "other project projection preserved");
    check(readString(meta, strCv24Key, strCanonicalValue) &&
              strCanonicalValue == strCv24Value,
          "CV24 building key preserved");
    check(meta.getGeneric(MetaState::cfMeta(), jobKey(strProject, strJob)).has_value(),
          "first job namespace preserved");
    check(meta.getGeneric(MetaState::cfMeta(),
                          jobKey(strProject, strJobSecond)).has_value(),
          "second job namespace preserved");
    {
        const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
        LineageProjectionRebuildRequest afterCleanup;
        afterCleanup.m_strProjectId = strProject;
        afterCleanup.m_u64CanonicalVisibleGeneration = u64CanonicalTag;
        afterCleanup.m_u64ExpectedActiveProjectionGeneration = u64SecondTarget;
        afterCleanup.m_u64TargetProjectionGeneration = u64SecondTarget + 1;
        const LineageProjectionWriteResult result =
            buildLineageProjectionRebuildSelector(snapshot, afterCleanup);
        check(result.m_eStatus == LineageProjectionStatus::kStored &&
                  !result.m_vWrites.empty(),
              "new rebuild allowed after retirement cleanup");
    }

    meta.close();
    fs::remove_all(pathDb);
}

void runFailureFlow(const fs::path &pathRoot) {
    const fs::path pathDb = pathRoot / "failures";
    fs::remove_all(pathDb);
    Config config;
    config.m_pathRoot = pathDb;
    MetaState meta(config, "lineage-projection-failures");
    meta.open();

    const std::string strProjectBad = "22222222222222222222222222222222";
    const std::uint64_t u64BadTag = 3;
    const std::uint64_t u64BadTarget = 202;
    {
        const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
        LineageProjectionMigrationRequest migration;
        migration.m_strProjectId = strProjectBad;
        migration.m_u64CanonicalVisibleGeneration = u64BadTag;
        migration.m_u64TargetProjectionGeneration = u64BadTarget;
        const LineageProjectionWriteResult result =
            buildLineageProjectionFirstMigrationSelector(snapshot, migration);
        check(result.m_eStatus == LineageProjectionStatus::kStored,
              "failure fixture selector stored");
        check(applyWrites(meta, result.m_vWrites, "apply failure fixture selector"),
              "apply failure selector");
    }

    const std::string strBadEntity = rowId('a');
    const std::string strBadValue =
        R"({"schema_version":1,"node_id":")" + strBadEntity +
        R"(","generation":0})";
    check(applyWrites(meta,
                      {MetaState::rawPut(MetaState::cfMeta(),
                                         entityKey(strProjectBad, strBadEntity),
                                         strBadValue)},
                      "seed malformed generation row"),
          "seed malformed row");

    ProjectionPageRequest badRequest;
    badRequest.m_identity.m_strJobId = "job-bad";
    badRequest.m_identity.m_strProjectId = strProjectBad;
    badRequest.m_identity.m_u64TargetProjectionGeneration = u64BadTarget;
    badRequest.m_identity.m_u64CanonicalVisibleGeneration = u64BadTag;
    badRequest.m_nMaxRows = 10;
    badRequest.m_u64MaxBytes = 4096;
    {
        const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
        const LineageProjectionWriteResult badResult =
            buildLineageProjectionPage(snapshot, badRequest);
        check(badResult.m_eStatus == LineageProjectionStatus::kMalformedRecord,
              "malformed generation blocks page");
        check(badResult.m_vWrites.empty(), "malformed generation leaves no writes");
    }
    check(!meta.getGeneric(MetaState::cfMeta(),
                           jobKey(strProjectBad, "job-bad"))
               .has_value(),
          "malformed page leaves no job record");
    check(meta.scanGeneric(MetaState::cfMeta(),
                           projectionGenerationPrefix(strProjectBad, u64BadTarget))
              .empty(),
          "malformed page leaves target namespace empty");

    const std::string strProjectMismatch = "33333333333333333333333333333333";
    const std::uint64_t u64MismatchTag = 4;
    const std::uint64_t u64MismatchTarget = 303;
    {
        const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
        LineageProjectionMigrationRequest migration;
        migration.m_strProjectId = strProjectMismatch;
        migration.m_u64CanonicalVisibleGeneration = u64MismatchTag;
        migration.m_u64TargetProjectionGeneration = u64MismatchTarget;
        const LineageProjectionWriteResult result =
            buildLineageProjectionFirstMigrationSelector(snapshot, migration);
        check(result.m_eStatus == LineageProjectionStatus::kStored,
              "mismatch fixture selector stored");
        check(applyWrites(meta, result.m_vWrites, "apply mismatch fixture selector"),
              "apply mismatch selector");
    }
    const std::string strMismatchEntity = rowId('b');
    const std::string strMismatchValue =
        entityValue(strMismatchEntity, u64MismatchTag, R"([])");
    check(applyWrites(meta,
                      {MetaState::rawPut(MetaState::cfMeta(),
                                         entityKey(strProjectMismatch, strMismatchEntity),
                                         strMismatchValue)},
                      "seed mismatch project row"),
          "seed mismatch row");

    ProjectionPageRequest mismatchRequest;
    mismatchRequest.m_identity.m_strJobId = "job-mismatch";
    mismatchRequest.m_identity.m_strProjectId = strProjectMismatch;
    mismatchRequest.m_identity.m_u64TargetProjectionGeneration = u64MismatchTarget;
    mismatchRequest.m_identity.m_u64CanonicalVisibleGeneration = u64MismatchTag;
    mismatchRequest.m_nMaxRows = 10;
    mismatchRequest.m_u64MaxBytes = 4096;

    {
        const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
        ProjectionPageRequest wrongTag = mismatchRequest;
        wrongTag.m_identity.m_u64CanonicalVisibleGeneration = u64MismatchTag + 1;
        const LineageProjectionWriteResult result =
            buildLineageProjectionPage(snapshot, wrongTag);
        check(result.m_eStatus == LineageProjectionStatus::kCasConflict,
              "wrong canonical tag rejected");
        check(result.m_vWrites.empty(), "wrong canonical tag leaves no writes");
    }
    {
        const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
        ProjectionPageRequest wrongTarget = mismatchRequest;
        wrongTarget.m_identity.m_u64TargetProjectionGeneration = u64MismatchTarget + 1;
        const LineageProjectionWriteResult result =
            buildLineageProjectionPage(snapshot, wrongTarget);
        check(result.m_eStatus == LineageProjectionStatus::kCasConflict,
              "wrong target projection id rejected");
        check(result.m_vWrites.empty(), "wrong target leaves no writes");
    }
    check(!meta.getGeneric(MetaState::cfMeta(),
                           jobKey(strProjectMismatch, "job-mismatch"))
               .has_value(),
          "mismatch leaves no job record");
    check(meta.scanGeneric(MetaState::cfMeta(),
                           projectionGenerationPrefix(strProjectMismatch,
                                                       u64MismatchTarget))
              .empty(),
          "mismatch leaves target namespace empty");

    // Advancing one page then finishing before EOF must fail with no writes.
    const std::string strEofEntity = rowId('c');
    const std::string strEofOther = rowId('d');
    check(applyWrites(meta,
                      {MetaState::rawPut(MetaState::cfMeta(),
                                         entityKey(strProjectMismatch, strEofOther),
                                         entityValue(strEofOther, u64MismatchTag, R"([])")),
                       MetaState::rawPut(MetaState::cfMeta(),
                                         entityKey(strProjectMismatch, strEofEntity),
                                         entityValue(strEofEntity, u64MismatchTag, R"([])"))},
                      "seed EOF fixture rows"),
          "seed EOF rows");

    {
        const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
        ProjectionPageRequest first;
        first.m_identity.m_strJobId = "job-eof";
        first.m_identity.m_strProjectId = strProjectMismatch;
        first.m_identity.m_u64TargetProjectionGeneration = u64MismatchTarget;
        first.m_identity.m_u64CanonicalVisibleGeneration = u64MismatchTag;
        first.m_nMaxRows = 1;
        first.m_u64MaxBytes = 4096;
        const LineageProjectionWriteResult page =
            buildLineageProjectionPage(snapshot, first);
        check(page.m_eStatus == LineageProjectionStatus::kStored &&
                  !page.m_bComplete,
              "EOF fixture page is running");
        check(applyWrites(meta, page.m_vWrites, "apply EOF fixture page"),
              "apply EOF fixture page");
    }
    {
        const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
        LineageProjectionFinishRequest finish;
        finish.m_strProjectId = strProjectMismatch;
        finish.m_strJobId = "job-eof";
        finish.m_u64TargetProjectionGeneration = u64MismatchTarget;
        finish.m_u64ExpectedPageSeq = 1;
        const LineageProjectionWriteResult result =
            buildLineageProjectionFinishSelector(snapshot, finish);
        check(result.m_eStatus == LineageProjectionStatus::kCasConflict,
              "finish before EOF rejected");
        check(result.m_vWrites.empty(), "finish before EOF leaves no writes");
    }
    {
        const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
        const LineageProjectionSelectorRead selector =
            readLineageProjectionSelector(snapshot, strProjectMismatch);
        check(selector.m_eStatus == LineageProjectionStatus::kOk &&
                  selector.m_selector.m_u64ActiveProjectionGeneration == 0 &&
                  selector.m_selector.m_u64BuildingProjectionGeneration ==
                      u64MismatchTarget,
              "finish before EOF leaves selector unchanged");
    }

    // Malformed retirement state must leave no writes.
    const std::string strProjectRetireBad = "55555555555555555555555555555555";
    const std::uint64_t u64RetireBadTag = 7;
    const std::uint64_t u64RetireBadTarget = 402;
    {
        const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
        LineageProjectionMigrationRequest migration;
        migration.m_strProjectId = strProjectRetireBad;
        migration.m_u64CanonicalVisibleGeneration = u64RetireBadTag;
        migration.m_u64TargetProjectionGeneration = u64RetireBadTarget;
        const LineageProjectionWriteResult result =
            buildLineageProjectionFirstMigrationSelector(snapshot, migration);
        check(result.m_eStatus == LineageProjectionStatus::kStored,
              "retire-bad selector stored");
        check(applyWrites(meta, result.m_vWrites, "apply retire-bad selector"),
              "apply retire-bad selector");
    }
    const std::string strRetireBadEntity = rowId('e');
    check(applyWrites(meta,
                      {MetaState::rawPut(
                          MetaState::cfMeta(),
                          entityKey(strProjectRetireBad, strRetireBadEntity),
                          entityValue(strRetireBadEntity, u64RetireBadTag, R"([])"))},
                      "seed retire-bad row"),
          "seed retire-bad row");
    {
        const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
        ProjectionJobIdentity identity;
        identity.m_strJobId = "job-retire-bad";
        identity.m_strProjectId = strProjectRetireBad;
        identity.m_u64TargetProjectionGeneration = u64RetireBadTarget;
        identity.m_u64CanonicalVisibleGeneration = u64RetireBadTag;
        ProjectionPageRequest pageRequest;
        pageRequest.m_identity = identity;
        pageRequest.m_nMaxRows = 10;
        pageRequest.m_u64MaxBytes = 4096;
        const LineageProjectionWriteResult page =
            buildLineageProjectionPage(snapshot, pageRequest);
        check(page.m_eStatus == LineageProjectionStatus::kStored && page.m_bComplete,
              "retire-bad page complete");
        check(applyWrites(meta, page.m_vWrites, "apply retire-bad page"),
              "apply retire-bad page");
    }
    {
        const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
        LineageProjectionFinishRequest finish;
        finish.m_strProjectId = strProjectRetireBad;
        finish.m_strJobId = "job-retire-bad";
        finish.m_u64TargetProjectionGeneration = u64RetireBadTarget;
        finish.m_u64ExpectedPageSeq = 1;
        const LineageProjectionWriteResult result =
            buildLineageProjectionFinishSelector(snapshot, finish);
        check(result.m_eStatus == LineageProjectionStatus::kStored,
              "retire-bad finish stored");
        check(applyWrites(meta, result.m_vWrites, "apply retire-bad finish"),
              "apply retire-bad finish");
    }
    check(applyWrites(meta,
                      {MetaState::rawPut(MetaState::cfMeta(),
                                         retireKey(strProjectRetireBad), "{}")},
                      "write malformed retirement record"),
          "write malformed retirement record");
    {
        const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
        LineageProjectionRetireRequest retire;
        retire.m_strProjectId = strProjectRetireBad;
        retire.m_u64RetiredGeneration = 1;
        retire.m_nMaxKeys = 1;
        const LineageProjectionRetireResult result =
            buildLineageProjectionRetireWrites(snapshot, retire);
        check(result.m_eStatus == LineageProjectionStatus::kMalformedRecord,
              "malformed retirement state blocks retire");
        check(result.m_vWrites.empty(), "malformed retirement state leaves no writes");
    }

    meta.close();
    fs::remove_all(pathDb);
}

}  // namespace

int main() {
    const fs::path pathRoot = uniqueRoot("root");
    fs::remove_all(pathRoot);
    fs::create_directories(pathRoot);
    runMainFlow(pathRoot);
    runFailureFlow(pathRoot);
    fs::remove_all(pathRoot);

    if (g_nFailures != 0) {
        std::cerr << g_nFailures << " failure(s)\n";
        return 1;
    }
    std::cout << "all engine_lineage_projection real-MetaState checks passed\n";
    return 0;
}
