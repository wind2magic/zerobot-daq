/**
 * @file recollection_settlement_unit.cpp
 * @brief Regression tests for recollection order settlement and >4096 task scan pagination.
 */

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <unistd.h>

#include "common/config.h"
#include "common/crypto.h"
#include "common/jsonutil.h"
#include "engine/collection_plan_source.h"
#include "engine/keycodec.h"
#include "engine/metastate.h"
#include "engine/recollection_commitment.h"

namespace {

using namespace sp;
using namespace sp::engine;

int g_nChecks = 0;
int g_nFailures = 0;

void check(bool bOk, const std::string &strWhat) {
    ++g_nChecks;
    if (!bOk) {
        ++g_nFailures;
        std::cerr << "FAIL: " << strWhat << "\n";
    }
}

std::filesystem::path makeRoot(const std::string &strName) {
    const char *szEnv = std::getenv("SP_ENGINE_UNIT_ROOT");
    std::filesystem::path base =
        (szEnv != nullptr && *szEnv != '\0')
            ? std::filesystem::path(szEnv)
            : std::filesystem::path("/tmp/opencode") /
                  ("sp-recollection-settlement-" +
                   std::to_string(static_cast<long long>(::getpid())));
    return base / strName;
}

std::string hexTaskId(std::size_t nIndex) {
    std::ostringstream oss;
    oss << std::hex << std::nouppercase << std::setw(32) << std::setfill('0') << nIndex;
    return oss.str();
}

std::string stateKey(const std::string &strProject, const std::string &strTaskId) {
    return "collection-task/state/" + encodeSegment(strProject) + "/" +
           encodeSegment(strTaskId);
}

std::string orderKey(const std::string &strProject, const std::string &strTaskId,
                     const std::string &strOrderId) {
    return "collection-task/order/" + encodeSegment(strProject) + "/" +
           encodeSegment(strTaskId) + "/" + encodeSegment(strOrderId);
}

std::string cancelStateKey(const std::string &strProject, const std::string &strTaskId,
                           const std::string &strOrderId) {
    return "collection-task/cancel-state/" + encodeSegment(strProject) + "/" +
           encodeSegment(strTaskId) + "/" + encodeSegment(strOrderId);
}

std::string cancelConfirmKey(const std::string &strProject, const std::string &strTaskId,
                             const std::string &strOrderId,
                             const std::string &strRequestId) {
    return "collection-task/cancel-confirm/" + encodeSegment(strProject) + "/" +
           encodeSegment(strTaskId) + "/" + encodeSegment(strOrderId) + "/" +
           encodeSegment(strRequestId);
}

void testScanPast4096UnrelatedTasks() {
    const std::filesystem::path pathRoot = makeRoot("scan-over-4096");
    std::filesystem::remove_all(pathRoot);
    {
        Config cfg;
        cfg.m_pathRoot = pathRoot;
        MetaState meta(cfg, "node-1");
        meta.open();

        const std::string strProject = "proj-4096";
        const std::string strPlanId = std::string(32, 'a');
        const std::string strPlanSha(64, 'a');
        const std::string strProposalSha(64, 'b');
        const Json jsPlanRef = {
            {"plan_id", strPlanId}, {"revision", 1}, {"sha256", strPlanSha}};

        // Seed 4150 unrelated non-recollection tasks sorting BEFORE the settled task.
        std::vector<MetaState::RawWrite> vWrites;
        vWrites.reserve(512);
        for (std::size_t nIndex = 0; nIndex < 4150; ++nIndex) {
            const std::string strTaskId = hexTaskId(nIndex);
            const Json jsState = {{"schema_version", 1},
                                  {"project_id", strProject},
                                  {"collection_task_id", strTaskId},
                                  {"task_id", "pick_cup"},
                                  {"scene_id", "table_01"},
                                  {"status", "completed"},
                                  {"state_version", 1}};
            vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(),
                                                stateKey(strProject, strTaskId),
                                                dumpJson(jsState)));
            if (vWrites.size() >= 512) {
                check(meta.applyBatch(vWrites), "seed batch of unrelated tasks");
                vWrites.clear();
            }
        }
        if (!vWrites.empty()) {
            check(meta.applyBatch(vWrites), "seed final unrelated tasks");
            vWrites.clear();
        }

        // Seed a valid settled cancelled recollection task sorting AFTER all 4150 tasks.
        const std::string strRecollectTask = std::string(32, 'f');
        const Json jsTargetState = {
            {"schema_version", 1},
            {"project_id", strProject},
            {"collection_task_id", strRecollectTask},
            {"task_id", "pick_cup"},
            {"scene_id", "table_01"},
            {"status", "cancelled"},
            {"state_version", 2},
            {"recollection_allocation",
             {{"schema_version", 1},
              {"kind", "recollection_allocation"},
              {"project_id", strProject},
              {"plan_ref", jsPlanRef},
              {"proposal_digest", strProposalSha},
              {"task_id", "pick_cup"},
              {"scene_id", "table_01"},
              {"target_count", 1}}},
            {"recollection_settlement",
             {{"schema_version", 1},
              {"kind", "recollection_settlement"},
              {"project_id", strProject},
              {"collection_task_id", strRecollectTask},
              {"plan_ref", jsPlanRef},
              {"proposal_digest", strProposalSha},
              {"mode", "cancel"},
              {"target_count", 1},
              {"qualified_count", 0},
              {"released_count", 1},
              {"settled_at", "2026-12-13T00:00:00Z"},
              {"settled_by", "user-1"}}}};
        check(meta.putGeneric(MetaState::cfMeta(),
                              stateKey(strProject, strRecollectTask),
                              dumpJson(jsTargetState)),
              "seed settled recollection task past 4096");

