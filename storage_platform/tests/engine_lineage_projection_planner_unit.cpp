/**
 * @file engine_lineage_projection_planner_unit.cpp
 * @brief CV46 disjoint 运行期 planner 的真实 MetaState 回归。
 *
 * 覆盖 begin/page/finish/retire handler、legacy fence、任务 status/progress、重复 rebuild、
 * 退役任务、common-writer mirror helper，以及跨第二次 flip + 真实 cleanup 的旧读快照。
 * 不接共享 dispatcher，不注册 CMake；证明 process-local 行为与原子落盘。
 */

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <unistd.h>
#include <vector>

#include "common/config.h"
#include "common/crypto.h"
#include "common/jsonutil.h"
#include "engine/engine_lineage_projection.h"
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

std::string projectionKey(const std::string &strProject, std::uint64_t u64Generation,
                          ProjectionRowFamily eFamily, const std::string &strId) {
    const char *szFamily = eFamily == ProjectionRowFamily::kEntity ? "entity/" : "edge/";
    return std::string(kLineageProjectionNamespace) + encodeSegment(strProject) +
           "/generation/" + encodeUint64(u64Generation) + "/" + szFamily +
           encodeSegment(strId);
}

std::string projectionGenerationPrefix(const std::string &strProject,
                                       std::uint64_t u64Generation) {
    return std::string(kLineageProjectionNamespace) + encodeSegment(strProject) +
           "/generation/" + encodeUint64(u64Generation) + "/";
}

std::string selectorKey(const std::string &strProject) {
    return std::string(kLineageProjectionNamespace) + encodeSegment(strProject) +
           "/selector";
}

std::string retireKey(const std::string &strProject) {
    return std::string(kLineageProjectionRetireNamespace) + encodeSegment(strProject);
}

std::string entityValue(const std::string &strId, std::uint64_t u64Generation) {
    return R"({"schema_version":1,"node_id":")" + strId +
           R"(","ref":{"kind":"episode","id":"episode-1"},"state":"KNOWN","first_seq":1,"generation":)" +
           std::to_string(u64Generation) +
           R"(,"revisions":[{"seq":1,"state":"PENDING_REFERENCE"},{"seq":2,"state":"KNOWN"}]})";
}

std::string edgeValue(const std::string &strId, std::uint64_t u64Generation,
                      const std::string &strValidTo) {
    return R"({"schema_version":1,"relation_id":")" + strId +
           R"(","type":"stored_as","from_node_id":")" + rowId('f') +
           R"(","to_node_id":")" + rowId('e') +
           R"(","scope":"RECORD","input_roles":[],"valid_from_seq":1,"valid_to_seq":)" +
           strValidTo + R"(,"generation":)" + std::to_string(u64Generation) + "}";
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

