/**
 * @file engine_lineage_cv46_integration_unit.cpp
 * @brief CV46 运行期接线的真实 DistributedEngine 回归。
 *
 * 覆盖：
 *   - 公开重建 API 走 CV46 begin/page/finish，POST/GET 只暴露严格 REBUILD
 *     maintenance_task（12 个既有字段、无反投影字段）；
 *   - 同 Idempotency-Key 重启/重放返回原任务与同一 maintenance_id；不同键可 repeat；
 *   - CV46 selector 永久围栏旧 cv11 分阶段重建与 cv24 reclaim_generation；
 *   - 查询在同一快照读 selector + 登记水位 + active 投影代；
 *   - building 在途 ingest 的 canonical 写入同批镜像到 building 代；
 *   - 维护线程从内部 RUNNING 任务续跑 page/finish，并精确清理退役投影代；
 *   - 独立 conflict resolution 的 canonical 边闭合镜像到 active 投影代。
 */

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include "common/crypto.h"
#include "common/jsonutil.h"
#include "engine/command.h"
#include "engine/distributed_engine.h"
#include "engine/engine_lineage_projection.h"
#include "engine/keycodec.h"
#include "engine/lineage.h"
#include "engine/lineage_auth.h"
#include "engine/lineage_projection.h"
#include "engine/lineage_store.h"
#include "engine/metastate.h"
#include "engine/webrecord.h"
#include "support/engine_unit_fixtures.h"
#include "support/engine_unit_support.h"

namespace fs = std::filesystem;
using namespace sp;
using namespace sp::engine;