        bool bUnsettled = true;
        check(readUnsettledRecollectionTasks(meta, strProject, jsPlanRef, bUnsettled),
              "readUnsettledRecollectionTasks scans past 4096 unrelated tasks");
        check(!bUnsettled, "settled task beyond 4096 is reported settled");

        Json jsSummary;
        check(readRecollectionTaskSummary(meta, strProject, jsPlanRef, jsSummary),
              "readRecollectionTaskSummary scans past 4096 unrelated tasks");
        check(jsSummary.value("task_count", std::uint64_t{0}) == 1,
              "summary counts matching recollection task beyond 4096");
        check(jsSummary.value("settled_task_count", std::uint64_t{0}) == 1,
              "summary counts settled task beyond 4096");
        check(jsSummary.value("unsettled_task_count", std::uint64_t{99}) == 0,
              "summary counts 0 unsettled tasks beyond 4096");
        meta.close();
    }
    std::filesystem::remove_all(pathRoot);
}

void testOpenCollectionScopesRequiresOrderSettlement() {
    const std::filesystem::path pathRoot = makeRoot("scope-order-settlement");
    std::filesystem::remove_all(pathRoot);
    {
        Config cfg;
        cfg.m_pathRoot = pathRoot;
        MetaState meta(cfg, "node-1");
        meta.open();

        const std::string strProject = "proj-scope";
        const std::string strTaskId = std::string(32, '1');
        const std::string strOrderId = std::string(32, '2');
        const std::string strRequestId = "req-confirm-1";
        const std::string strRecordId = "evt-cancel-1";

        check(meta.putGeneric(
                  MetaState::cfMeta(), stateKey(strProject, strTaskId),
                  dumpJson({{"schema_version", 1},
                            {"project_id", strProject},
                            {"collection_task_id", strTaskId},
                            {"task_id", "place_block"},
                            {"scene_id", "desk_02"},
                            {"status", "completed"},
                            {"state_version", 2}})),
              "seed completed task state");
        check(meta.putGeneric(
                  MetaState::cfMeta(), orderKey(strProject, strTaskId, strOrderId),
                  dumpJson({{"execution_order_id", strOrderId},
                            {"status", "open"},
                            {"disposition", "cancel_unconfirmed"}})),
              "seed unconfirmed open order on completed task");

        std::set<std::pair<std::string, std::string>> setLegacyScopes;
        check(readOpenCollectionScopes(meta, strProject, setLegacyScopes, nullptr, false),
              "readOpenCollectionScopes(legacy=false strictness) succeeds");
        check(!setLegacyScopes.contains({"place_block", "desk_02"}),
              "legacy<=cv48 mode skips completed task even with unconfirmed order");

        std::set<std::pair<std::string, std::string>> setScopes;
        check(readOpenCollectionScopes(meta, strProject, setScopes),
              "readOpenCollectionScopes succeeds with unconfirmed completed task");
        check(setScopes.contains({"place_block", "desk_02"}),
              "completed task with unconfirmed order keeps scope locked");

        // Confirm cancellation with persisted state + receipt -> scope releases cleanly.
        check(meta.putGeneric(
                  MetaState::cfMeta(),
                  cancelStateKey(strProject, strTaskId, strOrderId),
                  dumpJson({{"schema_version", 2},
                            {"kind", "cancel_state"},
                            {"project_id", strProject},
                            {"collection_task_id", strTaskId},
                            {"execution_order_id", strOrderId},
                            {"status", "confirmed"},
                            {"request_id", strRequestId},
                            {"cancel_record_id", strRecordId}})),
              "seed cancel state");
        check(meta.putGeneric(
                  MetaState::cfMeta(),
                  cancelConfirmKey(strProject, strTaskId, strOrderId, strRequestId),
                  dumpJson({{"schema_version", 2},
                            {"kind", "cancel_confirmation"},
                            {"project_id", strProject},
                            {"collection_task_id", strTaskId},
                            {"execution_order_id", strOrderId},
                            {"request_id", strRequestId},
                            {"cancel_record_id", strRecordId}})),
              "seed cancel confirmation");
        check(meta.putGeneric(
                  MetaState::cfMeta(), orderKey(strProject, strTaskId, strOrderId),
                  dumpJson({{"execution_order_id", strOrderId},
                            {"status", "cancelled"},
                            {"disposition", "cancel_confirmed"},
                            {"cancel_request_id", strRequestId},
                            {"cancel_record_id", strRecordId}})),
              "seed confirmed cancelled order");

        setScopes.clear();
        check(readOpenCollectionScopes(meta, strProject, setScopes),
              "readOpenCollectionScopes succeeds after confirmation");
        check(!setScopes.contains({"place_block", "desk_02"}),
              "scope released once all orders have confirmed settlement");
        meta.close();
    }
    std::filesystem::remove_all(pathRoot);
}

}  // namespace

int main() {
    testScanPast4096UnrelatedTasks();
    testOpenCollectionScopesRequiresOrderSettlement();
    if (g_nFailures != 0) {
        std::cerr << g_nFailures << "/" << g_nChecks << " checks failed\n";
        return 1;
    }
    std::cout << "recollection_settlement_unit: " << g_nChecks << " checks passed\n";
    return 0;
}