Json parseCommand(const std::string &strCommand) {
    return parseJsonStrict(strCommand, "lineage projection command");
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

bool taskCursor(const Json &jsTask, ProjectionCursor &cursor) {
    const std::string strFamily = jsTask.value("cursor_family", std::string("entity"));
    std::string strAfterB64 = jsTask.value("after_key_b64", std::string());
    if (strFamily == "entity") {
        cursor.m_eFamily = ProjectionRowFamily::kEntity;
    } else if (strFamily == "edge") {
        cursor.m_eFamily = ProjectionRowFamily::kEdge;
    } else {
        return false;
    }
    return base64UrlDecode(strAfterB64, cursor.m_strAfterCanonicalKey);
}

fs::path uniqueRoot() {
    return fs::temp_directory_path() /
           ("sp-lineage-projection-planner-" + std::to_string(::getpid()));
}

struct PageRun {
    bool m_bComplete = false;
    std::uint64_t m_u64PageSeq = 0;
    Json m_jsTask = Json::object();
};

PageRun runPlannerPages(MetaState &meta, const std::string &strProject,
                        const std::string &strTaskId, const std::string &strJobId,
                        std::uint64_t u64Target, std::uint64_t u64CanonicalTag,
                        const Json &jsInitialTask, std::uint64_t &u64ApplyIndex) {
    PageRun run;
    run.m_jsTask = jsInitialTask;
    ProjectionCursor cursor;
    std::uint64_t u64ExpectedPageSeq = 0;
    for (int nPage = 0; nPage < 64; ++nPage) {
        if (!taskCursor(run.m_jsTask, cursor)) {
            check(false, "task cursor decode");
            break;
        }
        const std::string strCommand = encodeLineageProjectionPage(
            strProject, strTaskId, strJobId, u64Target, u64CanonicalTag,
            u64ExpectedPageSeq, cursor, 1, 4096, "2026-12-07T00:00:00Z");
        const LineageProjectionApplyResult applied =
            applyLineageProjectionCommand(meta, ++u64ApplyIndex, parseCommand(strCommand));
        check(applied.m_nStatus == 200, "page handler status: " + applied.m_strMessage);
        if (applied.m_nStatus != 200) {
            break;
        }
        run.m_jsTask = applied.m_jsBody;
        u64ExpectedPageSeq = run.m_jsTask.value("page_seq", std::uint64_t{0});
        run.m_u64PageSeq = u64ExpectedPageSeq;
        run.m_bComplete = run.m_jsTask.value("builder_done", false);
        if (run.m_bComplete) {
            break;
        }
    }
    return run;
}

void runPlannerFlow(const fs::path &pathRoot) {
    const fs::path pathDb = pathRoot / "planner";
    fs::remove_all(pathDb);
    Config config;
    config.m_pathRoot = pathDb;
    MetaState meta(config, "lineage-projection-planner");
    meta.open();

    const std::string strProject = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    const std::uint64_t u64CanonicalTag = 2;
    const std::string strTaskId = rowId('a');
    const std::string strTaskId2 = rowId('b');
    const std::string strEntityVisible = rowId('1');
    const std::string strEntityHidden = rowId('2');
    const std::string strEdgeVisible = rowId('3');
    const std::string strEdgeHidden = rowId('4');
    const std::string strEntityLater = rowId('5');
    const std::string strVisibleValue = entityValue(strEntityVisible, u64CanonicalTag);
    const std::string strHiddenValue = entityValue(strEntityHidden, 1);
    const std::string strEdgeVisibleValue =
        edgeValue(strEdgeVisible, u64CanonicalTag, "2");
    const std::string strEdgeHiddenValue = edgeValue(strEdgeHidden, 1, "null");
    const std::string strLaterValue = entityValue(strEntityLater, u64CanonicalTag);

    check(applyWrites(meta,
                      {MetaState::rawPut(
                           MetaState::cfMeta(),
                           "lineage/generation/" + encodeSegment(strProject),
                           dumpJson({{"project_id", strProject},
                                     {"active", u64CanonicalTag},
                                     {"building", nullptr},
                                     {"covered_seq", 0}})),
                       MetaState::rawPut(MetaState::cfMeta(),
                                         entityKey(strProject, strEntityVisible),
                                         strVisibleValue),
                       MetaState::rawPut(MetaState::cfMeta(),
                                         entityKey(strProject, strEntityHidden),
                                         strHiddenValue),
                       MetaState::rawPut(MetaState::cfMeta(),
                                         edgeKey(strProject, strEdgeVisible),
                                         strEdgeVisibleValue),
                       MetaState::rawPut(MetaState::cfMeta(),
                                         edgeKey(strProject, strEdgeHidden),
                                         strEdgeHiddenValue)},
                      "seed legacy generation and canonical rows"),
          "seed planner fixture");

    {
        const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
        std::string strError;
        check(!lineageProjectionLegacyRebuildBlocked(snapshot, strProject, strError),
              "legacy rebuild allowed before activation");
    }

    std::uint64_t u64ApplyIndex = 100;
    const std::uint64_t u64FirstTarget = u64ApplyIndex;
    const LineageProjectionApplyResult begin =
        applyLineageProjectionCommand(
            meta, u64ApplyIndex,
            parseCommand(encodeLineageProjectionBegin(strProject, strTaskId, 0,
                                                      u64CanonicalTag,
                                                      "2026-12-07T00:00:00Z")));
    check(begin.m_nStatus == 200, "begin first status: " + begin.m_strMessage);
    check(begin.m_jsBody.value("kind", "") == "PROJECTION_REBUILD",
          "begin writes projection rebuild task");
    check(begin.m_jsBody.value("building", std::uint64_t{0}) == u64ApplyIndex,
          "begin target equals apply index");
    check(begin.m_jsBody.value("active", std::uint64_t{1}) == 0,
          "first begin active is zero");
    const Json jsSelector = readJsonOrNull(meta, selectorKey(strProject));
    check(!jsSelector.is_null() &&
              jsSelector.value("canonical_visible_generation", std::uint64_t{0}) ==
                  u64CanonicalTag &&
              jsSelector.value("active_projection_generation", std::uint64_t{1}) == 0 &&
              jsSelector.value("building_projection_generation", std::uint64_t{0}) ==
                  u64ApplyIndex,
          "first activation persists selector as the fence");
    check(!meta.getGeneric(MetaState::cfMeta(),
                           "lineage/projection_fence/" + encodeSegment(strProject))
               .has_value(),
          "no separate projection fence record");
    {
        const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
        std::string strError;
        check(lineageProjectionLegacyRebuildBlocked(snapshot, strProject, strError),
              "legacy rebuild blocked by strict selector presence");
    }
    // Same first job replay is identified by selector + persisted task, not a fence.
    const LineageProjectionApplyResult beginReplay =
        applyLineageProjectionCommand(
            meta, u64ApplyIndex,
            parseCommand(encodeLineageProjectionBegin(strProject, strTaskId, 0,
                                                      u64CanonicalTag,
                                                      "2026-12-07T00:00:00Z")));
    check(beginReplay.m_nStatus == 200 &&
              beginReplay.m_jsBody.value("building", std::uint64_t{0}) == u64ApplyIndex,
          "first job replay proven by selector + task");

    const PageRun firstPages =
        runPlannerPages(meta, strProject, strTaskId, strTaskId, u64FirstTarget,
                        u64CanonicalTag, begin.m_jsBody, u64ApplyIndex);
    check(firstPages.m_bComplete, "first rebuild pages EOF");
    check(firstPages.m_jsTask.value("processed", std::uint64_t{0}) == 4,
          "first task processed four rows");
    check(firstPages.m_jsTask.value("state", "") == "RUNNING",
          "page EOF keeps task RUNNING until finish");

    const LineageProjectionApplyResult firstFinish =
        applyLineageProjectionCommand(
            meta, ++u64ApplyIndex,
            parseCommand(encodeLineageProjectionFinish(
                strProject, strTaskId, strTaskId, u64FirstTarget,
                firstPages.m_jsTask.value("page_seq", std::uint64_t{0}),
                "2026-12-07T00:01:00Z")));
    check(firstFinish.m_nStatus == 200, "first finish status: " + firstFinish.m_strMessage);
    check(firstFinish.m_jsBody.value("state", "") == "COMPLETE",
          "first finish task COMPLETE");
    check(firstFinish.m_jsBody.value("active", std::uint64_t{0}) == u64FirstTarget,
          "first finish activates first target");
    check(!firstFinish.m_jsBody.contains("retire_task_id"),
          "first migration installs no retirement task");

    // Common-writer mirror helper: accepted canonical + mirror in one batch after EOF.
    {
        const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
        std::vector<MetaState::RawWrite> vWrites = {
            MetaState::rawPut(MetaState::cfMeta(),
                              entityKey(strProject, strEntityLater),
                              strLaterValue),
        };
        std::string strError;
        check(appendLineageProjectionMirrorWrites(snapshot, strProject, vWrites, strError),
              "mirror helper appends: " + strError);
        check(applyWrites(meta, vWrites, "apply canonical + mirror helper batch"),
              "apply mirror helper batch");
    }
    std::string strProjectionValue;
    check(readString(meta,
                     projectionKey(strProject, u64FirstTarget, ProjectionRowFamily::kEntity,
                                   strEntityLater),
                     strProjectionValue) &&
              strProjectionValue == strLaterValue,
          "mirror helper updates active projection after EOF");

    // Repeat rebuild: expected active 100 -> target 300 (apply index).
    const std::uint64_t u64SecondTarget = 300;
    u64ApplyIndex = u64SecondTarget;
    const LineageProjectionApplyResult beginSecond =
        applyLineageProjectionCommand(
            meta, u64ApplyIndex,
            parseCommand(encodeLineageProjectionBegin(strProject, strTaskId2, u64FirstTarget,
                                                      u64CanonicalTag,
                                                      "2026-12-07T00:02:00Z")));
    check(beginSecond.m_nStatus == 200,
          "begin repeat status: " + beginSecond.m_strMessage);
    check(beginSecond.m_jsBody.value("active", std::uint64_t{0}) == u64FirstTarget &&
              beginSecond.m_jsBody.value("building", std::uint64_t{0}) == u64SecondTarget,
          "repeat begin freezes active and uses apply-index target");

    const PageRun secondPages =
        runPlannerPages(meta, strProject, strTaskId2, strTaskId2, u64SecondTarget,
                        u64CanonicalTag, beginSecond.m_jsBody, u64ApplyIndex);
    check(secondPages.m_bComplete, "second rebuild pages EOF");
    check(secondPages.m_jsTask.value("processed", std::uint64_t{0}) == 5,
          "second task processed five canonical rows");

    {
        const MetaStateReadSnapshot oldSnapshot = meta.beginReadSnapshot();
        const LineageProjectionApplyResult secondFinish =
            applyLineageProjectionCommand(
                meta, ++u64ApplyIndex,
                parseCommand(encodeLineageProjectionFinish(
                    strProject, strTaskId2, strTaskId2, u64SecondTarget,
                    secondPages.m_jsTask.value("page_seq", std::uint64_t{0}),
                    "2026-12-07T00:03:00Z")));
        check(secondFinish.m_nStatus == 200,
              "second finish status: " + secondFinish.m_strMessage);
        check(secondFinish.m_jsBody.value("state", "") == "COMPLETE" &&
                  secondFinish.m_jsBody.value("active", std::uint64_t{0}) == u64SecondTarget,
              "second finish activates target 300");
        const std::string strRetireTaskId =
            secondFinish.m_jsBody.value("retire_task_id", std::string());
        check(strRetireTaskId.size() == 32, "second finish installs retirement task id");
        check(!readJsonOrNull(meta, retireKey(strProject)).is_null(),
              "second finish installs retirement record");
        {
            const LineageProjectionSelectorRead selector =
                readLineageProjectionSelector(meta.beginReadSnapshot(), strProject);
            check(selector.m_eStatus == LineageProjectionStatus::kOk &&
                      selector.m_selector.m_u64CanonicalVisibleGeneration == u64CanonicalTag &&
                      selector.m_selector.m_u64ActiveProjectionGeneration == u64SecondTarget &&
                      selector.m_selector.m_u64BuildingProjectionGeneration == 0,
                  "second flip retains canonical tag");
        }

        std::string strAfter;
        std::uint64_t u64RetirePages = 0;
        for (;;) {
            const std::string strCommand = encodeLineageProjectionRetire(
                strProject, strRetireTaskId, u64FirstTarget, strAfter, 1, "2026-12-07T00:04:00Z");
            const LineageProjectionApplyResult retired =
                applyLineageProjectionCommand(meta, ++u64ApplyIndex, parseCommand(strCommand));
            check(retired.m_nStatus == 200, "retire handler status: " + retired.m_strMessage);
            if (retired.m_nStatus != 200) {
                break;
            }
            ++u64RetirePages;
            if (retired.m_jsBody.value("state", "") == "COMPLETE") {
                break;
            }
            if (!base64UrlDecode(retired.m_jsBody.value("after_key_b64", std::string()),
                                 strAfter)) {
                check(false, "retire cursor decode");
                break;
            }
            if (u64RetirePages > 16) {
                check(false, "retire page loop");
                break;
            }
        }
        check(u64RetirePages == 3, "retire paginates three rows");
        check(!meta.getGeneric(MetaState::cfMeta(), retireKey(strProject)).has_value(),
              "retire task clears retirement record at EOF");
        check(meta.scanGeneric(MetaState::cfMeta(),
                               projectionGenerationPrefix(strProject, u64FirstTarget))
                  .empty(),
              "retired projection generation removed");

        {
            const LineageProjectionSelectorRead oldSelector =
                readLineageProjectionSelector(oldSnapshot, strProject);
            check(oldSelector.m_eStatus == LineageProjectionStatus::kOk &&
                      oldSelector.m_selector.m_u64ActiveProjectionGeneration == u64FirstTarget &&
                      oldSelector.m_selector.m_u64BuildingProjectionGeneration == u64SecondTarget,
                  "old snapshot sees pre-second-flip selector");
            std::string strOldRow;
            check(readString(oldSnapshot,
                             projectionKey(strProject, u64FirstTarget, ProjectionRowFamily::kEntity,
                                           strEntityVisible),
                             strOldRow) &&
                      strOldRow == strVisibleValue,
                  "old snapshot sees retired generation after cleanup");
        }
    }
    {
        const MetaStateReadSnapshot newSnapshot = meta.beginReadSnapshot();
        const LineageProjectionSelectorRead newSelector =
            readLineageProjectionSelector(newSnapshot, strProject);
        check(newSelector.m_eStatus == LineageProjectionStatus::kOk &&
                  newSelector.m_selector.m_u64ActiveProjectionGeneration == u64SecondTarget &&
                  newSelector.m_selector.m_u64BuildingProjectionGeneration == 0,
              "new snapshot sees second flip");
        check(newSnapshot.get(MetaState::cfMeta(),
                              projectionKey(strProject, u64FirstTarget,
                                            ProjectionRowFamily::kEntity,
                                            strEntityVisible),
                              strProjectionValue) ==
                  MetaStateReadSnapshot::LookupStatus::kAbsent,
              "new snapshot no longer sees retired generation");
    }

    std::string strCanonical;
    check(readString(meta, entityKey(strProject, strEntityVisible), strCanonical) &&
              strCanonical == strVisibleValue,
          "canonical revisions preserved");
    check(readString(meta,
                     projectionKey(strProject, u64SecondTarget, ProjectionRowFamily::kEntity,
                                   strEntityVisible),
                     strProjectionValue) &&
              strProjectionValue == strCanonical,
          "active projection entity preserves bytes");
    check(readString(meta, edgeKey(strProject, strEdgeVisible), strCanonical) &&
              strCanonical == strEdgeVisibleValue,
          "canonical closed edge preserved");
    check(readString(meta,
                     projectionKey(strProject, u64SecondTarget, ProjectionRowFamily::kEdge,
                                   strEdgeVisible),
                     strProjectionValue) &&
              strProjectionValue == strCanonical,
          "active projection closed edge preserves bytes");
    check(readString(meta, entityKey(strProject, strEntityHidden), strCanonical) &&
              strCanonical == strHiddenValue,
          "hidden canonical entity preserved");
    check(readString(meta, edgeKey(strProject, strEdgeHidden), strCanonical) &&
              strCanonical == strEdgeHiddenValue,
          "hidden canonical edge preserved");
    check(meta.getGeneric(MetaState::cfMeta(),
                          projectionKey(strProject, u64SecondTarget,
                                        ProjectionRowFamily::kEntity, strEntityHidden))
              .has_value() == false,
          "hidden entity absent from active projection");

    // A completed PROJECTION_RETIRE task must not block the next rebuild.
    {
        const LineageProjectionApplyResult beginThird =
            applyLineageProjectionCommand(
                meta, 400,
                parseCommand(encodeLineageProjectionBegin(
                    strProject, rowId('c'), u64SecondTarget, u64CanonicalTag,
                    "2026-12-07T00:05:00Z")));
        check(beginThird.m_nStatus == 200 &&
                  beginThird.m_jsBody.value("building", std::uint64_t{0}) == 400,
              "completed retirement task does not block next rebuild");
    }

    const std::string strMalformedProject = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
    check(applyWrites(meta,
                      {MetaState::rawPut(MetaState::cfMeta(),
                                         selectorKey(strMalformedProject), "{bad")},
                      "seed malformed selector"),
          "seed malformed selector");
    {
        const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
        std::string strError;
        check(lineageProjectionLegacyRebuildBlocked(snapshot, strMalformedProject,
                                                    strError),
              "malformed selector fails closed as legacy fence");
    }

    meta.close();
    fs::remove_all(pathDb);
}

}  // namespace

int main() {
    const fs::path pathRoot = uniqueRoot();
    fs::remove_all(pathRoot);
    fs::create_directories(pathRoot);
    runPlannerFlow(pathRoot);
    fs::remove_all(pathRoot);
    if (g_nFailures != 0) {
        std::cerr << g_nFailures << " failure(s)\n";
        return 1;
    }
    std::cout << "all engine_lineage_projection planner real-MetaState checks passed\n";
    return 0;
}