namespace {

int g_nChecks = 0;
int g_nFailures = 0;

void check(bool bCondition, const std::string &strWhat) {
    ++g_nChecks;
    if (!bCondition) {
        std::cerr << "FAIL[engine]: " << strWhat << "\n";
        ++g_nFailures;
    }
}

std::string sha(char cFill) { return std::string(64, cFill); }

Json packageRef(const std::string &strId, uint64_t u64Version) {
    return Json{{"kind", "package"}, {"id", strId}, {"version", u64Version}};
}

Json makeConversionFact(const std::string &strSubjectId, size_t nLinkCount) {
    Json jsLinks = Json::array();
    for (size_t nIndex = 0; nIndex < nLinkCount; ++nIndex) {
        char szId[33] = {0};
        std::snprintf(szId, sizeof(szId), "%032zx", nIndex + 1);
        jsLinks.push_back(Json{
            {"type", "converted_to"},
            {"from", packageRef(szId, 1)},
            {"to", packageRef(strSubjectId, 2)},
            {"scope", "RECORD"},
            {"input_roles", Json::array()},
        });
    }
    return Json{
        {"schema_version", 1},
        {"record_type", "platform_conversion"},
        {"native_id", "platform_conversion/" + strSubjectId + "/v2/completed"},
        {"subject", packageRef(strSubjectId, 2)},
        {"source_ref",
         Json{{"package_id", strSubjectId}, {"version", 1}, {"manifest_digest", sha('a')}}},
        {"native_ref", nullptr},
        {"source",
         Json{{"path", "conversion/report.json"},
              {"sha256", sha('b')},
              {"locator", Json{{"kind", "json_pointer"}, {"value", ""}}}}},
        {"links", jsLinks},
        {"gaps", Json::array()},
    };
}

bool seedLineageAdminSession(DistributedEngine &engine, const std::string &strProjectId,
                             const std::string &strUserId,
                             const std::string &strSessionDigest) {
    MetaState &meta = engine.metaForTest();
    WebUserRecord user;
    user.m_strUserId = strUserId;
    user.m_strUsername = strUserId;
    user.m_strUsernameNormalized = strUserId;
    user.m_strDisplayName = "cv46 integration admin";
    user.m_bAdmin = true;
    WebSessionRecord session;
    session.m_strDigest = strSessionDigest;
    session.m_strUserId = strUserId;
    session.m_strProjectId = strProjectId;
    session.m_strKind = "program";
    session.i64AbsoluteExpiresMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count() +
        3600000;
    WebUserProjectRecord grant;
    grant.m_strUserId = strUserId;
    grant.m_strProjectId = strProjectId;
    grant.m_bCanWrite = true;
    (void)meta.putProject(strProjectId,
                          dumpJson(Json{{"project_name", "cv46-integration"}}));
    return meta.putGeneric(MetaState::cfMeta(), keyUser(strUserId), encodeWebUser(user)) &&
           meta.putGeneric(MetaState::cfMeta(), keyWebSession(strSessionDigest),
                           encodeWebSession(session)) &&
           meta.putGeneric(MetaState::cfMeta(), keyUserProject(strUserId, strProjectId),
                           encodeUserProject(grant));
}

std::string applyLineageInternalForTest(DistributedEngine &engine,
                                        const std::string &strCommand,
                                        const std::string &strProjectId) {
    Json jsCommand = parseJsonStrict(strCommand, "cv46 test command");
    jsCommand[lineage::kAuthField] = lineage::makeAuth(
        strProjectId, lineage::kActorInternal, std::string(), std::string(), std::string(),
        0, 0);
    return applyCommandForTest(engine, dumpJson(jsCommand));
}

Json readMetaJsonForTest(DistributedEngine &engine, const std::string &strKey) {
    const auto optValue = engine.metaForTest().getGeneric(MetaState::cfMeta(), strKey);
    if (!optValue.has_value()) {
        return Json::object();
    }
    return parseJsonStrict(*optValue, strKey);
}

std::string projectionPrefix(const std::string &strProject, uint64_t u64Generation) {
    return std::string(lineage_projection::kLineageProjectionNamespace) +
           encodeSegment(strProject) + "/generation/" + encodeUint64(u64Generation) + "/";
}

std::string projectionEntityKey(const std::string &strProject, uint64_t u64Generation,
                                const std::string &strNodeId) {
    return projectionPrefix(strProject, u64Generation) + "entity/" + encodeSegment(strNodeId);
}

std::string projectionEdgeKey(const std::string &strProject, uint64_t u64Generation,
                              const std::string &strRelationId) {
    return projectionPrefix(strProject, u64Generation) + "edge/" + encodeSegment(strRelationId);
}

std::string selectorKey(const std::string &strProject) {
    return std::string(lineage_projection::kLineageProjectionNamespace) +
           encodeSegment(strProject) + "/selector";
}

uint64_t readActiveProjectionGeneration(DistributedEngine &engine,
                                        const std::string &strProject) {
    return readMetaJsonForTest(engine, selectorKey(strProject))
        .value("active_projection_generation", uint64_t{0});
}

bool hasOnlyPublicTaskFields(const Json &jsTask) {
    static const char *kFields[] = {"maintenance_id", "project_id", "kind", "state",
                                    "revision",       "scan_watermark", "covered_watermark",
                                    "processed",      "gap_count",     "created_at",
                                    "completed_at",   "error_code"};
    for (const char *szField : kFields) {
        if (!jsTask.contains(szField)) {
            return false;
        }
    }
    for (const auto &pairField : jsTask.items()) {
        bool bKnown = false;
        for (const char *szField : kFields) {
            if (pairField.key() == szField) {
                bKnown = true;
                break;
            }
        }
        if (!bKnown) {
            return false;
        }
    }
    return true;
}

void runIntegration(const fs::path &pathRoot) {
    const fs::path pathDb = pathRoot / "cv46-integration";
    fs::remove_all(pathDb);
    Config config = makeEngineConfig(pathDb);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "CV46 集成：引擎启动");
    waitEngineLeader(engine, "CV46 集成");

    const std::string strProject = "33333333333333333333333333333333";
    const std::string strUserId = "cv46-admin";
    const std::string strSession(64, 'd');
    check(seedLineageAdminSession(engine, strProject, strUserId, strSession),
          "CV46 集成：管理员会话");
    check(engine.lineageAdmin(true, 0, int64_t{1760000000000}, strUserId, strSession).m_nStatus ==
              200,
          "CV46 集成：启用血缘");

    Json jsFact = makeConversionFact(std::string(32, 'f'), 1);
    std::string strError;
    check(lineage::normalizeNativeFact(jsFact, strError), "CV46 集成：事实规范化");
    check(engine.lineageIngest(strProject, {jsFact}).m_nStatus == 200,
          "CV46 集成：登记事实");

    // 1) 公开 API：CV46 同步路径，公开任务严格 REBUILD 形状。
    EngineResult first = engine.lineageCreateRebuild(strProject, Json::object(), strUserId,
                                                     strSession, "cv46-key-1");
    check(first.m_nStatus == 202 && first.m_jsBody.value("kind", "") == "REBUILD" &&
              first.m_jsBody.value("state", "") == "COMPLETE",
          "CV46 集成：公开重建完成且 kind=REBUILD：" + dumpJson(first.m_jsBody));
    check(hasOnlyPublicTaskFields(first.m_jsBody),
          "CV46 集成：POST 只返回严格 maintenance_task 字段");
    const std::string strTaskId = first.m_jsBody.value("maintenance_id", "");
    check(strTaskId.size() == 32, "CV46 集成：任务编号 32 位");
    check(first.m_jsBody.value("processed", size_t{0}) >= 1,
          "CV46 集成：扫描到事实行");
    const EngineResult firstGet = engine.lineageGetRebuild(strProject, strTaskId);
    check(firstGet.m_nStatus == 200 && firstGet.m_jsBody.value("kind", "") == "REBUILD",
          "CV46 集成：GET 返回严格 REBUILD 任务");
    check(firstGet.m_jsBody == first.m_jsBody,
          "CV46 集成：POST 与 GET 使用同一 checked task 解码");
    check(metaStateForTest(engine)->maxCommandVersion() >=
              cmd::kLineageProjectionCommandVersion,
          "CV46 集成：已应用命令水位达到 46");

    // 2) 查询走 active 投影代。
    EngineResult trace = engine.lineageQuery(strProject, "TRACE",
                                             Json{{"root", jsFact["subject"]}}, strUserId,
                                             strSession);
    check(trace.m_nStatus == 200, "CV46 集成：切换后查询命中投影");
    const uint64_t u64FirstProjection = readActiveProjectionGeneration(engine, strProject);
    check(u64FirstProjection != 0, "CV46 集成：selector active 投影代非零");

    // 3) 同键重放：同 maintenance_id、状态 COMPLETE、不另起代。
    EngineResult replay = engine.lineageCreateRebuild(strProject, Json::object(), strUserId,
                                                      strSession, "cv46-key-1");
    check(replay.m_nStatus == 202 &&
              replay.m_jsBody.value("maintenance_id", "") == strTaskId &&
              readActiveProjectionGeneration(engine, strProject) == u64FirstProjection,
          "CV46 集成：同 Idempotency-Key 重放原任务、不另起代");

    // 4) 不同键 repeat：active 前进，旧代由维护精确退役。
    EngineResult second = engine.lineageCreateRebuild(strProject, Json::object(), strUserId,
                                                      strSession, "cv46-key-2");
    check(second.m_nStatus == 202 && second.m_jsBody.value("state", "") == "COMPLETE" &&
              second.m_jsBody.value("maintenance_id", "") != strTaskId,
          "CV46 集成：不同键允许 repeat rebuild");
    const std::string strSecondTaskId = second.m_jsBody.value("maintenance_id", "");
    const uint64_t u64SecondProjection = readActiveProjectionGeneration(engine, strProject);
    check(u64SecondProjection != u64FirstProjection,
          "CV46 集成：repeat 后 active 投影代前进");
    (void)engine.lineageGetRebuild(strProject, strSecondTaskId);

    // 5) 旧 cv11 分阶段重建被永久 selector 围栏拒绝（且不写 canonical）。
    const std::string strLegacyPhase = applyLineageInternalForTest(
        engine,
        cmd::encodeLineageRebuildPhase(strProject, std::string(32, '9'), "prepare", 0, 0,
                                       "2026-12-07T00:00:00Z"),
        strProject);
    check(parseJsonStrict(strLegacyPhase, "legacy phase").value("code", "") ==
              "lineage_projection_upgrade_required",
          "CV46 集成：旧 cv11 prepare 被 selector 围栏拒绝");

    // 6) 旧 cv24 reclaim_generation 同样被围栏拒绝。
    const std::string strLegacyReclaim = applyLineageInternalForTest(
        engine,
        cmd::encodeLineageReclaimGeneration(strProject, 1, u64SecondProjection, 0, 0, 512,
                                            "2026-12-07T00:00:00Z"),
        strProject);
    check(parseJsonStrict(strLegacyReclaim, "legacy reclaim").value("code", "") ==
              "lineage_projection_upgrade_required",
          "CV46 集成：旧 cv24 reclaim 被 selector 围栏拒绝");

    // 7) 维护续跑：直接 begin 后由 sweep 完成 page/finish，并精确退役旧代。
    const std::string strResumeProject = "44444444444444444444444444444444";
    check(seedLineageAdminSession(engine, strResumeProject, strUserId, strSession),
          "CV46 续跑：管理员会话");
    Json jsResumeFact = makeConversionFact(std::string(32, 'd'), 1);
    check(lineage::normalizeNativeFact(jsResumeFact, strError), "CV46 续跑：事实规范化");
    check(engine.lineageIngest(strResumeProject, {jsResumeFact}).m_nStatus == 200,
          "CV46 续跑：登记事实");
    const std::string strResumeTaskId(32, 'a');
    const std::string strBegin = applyLineageInternalForTest(
        engine,
        lineage_projection::encodeLineageProjectionBegin(
            strResumeProject, strResumeTaskId, 0, 1, "2026-12-07T00:00:00Z"),
        strResumeProject);
    const Json jsBegin = parseJsonStrict(strBegin, "cv46 begin");
    check(jsBegin.value("ok", false), "CV46 续跑：直接 begin 成功：" + strBegin);
    // begin 后立即 ingest，首屏尚未执行：canonical 写入必须同批镜像 building 代，
    // 且维护不能因本作业的镜像已存在而拒绝推进首屏。
    Json jsInterleaved = makeConversionFact(std::string(32, 'e'), 2);
    check(lineage::normalizeNativeFact(jsInterleaved, strError),
          "CV46 续跑：交错事实规范化");
    const uint64_t u64ResumeBuilding =
        readMetaJsonForTest(engine, selectorKey(strResumeProject))
            .value("building_projection_generation", uint64_t{0});
    check(u64ResumeBuilding != 0, "CV46 续跑：building 代已登记");
    check(engine.lineageIngest(strResumeProject, {jsInterleaved}).m_nStatus == 200,
          "CV46 续跑：building 在途 ingest 成功");
    const std::string strInterleavedNode =
        lineage::nodeId(strResumeProject, jsInterleaved["subject"]);
    check(!readMetaJsonForTest(engine,
                               projectionEntityKey(strResumeProject, u64ResumeBuilding,
                                                   strInterleavedNode))
               .empty(),
          "CV46 续跑：交错事实同批镜像进 building 代");
    const std::string strWrongJobPage = applyLineageInternalForTest(
        engine,
        lineage_projection::encodeLineageProjectionPage(
            strResumeProject, strResumeTaskId, std::string(32, 'b'),
            u64ResumeBuilding, 1, 0, {}, 1,
            lineage_projection::kLineageProjectionDefaultPageBytes,
            "2026-12-07T00:00:01Z"),
        strResumeProject);
    check(parseJsonStrict(strWrongJobPage, "cv46 wrong job page").value("code", "") ==
              "lineage_projection_conflict",
          "CV46 续跑：相同目标代拒绝其他作业认领首屏");

    bool bResumeComplete = false;
    for (int nSweep = 0; nSweep < 8 && !bResumeComplete; ++nSweep) {
        (void)lineageMaintenanceSweepForTest(engine);
        bResumeComplete = readActiveProjectionGeneration(engine, strResumeProject) != 0;
    }
    check(bResumeComplete, "CV46 续跑：维护完成 begin/page/finish");
    check(readMetaJsonForTest(
              engine, "lineage/maintenance/" + encodeSegment(strResumeProject) + "/" +
                          strResumeTaskId)
                  .value("state", "") == "COMPLETE",
          "CV46 续跑：公开任务镜像 COMPLETE");
    check(engine.lineageQuery(strResumeProject, "TRACE",
                              Json{{"root", jsInterleaved["subject"]}}, strUserId, strSession)
                  .m_nStatus == 200,
          "CV46 续跑：交错事实切换后可查询");

    // 8) 再次 repeat 后由维护清理退役代；旧代前缀变为空。
    const uint64_t u64BeforeRetire = readActiveProjectionGeneration(engine, strResumeProject);
    EngineResult retireTrigger = engine.lineageCreateRebuild(
        strResumeProject, Json::object(), strUserId, strSession, "cv46-resume-key-2");
    check(retireTrigger.m_nStatus == 202, "CV46 退役：repeat 成功");
    for (int nSweep = 0; nSweep < 8; ++nSweep) {
        (void)lineageMaintenanceSweepForTest(engine);
        if (metaStateForTest(engine)
                ->scanGeneric(MetaState::cfMeta(),
                              projectionPrefix(strResumeProject, u64BeforeRetire))
                .empty()) {
            break;
        }
    }
    check(metaStateForTest(engine)
              ->scanGeneric(MetaState::cfMeta(),
                            projectionPrefix(strResumeProject, u64BeforeRetire))
              .empty(),
          "CV46 退役：旧投影代被精确清理");
    check(engine.lineageQuery(strResumeProject, "TRACE",
                              Json{{"root", jsResumeFact["subject"]}}, strUserId, strSession)
                  .m_nStatus == 200,
          "CV46 退役：canonical 与查询保留");

    // 9) GET 严格 kind/checked 解码：跨 kind 404、损坏 503、旧 REBUILD 行只保留公开字段。
    const std::string strBackfillId(32, 'b');
    check(metaStateForTest(engine)->putGeneric(
              MetaState::cfMeta(),
              "lineage/maintenance/" + encodeSegment(strProject) + "/" + strBackfillId,
              dumpJson(Json{{"kind", "BACKFILL"}})),
          "CV46 GET：写入 BACKFILL 行");
    check(engine.lineageGetRebuild(strProject, strBackfillId).m_nStatus == 404,
          "CV46 GET：跨 kind（BACKFILL）按不存在返回 404");
    const std::string strMalformedId(32, 'c');
    check(metaStateForTest(engine)->putGeneric(
              MetaState::cfMeta(),
              "lineage/maintenance/" + encodeSegment(strProject) + "/" + strMalformedId,
              dumpJson(Json{{"kind", "REBUILD"},
                            {"maintenance_id", strMalformedId},
                            {"project_id", strProject}})),
          "CV46 GET：写入损坏 REBUILD 行");
    check(engine.lineageGetRebuild(strProject, strMalformedId).m_nStatus == 503,
          "CV46 GET：损坏 REBUILD 行显式 503");
    const std::string strLegacyId(32, 'e');
    const Json jsLegacyRow = {
        {"maintenance_id", strLegacyId},
        {"project_id", strProject},
        {"kind", "REBUILD"},
        {"state", "COMPLETE"},
        {"revision", 3},
        {"scan_watermark", 0},
        {"covered_watermark", 0},
        {"processed", 7},
        {"gap_count", 0},
        {"created_at", "2025-01-01T00:00:00Z"},
        {"completed_at", nullptr},
        {"error_code", nullptr},
        // 旧/未来内部字段：必须不泄露。
        {"job_id", strLegacyId},
        {"cursor_family", "edge"},
        {"after_key_b64", ""},
        {"page_seq", 9},
        {"building", 4}};
    check(metaStateForTest(engine)->putGeneric(
              MetaState::cfMeta(),
              "lineage/maintenance/" + encodeSegment(strProject) + "/" + strLegacyId,
              dumpJson(jsLegacyRow)),
          "CV46 GET：写入旧 REBUILD 行");
    const EngineResult legacyGet = engine.lineageGetRebuild(strProject, strLegacyId);
    check(legacyGet.m_nStatus == 200 && hasOnlyPublicTaskFields(legacyGet.m_jsBody),
          "CV46 GET：旧 REBUILD 行保留公开字段且丢弃内部字段");
    check(legacyGet.m_jsBody.value("maintenance_id", "") == strLegacyId &&
              legacyGet.m_jsBody.value("state", "") == "COMPLETE" &&
              legacyGet.m_jsBody.value("processed", uint64_t{0}) == 7 &&
              legacyGet.m_jsBody["completed_at"].is_null() &&
              legacyGet.m_jsBody["error_code"].is_null() &&
              !legacyGet.m_jsBody.contains("job_id"),
          "CV46 GET：旧字段逐值保留，内部字段不泄露");

    // 10) 独立 conflict resolution：canonical 边闭合必须同批镜像到 active 投影。
    Json jsConflict = jsFact;
    jsConflict["gaps"] = Json::array(
        {Json{{"field", "source_frame_map"}, {"reason", "REFERENCE_MISSING"}}});
    check(lineage::normalizeNativeFact(jsConflict, strError),
          "CV46 冲突：变体事实规范化");
    EngineResult ingestedConflict = engine.lineageIngest(strProject, {jsConflict});
    check(ingestedConflict.m_nStatus == 200 &&
              ingestedConflict.m_jsBody.value("conflicts", size_t{0}) == 1,
          "CV46 冲突：生成矛盾组");
    EngineResult conflicts = engine.lineageListConflicts(strProject, "OPEN", 50, "");
    const std::string strConflictId =
        conflicts.m_nStatus == 200 && !conflicts.m_jsBody["items"].empty()
            ? conflicts.m_jsBody["items"][0].value("conflict_id", "")
            : std::string();
    check(strConflictId.size() == 32, "CV46 冲突：矛盾组编号");
    if (strConflictId.size() == 32) {
        EngineResult one = engine.lineageGetConflict(strProject, strConflictId);
        check(one.m_nStatus == 200 && one.m_jsBody["variants"].size() == 2,
              "CV46 冲突：两个变体");
        if (one.m_nStatus == 200) {
            const uint64_t u64Revision = one.m_jsBody.value("revision", uint64_t{1});
            EngineResult resolved = engine.lineageResolveConflict(
                strProject, strConflictId,
                Json{{"expected_revision", u64Revision},
                     {"decision", "REJECT_ALL"},
                     {"reason", "cv46 mirror"}},
                strUserId, strSession, "");
            check(resolved.m_nStatus == 200, "CV46 冲突：人工决定成功");
            const uint64_t u64Active = readActiveProjectionGeneration(engine, strProject);
            const auto iterHistory = resolved.m_jsBody.find("history");
            const uint64_t u64CloseSeq = iterHistory != resolved.m_jsBody.end() &&
                                             !iterHistory->empty()
                                         ? iterHistory->back().value("registration_seq", uint64_t{0})
                                         : 0;
            bool bMirrorMatched = u64CloseSeq != 0 && !jsFact["links"].empty();
            for (const Json &jsLink : jsFact["links"]) {
                const auto fnRelationId = [&](const Json &jsRecord) {
                    return lineage::relationId(strProject, jsLink["from"], jsLink["to"],
                                               jsLink["type"].get<std::string>(),
                                               jsLink["scope"].get<std::string>(),
                                               lineage::recordSha256(jsRecord));
                };
                const std::string strAcceptedRelation = fnRelationId(jsFact);
                const std::string strRejectedRelation = fnRelationId(jsConflict);
                const auto optCanonical = metaStateForTest(engine)->getGeneric(
                    MetaState::cfMeta(),
                    lineage::LineageStore::edgeKey(strProject, strAcceptedRelation));
                const auto optProjected = metaStateForTest(engine)->getGeneric(
                    MetaState::cfMeta(),
                    projectionEdgeKey(strProject, u64Active, strAcceptedRelation));
                const Json jsCloseSeq = optCanonical
                    ? parseJsonStrict(*optCanonical, "canonical closed edge")
                          .value("valid_to_seq", Json())
                    : Json();
                if (!optCanonical || optCanonical != optProjected || jsCloseSeq != u64CloseSeq) {
                    bMirrorMatched = false;
                }
                // 冲突变体有事实/证据，但从未获准创建边。
                check(!metaStateForTest(engine)->getGeneric(
                           MetaState::cfMeta(),
                           lineage::LineageStore::edgeKey(strProject, strRejectedRelation)) &&
                          !metaStateForTest(engine)->getGeneric(
                              MetaState::cfMeta(),
                              projectionEdgeKey(strProject, u64Active, strRejectedRelation)),
                      "CV46 冲突：未接纳变体不生成边");
            }
            check(bMirrorMatched, "CV46 冲突：边闭合逐字节镜像到 active 投影");
        }
    }

    engine.stop();
}

}  // namespace

int main() {
    const char *szRoot = std::getenv("SP_ENGINE_UNIT_ROOT");
    const fs::path pathRoot = (szRoot != nullptr && *szRoot != '\0')
                                  ? fs::path(szRoot)
                                  : fs::path("/tmp/sp-engine-lineage-cv46");
    fs::remove_all(pathRoot);
    fs::create_directories(pathRoot);
    runIntegration(pathRoot);
    fs::remove_all(pathRoot);
    std::cout << "CV46 集成：" << g_nChecks << " 项检查，失败 " << g_nFailures << " 项\n";
    return g_nFailures == 0 ? 0 : 1;
}
