/**
 * @file recollection_evidence_unit.cpp
 * @brief 复采预览只读证据归一化单测。
 *
 * 夹具使用真实 JSON 字节、真实 SHA-256 和内存只读访问器构造冻结快照、恢复链、
 * 实际消费、评估案例与固定分类；不 mock `complete` 标志，也不写任何状态。
 */

#include <cstdint>
#include <functional>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "common/crypto.h"
#include "common/jsonutil.h"
#include "engine/recollection_evidence.h"

namespace {

using nlohmann::json;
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

bool hasString(const json &jsArray, const std::string &strExpected) {
    if (!jsArray.is_array()) {
        return false;
    }
    for (const json &jsValue : jsArray) {
        if (jsValue.is_string() && jsValue.get<std::string>() == strExpected) {
            return true;
        }
    }
    return false;
}

bool hasCode(const json &jsArray, const std::string &strExpected) {
    return hasString(jsArray, strExpected);
}

std::string sha(const std::string &strData) { return sp::sha256Hex(strData); }

// ---- 内存固定 artifact/快照源 ----

struct MemoryStore {
    std::map<std::string, std::string> m_mapBytes;  // refKey -> bytes
    std::map<std::string, json> m_mapMeta;          // refKey -> metadata
    std::map<std::string, json> m_mapSnapshots;     // snapshot_id -> export
    std::set<std::string> m_setFailPaths;

    static std::string key(const std::string &strPackage, std::uint64_t u64Version,
                           const std::string &strPath, const std::string &strSha) {
        return strPackage + "/" + std::to_string(u64Version) + "/" + strPath + "/" + strSha;
    }

    json publish(const std::string &strPath, const std::string &strBytes) {
        const std::string strPackage = sha("pkg/" + strPath).substr(0, 32);
        const std::string strManifest = sha("manifest/" + strPath);
        const std::string strSha = sha(strBytes);
        const std::string strKey = key(strPackage, 1, strPath, strSha);
        m_mapBytes[strKey] = strBytes;
        m_mapMeta[strKey] = {{"package_id", strPackage},
                             {"version", 1},
                             {"manifest_digest", strManifest},
                             {"path", strPath},
                             {"sha256", strSha},
                             {"role", "auxiliary"}};
        return {{"package_id", strPackage},
                {"version", 1},
                {"manifest_digest", strManifest},
                {"path", strPath},
                {"sha256", strSha}};
    }

    json publish(const std::string &strPath, const json &jsDoc) {
        return publish(strPath, sp::dumpJson(jsDoc));
    }

    EngineResult readArtifact(const json &jsRef, std::string &strBytes) {
        const std::string strPath = jsRef.value("path", std::string());
        const std::string strSha = jsRef.value("sha256", std::string());
        const std::string strPackage = jsRef.value("package_id", std::string());
        const std::uint64_t u64Version = jsRef.value("version", std::uint64_t{0});
        if (m_setFailPaths.contains(strPath)) {
            return EngineResult(404, {{"error", {{"code", "not_found"}}}});
        }
        const std::string strKey = key(strPackage, u64Version, strPath, strSha);
        const auto iter = m_mapBytes.find(strKey);
        if (iter == m_mapBytes.end()) {
            return EngineResult(404, {{"error", {{"code", "not_found"}}}});
        }
        if (sha(iter->second) != strSha) {
            return EngineResult(409, {{"error", {{"code", "digest_mismatch"}}}});
        }
        strBytes = iter->second;
        return EngineResult(200, m_mapMeta.at(strKey));
    }

    EngineResult readSnapshot(const std::string &strId) {
        const auto iter = m_mapSnapshots.find(strId);
        if (iter == m_mapSnapshots.end()) {
            return EngineResult(404, {{"error", {{"code", "not_found"}}}});
        }
        return EngineResult(200, iter->second);
    }
};

struct Fixture {
    MemoryStore m_store;
    json m_jsSnapshot;
    json m_jsSplits;
    json m_jsInput;
    json m_jsFeedback;
    json m_jsRegistered;
    json m_jsCases;
    std::string m_strSnapshotId = "snapshot-unit-1";
    std::string m_strValEpisode = "episode-val";
    std::string m_strTrainEpisode = "episode-train";
    std::string m_strTestEpisode = "episode-test";
    std::string m_strValSource;
    std::string m_strTrainSource;
    std::string m_strTestSource;
    std::string m_strValBatch = "batch-val";
    std::string m_strTrainBatch = "batch-train";
    std::string m_strTestBatch = "batch-test";
    std::string m_strTask = "pick_cup";
    std::string m_strScene = "table_01";
    json m_jsCheckpoint;
    json m_jsSnapshotRef;
    json m_jsFeedbackRef;
    json m_jsCasesRef;
    json m_jsConfigRef;
    json m_jsMembersRef;
    json m_jsClassificationRef;
    json m_jsRunRef;
    json m_jsUsageRef;
    json m_jsCaseEvidenceRef;

    static json checkpoint(const std::string &strRun, const std::string &strAttempt,
                           std::uint64_t u64Step, const std::string &strInventory) {
        return {{"kind", "native_checkpoint"},
                {"run_id", strRun},
                {"attempt_id", strAttempt},
                {"step", u64Step},
                {"checkpoint_inventory_sha256", strInventory}};
    }

    void build(const std::string &strTrainSourceOverride = "") {
        m_strValSource = sha("val-source");
        m_strTrainSource = strTrainSourceOverride.empty() ? sha("train-source")
                                                          : strTrainSourceOverride;
        m_strTestSource = sha("test-source");
        m_jsCheckpoint = checkpoint("run-final", "attempt-1", 1000, std::string(64, 'a'));

        json jsEvidenceTrain = {
            {"schema_version", 1},
            {"episode_id", m_strTrainEpisode},
            {"training_evidence",
             {{"task_id", m_strTask},
              {"scene_id", m_strScene},
              {"collection_batch_id", m_strTrainBatch},
              {"source_group_id", m_strTrainSource}}},
            {"lerobot", {{"package_id", sha("train-package").substr(0, 32)},
                         {"version", 1},
                         {"manifest_digest", sha("train-manifest")},
                         {"episode_index", 0}}},
            {"annotation",
             {{"package_id", sha("train-package").substr(0, 32)},
              {"package_version", 1},
              {"file", "evidence/train-annotation.jsonl"},
              {"digest", sha("train-annotation")}}}};
        json jsEvidenceVal = {
            {"schema_version", 1},
            {"episode_id", m_strValEpisode},
            {"training_evidence",
             {{"task_id", m_strTask},
              {"scene_id", m_strScene},
              {"collection_batch_id", m_strValBatch},
              {"source_group_id", m_strValSource}}},
            {"lerobot", {{"package_id", sha("val-package").substr(0, 32)},
                         {"version", 1},
                         {"manifest_digest", sha("val-manifest")},
                         {"episode_index", 0}}},
            {"annotation",
             {{"package_id", sha("val-package").substr(0, 32)},
              {"package_version", 1},
              {"file", "evidence/val-annotation.jsonl"},
              {"digest", sha("val-annotation")}}}};
        json jsEvidenceTest = {
            {"schema_version", 1},
            {"episode_id", m_strTestEpisode},
            {"training_evidence",
             {{"task_id", m_strTask},
              {"scene_id", m_strScene},
              {"collection_batch_id", m_strTestBatch},
              {"source_group_id", m_strTestSource}}},
            {"lerobot", {{"package_id", sha("test-package").substr(0, 32)},
                         {"version", 1},
                         {"manifest_digest", sha("test-manifest")},
                         {"episode_index", 0}}},
            {"annotation",
             {{"package_id", sha("test-package").substr(0, 32)},
              {"package_version", 1},
              {"file", "evidence/test-annotation.jsonl"},
              {"digest", sha("test-annotation")}}}};

        const std::string strTrainEvidence = sp::dumpJson(jsEvidenceTrain);
        const std::string strValEvidence = sp::dumpJson(jsEvidenceVal);
        const std::string strTestEvidence = sp::dumpJson(jsEvidenceTest);
        m_jsSplits = {{"schema_version", 1},
                      {"snapshot_id", m_strSnapshotId},
                      {"seed", 42},
                      {"split_algorithm", "batch_grouped_sha256_deficit_v1"},
                      {"grouping_policy", "collection_batch_and_source_union_v1"},
                      {"train", json::array({m_strTrainEpisode})},
                      {"val", json::array({m_strValEpisode})},
                      {"test", json::array({m_strTestEpisode})},
                      {"formal_evaluation_allowed", true}};
        const std::string strSplitsBytes = sp::dumpJson(m_jsSplits);
        m_jsSnapshot = {
            {"schema_version", 1},
            {"snapshot_id", m_strSnapshotId},
            {"episodes",
             json::array({{{"episode_id", m_strTrainEpisode},
                           {"collection_batch_id", m_strTrainBatch},
                           {"source_group_id", m_strTrainSource},
                           {"evidence_file", "evidence/train.json"},
                           {"evidence_sha256", sha(strTrainEvidence)}},
                          {{"episode_id", m_strValEpisode},
                           {"collection_batch_id", m_strValBatch},
                           {"source_group_id", m_strValSource},
                           {"evidence_file", "evidence/val.json"},
                           {"evidence_sha256", sha(strValEvidence)}},
                          {{"episode_id", m_strTestEpisode},
                           {"collection_batch_id", m_strTestBatch},
                           {"source_group_id", m_strTestSource},
                           {"evidence_file", "evidence/test.json"},
                           {"evidence_sha256", sha(strTestEvidence)}}})},
            {"splits_sha256", sha(strSplitsBytes)}};
        const std::string strSnapshotBytes = sp::dumpJson(m_jsSnapshot);
        m_jsSnapshotRef = {{"snapshot_id", m_strSnapshotId},
                           {"snapshot_sha256", sha(strSnapshotBytes)},
                           {"splits_sha256", sha(strSplitsBytes)}};
        m_store.m_mapSnapshots[m_strSnapshotId] = {
            {"snapshot_id", m_strSnapshotId},
            {"manifest_digest", sha(strSnapshotBytes)},
            {"files", {{"snapshot.json", strSnapshotBytes},
                       {"splits.json", strSplitsBytes},
                       {"evidence/train.json", strTrainEvidence},
                       {"evidence/val.json", strValEvidence},
                       {"evidence/test.json", strTestEvidence}}}};

        m_jsConfigRef = m_store.publish("config/evaluation.json",
                                        {{"schema_version", 1},
                                         {"split", "val"},
                                         {"case_aggregation", kRecollectionCaseAggregationAnyFailAllPassV1},
                                         {"matching_ratio",
                                          {{"task_id", m_strTask},
                                           {"scene_id", m_strScene},
                                           {"name", "failure_ratio"},
                                           {"numerator", 1},
                                           {"denominator", 1}}}});
        m_jsMembersRef = m_store.publish(
            "config/val-members.json",
            {{"schema_version", 1},
             {"protected_episodes",
              json::array({{{"episode_id", m_strValEpisode},
                            {"collection_batch_id", m_strValBatch},
                            {"source_group_id", m_strValSource}}})}});
        m_jsClassificationRef = m_store.publish(
            "config/classification.json",
            {{"schema_version", 1}, {"failure_codes", json::array({"alignment"})}});
        m_jsCaseEvidenceRef = m_store.publish(
            "cases/evidence-1.json",
            {{"case_id", "case-1"}, {"episode_id", m_strValEpisode}});
        m_jsCases = {
            {"schema_version", 1},
            {"evaluation_id", "eval-unit-1"},
            {"checkpoint_ref", m_jsCheckpoint},
            {"members_ref", m_jsMembersRef},
            {"evaluation_config_ref", m_jsConfigRef},
            {"cases", json::array()}};
        m_jsCases["cases"].push_back(
            {{"case_id", "case-1"},
             {"episode_id", m_strValEpisode},
             {"collection_batch_id", m_strValBatch},
             {"source_group_id", m_strValSource},
             {"task_id", m_strTask},
             {"scene_id", m_strScene},
             {"result", "fail"},
             {"failure_codes", json::array({"alignment"})},
             {"metrics", json::array({{{"name", "normalized_action_mae"}, {"value", 0.3}}})},
             {"locator", {{"kind", "window"}, {"value", "0:50"}}},
             {"evidence_refs", json::array({m_jsCaseEvidenceRef})}});
        m_jsCasesRef = m_store.publish("cases/evaluation-cases.json", m_jsCases);

        m_jsRunRef = m_store.publish(
            "run/training-run.json",
            {{"schema_version", 1},
             {"run_id", m_jsCheckpoint["run_id"]},
             {"attempt_id", m_jsCheckpoint["attempt_id"]},
             {"status", "completed"},
             {"step", m_jsCheckpoint["step"]},
             {"step_start_exclusive", 0},
             {"end_step", m_jsCheckpoint["step"]},
             {"snapshot_id", m_strSnapshotId},
             {"snapshot_sha256", m_jsSnapshotRef["snapshot_sha256"]},
             {"splits_sha256", m_jsSnapshotRef["splits_sha256"]}});
        m_jsUsageRef = m_store.publish(
            "run/data-usage.json",
            {{"schema_version", 1},
             {"checkpoint_ref", m_jsCheckpoint},
             {"run_id", m_jsCheckpoint["run_id"]},
             {"attempt_id", m_jsCheckpoint["attempt_id"]},
             {"snapshot_id", m_strSnapshotId},
             {"snapshot_sha256", m_jsSnapshotRef["snapshot_sha256"]},
             {"scope", "CHECKPOINT"},
             {"through_step", m_jsCheckpoint["step"]},
             {"checkpoint_inventory_sha256",
              m_jsCheckpoint["checkpoint_inventory_sha256"]},
             {"coverage", "complete"},
             {"items", json::array({{{"episode_id", m_strTrainEpisode},
                                     {"split", "train"},
                                     {"sampling_exposures", 3},
                                     {"input_roles",
                                      json::array({"OBSERVATION", "ACTION_TARGET"})},
                                     {"annotation_ref",
                                      {{"kind", "annotation"},
                                       {"id", sha("annotation").substr(0, 32)},
                                       {"version", 1},
                                       {"episode_index", 0}}},
                                     {"exclusions", json::array()}}})}});

        m_jsFeedback = {
            {"schema_version", 1},
            {"feedback_id", "feedback-unit-1"},
            {"revision", 1},
            {"source_kind", "offline_validation"},
            {"dataset_role", "validation"},
            {"produced_by", "unit"},
            {"producer_version", "1"},
            {"produced_at", "2026-11-25T12:00:00Z"},
            {"evaluation_id", "eval-unit-1"},
            {"model_ref", m_jsCheckpoint},
            {"model_evidence_refs", json::array()},
            {"data_ref",
             {{"snapshot_id", m_strSnapshotId},
              {"snapshot_sha256", m_jsSnapshotRef["snapshot_sha256"]},
              {"splits_sha256", m_jsSnapshotRef["splits_sha256"]},
              {"split", "val"},
              {"members_ref", m_jsMembersRef}}},
            {"evaluation_config_ref", m_jsConfigRef},
            {"context_mapping_ref", m_store.publish("config/context.json", json::object())},
            {"groups",
             json::array({{{"task_id", m_strTask},
                           {"scene_id", m_strScene},
                           {"sample_counts", {{"episodes", 1}}},
                           {"metrics", json::array()}}})},
            {"gaps", json::array()},
            {"exclusions", json::array()}};
        m_jsFeedbackRef = m_store.publish("feedback/evaluation-feedback.json", m_jsFeedback);
        m_jsRegistered = {{"artifact", m_jsFeedbackRef}, {"feedback", m_jsFeedback}};
        m_jsInput = {
            {"schema_version", 1},
            {"checkpoint_ref", m_jsCheckpoint},
            {"evaluation_id", "eval-unit-1"},
            {"evaluation_feedback_ref", m_jsFeedbackRef},
            {"evaluation_cases_ref", m_jsCasesRef},
            {"classification_ref", m_jsClassificationRef},
            {"training_segments",
             json::array({{{"checkpoint_ref", m_jsCheckpoint},
                           {"parent_checkpoint_ref", nullptr},
                           {"snapshot_ref", m_jsSnapshotRef},
                           {"training_run_ref", m_jsRunRef},
                           {"data_usage_ref", m_jsUsageRef},
                           {"window_usage_ref", nullptr},
                           {"step_start_exclusive", 0},
                           {"step_end_inclusive", m_jsCheckpoint["step"]}}})},
            {"declared_gaps", json::array()}};
    }

    EngineResult run() {
        return normalizeRecollectionEvidence(
            m_jsRegistered, m_store.publish("input/recollection-input.json", m_jsInput),
            [this](const json &jsRef, std::string &strBytes) {
                return m_store.readArtifact(jsRef, strBytes);
            },
            [this](const std::string &strId) { return m_store.readSnapshot(strId); });
    }
};

void testPositive() {
    Fixture fixture;
    fixture.build();
    EngineResult result = fixture.run();
    check(result.m_nStatus == 200, "正例返回 200");
    const json &js = result.m_jsBody;
    check(js.value("complete", false), "正例 complete=true");
    check(js["reasons"].empty(), "正例没有 reasons");
    check(js["groups"].size() == 1, "正例一个任务×场景分组");
    const json &jsGroup = js["groups"][0];
    check(jsGroup.value("task_id", "") == fixture.m_strTask, "分组任务来自权威快照");
    check(jsGroup.value("scene_id", "") == fixture.m_strScene, "分组场景来自权威快照");
    check(hasString(jsGroup["expected_sources"], fixture.m_strValSource),
          "预期来源是 val 来源");
    check(hasString(jsGroup["failed_sources"], fixture.m_strValSource),
          "失败来源按规范 source 聚合");
    check(hasString(jsGroup["failure_codes"], "alignment"), "保留失败码");
    check(jsGroup["consumed"].size() == 1, "训练消费挂到同任务×场景分组");
    check(jsGroup["consumed"][0].value("episode_id", "") == fixture.m_strTrainEpisode,
          "消费为实际 train episode");
    check(hasString(jsGroup["consumed"][0]["input_roles"], "ACTION_TARGET"),
          "保留 ACTION_TARGET 角色");
    check(jsGroup["consumed"][0].contains("annotation_ref"), "保留标注依据字段");
    const json &jsConsumedRef = jsGroup["consumed"][0]["episode_ref"];
    check(jsConsumedRef.value("package_id", "") ==
              sha("train-package").substr(0, 32),
          "消费输出包含权威派生包身份");
    check(jsConsumedRef.value("version", std::uint64_t{0}) == 1,
          "消费输出包含权威派生版本");
    check(jsConsumedRef.value("manifest_digest", "") == sha("train-manifest"),
          "消费输出包含权威派生 Manifest 摘要");
    check(jsGroup["sampling_issues"] == false, "完整消费没有 sampling issue");
    check(hasString(js["consumed_episode_ids"], fixture.m_strTrainEpisode),
          "顶层消费 episode 可回读");
    check(hasString(js["consumed_source_group_ids"], fixture.m_strTrainSource),
          "顶层消费 source 可回读");
    check(js["training"]["action_target_source_group_count"] == 1,
          "正 ACTION_TARGET 计入训练覆盖");
    check(js["evaluation"]["case_aggregation"] ==
              kRecollectionCaseAggregationAnyFailAllPassV1,
          "固定案例聚合策略回显");
    check(js["evidence_refs"].is_array() && !js["evidence_refs"].empty(),
          "evidence_refs 有已读固定引用");
    for (const json &jsRef : js["evidence_refs"]) {
        check(jsRef.value("byte_validation", "") == "passed",
              "evidence_refs 只列通过字节校验的引用");
    }
}

void testTwoSegmentResumeChainAndCanonicalStatus() {
    Fixture fixture;
    fixture.build();
    const json jsRoot = Fixture::checkpoint("run-root", "attempt-1", 500,
                                            std::string(64, 'b'));
    const json jsChild = Fixture::checkpoint("run-child", "attempt-1", 1000,
                                             std::string(64, 'c'));
    const json jsRootRun = fixture.m_store.publish(
        "run/root-run.json",
        {{"schema_version", 1},
         {"run_id", jsRoot["run_id"]},
         {"attempt_id", jsRoot["attempt_id"]},
         {"training_status", "succeeded"},
         {"step", 500},
         {"step_start_exclusive", 0},
         {"end_step", 500},
         {"snapshot_id", fixture.m_strSnapshotId},
         {"snapshot_sha256", fixture.m_jsSnapshotRef["snapshot_sha256"]},
         {"splits_sha256", fixture.m_jsSnapshotRef["splits_sha256"]},
         {"initialization", nullptr},
         {"resume_from", nullptr}});
    const json jsChildRun = fixture.m_store.publish(
        "run/child-run.json",
        {{"schema_version", 1},
         {"run_id", jsChild["run_id"]},
         {"attempt_id", jsChild["attempt_id"]},
         {"training_status", "succeeded"},
         {"status", "completed"},
         {"step", 1000},
         {"step_start_exclusive", 500},
         {"end_step", 1000},
         {"snapshot_id", fixture.m_strSnapshotId},
         {"snapshot_sha256", fixture.m_jsSnapshotRef["snapshot_sha256"]},
         {"splits_sha256", fixture.m_jsSnapshotRef["splits_sha256"]},
         {"resume_from", jsRoot}});
    const auto makeUsage = [&fixture](const json &jsCheckpoint, std::uint64_t u64End) {
        return fixture.m_store.publish(
            "run/usage-" + std::to_string(u64End) + ".json",
            {{"schema_version", 1},
             {"checkpoint_ref", jsCheckpoint},
             {"run_id", jsCheckpoint["run_id"]},
             {"attempt_id", jsCheckpoint["attempt_id"]},
             {"snapshot_id", fixture.m_strSnapshotId},
             {"snapshot_sha256", fixture.m_jsSnapshotRef["snapshot_sha256"]},
             {"scope", "CHECKPOINT"},
             {"through_step", u64End},
             {"checkpoint_inventory_sha256",
              jsCheckpoint["checkpoint_inventory_sha256"]},
             {"coverage", "complete"},
             {"items", json::array({{{"episode_id", fixture.m_strTrainEpisode},
                                     {"split", "train"},
                                     {"sampling_exposures", 2},
                                     {"input_roles", json::array({"ACTION_TARGET"})},
                                     {"exclusions", json::array()}}})}});
    };
    const json jsRootUsage = makeUsage(jsRoot, 500);
    const json jsChildUsage = makeUsage(jsChild, 1000);
    fixture.m_jsFeedback["model_ref"] = jsChild;
    fixture.m_jsFeedbackRef =
        fixture.m_store.publish("feedback/evaluation-feedback-child.json",
                                fixture.m_jsFeedback);
    fixture.m_jsRegistered = {{"artifact", fixture.m_jsFeedbackRef},
                              {"feedback", fixture.m_jsFeedback}};
    fixture.m_jsCases["checkpoint_ref"] = jsChild;
    fixture.m_jsCasesRef =
        fixture.m_store.publish("cases/evaluation-cases-child.json", fixture.m_jsCases);
    fixture.m_jsInput["checkpoint_ref"] = jsChild;
    fixture.m_jsInput["evaluation_feedback_ref"] = fixture.m_jsFeedbackRef;
    fixture.m_jsInput["evaluation_cases_ref"] = fixture.m_jsCasesRef;
    fixture.m_jsInput["training_segments"] = json::array(
        {{{"checkpoint_ref", jsRoot},
          {"parent_checkpoint_ref", nullptr},
          {"snapshot_ref", fixture.m_jsSnapshotRef},
          {"training_run_ref", jsRootRun},
          {"data_usage_ref", jsRootUsage},
          {"window_usage_ref", nullptr},
          {"step_start_exclusive", 0},
          {"step_end_inclusive", 500}},
         {{"checkpoint_ref", jsChild},
          {"parent_checkpoint_ref", jsRoot},
          {"snapshot_ref", fixture.m_jsSnapshotRef},
          {"training_run_ref", jsChildRun},
          {"data_usage_ref", jsChildUsage},
          {"window_usage_ref", nullptr},
          {"step_start_exclusive", 500},
          {"step_end_inclusive", 1000}}});
    EngineResult result = fixture.run();
    check(result.m_nStatus == 200, "两段恢复链返回 200");
    check(result.m_jsBody.value("complete", false), "两段恢复链证据完整");
    check(result.m_jsBody["reasons"].empty(), "两段恢复链没有 reasons");
    check(result.m_jsBody["training"]["segment_count"] == 2, "两段恢复链均被归一化");
}

void testMismatchedDuplicateEpisodeIdentity() {
    Fixture fixture;
    fixture.build();
    json jsUsage = {
        {"schema_version", 1},
        {"checkpoint_ref", fixture.m_jsCheckpoint},
        {"run_id", fixture.m_jsCheckpoint["run_id"]},
        {"attempt_id", fixture.m_jsCheckpoint["attempt_id"]},
        {"snapshot_id", fixture.m_strSnapshotId},
        {"snapshot_sha256", fixture.m_jsSnapshotRef["snapshot_sha256"]},
        {"scope", "CHECKPOINT"},
        {"through_step", fixture.m_jsCheckpoint["step"]},
        {"checkpoint_inventory_sha256", fixture.m_jsCheckpoint["checkpoint_inventory_sha256"]},
        {"coverage", "complete"},
        {"items", json::array({{{"episode_id", fixture.m_strTrainEpisode},
                                {"episode_ref",
                                 {{"kind", "derived_episode"},
                                  {"id", sha("val-package").substr(0, 32)},
                                  {"version", 1},
                                  {"episode_index", 0}}},
                                {"split", "train"},
                                {"sampling_exposures", 3},
                                {"input_roles", json::array({"ACTION_TARGET"})},
                                {"exclusions", json::array()}}})}};
    fixture.m_jsInput["training_segments"][0]["data_usage_ref"] =
        fixture.m_store.publish("run/data-usage-identity-conflict.json", jsUsage);
    EngineResult result = fixture.run();
    check(result.m_nStatus == 200, "重复身份冲突仍返回 200");
    check(!result.m_jsBody.value("complete", true), "重复身份冲突 complete=false");
    check(hasCode(result.m_jsBody["reasons"], "training_usage_episode_identity_mismatch"),
          "同名 episode 与 episode_ref 冲突有稳定原因");
    check(result.m_jsBody["consumed_episode_ids"].empty(),
          "重复身份冲突不得声称 used");
}

void testDuplicateUsageRowsAreAmbiguous() {
    Fixture fixture;
    fixture.build();
    const json jsItem = {{"episode_id", fixture.m_strTrainEpisode},
                         {"split", "train"},
                         {"sampling_exposures", 1},
                         {"input_roles", json::array({"ACTION_TARGET"})},
                         {"exclusions", json::array()}};
    json jsUsage = {
        {"schema_version", 1},
        {"checkpoint_ref", fixture.m_jsCheckpoint},
        {"run_id", fixture.m_jsCheckpoint["run_id"]},
        {"attempt_id", fixture.m_jsCheckpoint["attempt_id"]},
        {"snapshot_id", fixture.m_strSnapshotId},
        {"snapshot_sha256", fixture.m_jsSnapshotRef["snapshot_sha256"]},
        {"scope", "CHECKPOINT"},
        {"through_step", fixture.m_jsCheckpoint["step"]},
        {"checkpoint_inventory_sha256", fixture.m_jsCheckpoint["checkpoint_inventory_sha256"]},
        {"coverage", "complete"},
        {"items", json::array({jsItem, jsItem})}};
    fixture.m_jsInput["training_segments"][0]["data_usage_ref"] =
        fixture.m_store.publish("run/data-usage-duplicate.json", jsUsage);
    EngineResult result = fixture.run();
    check(result.m_nStatus == 200, "同段重复消费行仍返回 200");
    check(!result.m_jsBody.value("complete", true), "同段重复消费行 complete=false");
    check(hasCode(result.m_jsBody["reasons"], "training_usage_duplicate_episode"),
          "同段重复消费行有稳定原因");
    check(result.m_jsBody["consumed_episode_ids"].empty(),
          "重复行不得合并后声称 used");
}

void testAnnotationTargetRequiresFrozenMatch() {
    Fixture fixture;
    fixture.build();
    const json jsMismatchRef = {
        {"kind", "annotation"},
        {"id", sha("train-package").substr(0, 32)},
        {"version", 1},
        {"episode_index", 0},
        {"digest", sha("not-the-frozen-annotation")}};
    json jsUsage = {
        {"schema_version", 1},
        {"checkpoint_ref", fixture.m_jsCheckpoint},
        {"run_id", fixture.m_jsCheckpoint["run_id"]},
        {"attempt_id", fixture.m_jsCheckpoint["attempt_id"]},
        {"snapshot_id", fixture.m_strSnapshotId},
        {"snapshot_sha256", fixture.m_jsSnapshotRef["snapshot_sha256"]},
        {"scope", "CHECKPOINT"},
        {"through_step", fixture.m_jsCheckpoint["step"]},
        {"checkpoint_inventory_sha256", fixture.m_jsCheckpoint["checkpoint_inventory_sha256"]},
        {"coverage", "complete"},
        {"items", json::array({{{"episode_id", fixture.m_strTrainEpisode},
                                {"split", "train"},
                                {"sampling_exposures", 2},
                                {"input_roles", json::array({"ACTION_TARGET",
                                                             "ANNOTATION_TARGET"})},
                                {"annotation_ref", jsMismatchRef},
                                {"exclusions", json::array()}}})}};
    fixture.m_jsInput["training_segments"][0]["data_usage_ref"] =
        fixture.m_store.publish("run/data-usage-annotation-mismatch.json", jsUsage);
    EngineResult result = fixture.run();
    check(result.m_nStatus == 200, "标注目标冲突仍返回 200");
    check(!result.m_jsBody.value("complete", true), "标注目标冲突 complete=false");
    check(hasCode(result.m_jsBody["reasons"], "annotation_target_unverified"),
          "未命中冻结标注时标记 unverified");
    const json &jsConsumed = result.m_jsBody["groups"][0]["consumed"][0];
    check(!hasString(jsConsumed["input_roles"], "ANNOTATION_TARGET"),
          "未核验的 ANNOTATION_TARGET 不得作为已核验角色输出");
    check(hasString(jsConsumed["declared_input_roles"], "ANNOTATION_TARGET"),
          "保留生产者声明的角色用于审计");
    check(jsConsumed["annotation_ref"].is_null(),
          "未核验标注引用不作为权威引用输出");
}

void testAnnotationTargetVerifiedWithFrozenMatch() {
    Fixture fixture;
    fixture.build();
    const json jsMatchRef = {
        {"kind", "annotation"},
        {"id", sha("train-package").substr(0, 32)},
        {"version", 1},
        {"episode_index", 0},
        {"digest", sha("train-annotation")}};
    json jsUsage = {
        {"schema_version", 1},
        {"checkpoint_ref", fixture.m_jsCheckpoint},
        {"run_id", fixture.m_jsCheckpoint["run_id"]},
        {"attempt_id", fixture.m_jsCheckpoint["attempt_id"]},
        {"snapshot_id", fixture.m_strSnapshotId},
        {"snapshot_sha256", fixture.m_jsSnapshotRef["snapshot_sha256"]},
        {"scope", "CHECKPOINT"},
        {"through_step", fixture.m_jsCheckpoint["step"]},
        {"checkpoint_inventory_sha256", fixture.m_jsCheckpoint["checkpoint_inventory_sha256"]},
        {"coverage", "complete"},
        {"items", json::array({{{"episode_id", fixture.m_strTrainEpisode},
                                {"split", "train"},
                                {"sampling_exposures", 2},
                                {"input_roles", json::array({"ACTION_TARGET",
                                                             "ANNOTATION_TARGET"})},
                                {"annotation_ref", jsMatchRef},
                                {"exclusions", json::array()}}})}};
    fixture.m_jsInput["training_segments"][0]["data_usage_ref"] =
        fixture.m_store.publish("run/data-usage-annotation-match.json", jsUsage);
    EngineResult result = fixture.run();
    check(result.m_nStatus == 200, "标注目标命中仍返回 200");
    check(result.m_jsBody.value("complete", false), "标注目标命中证据完整");
    const json &jsConsumed = result.m_jsBody["groups"][0]["consumed"][0];
    check(hasString(jsConsumed["input_roles"], "ANNOTATION_TARGET"),
          "命中冻结标注时保留 ANNOTATION_TARGET");
    check(jsConsumed["annotation_ref"].value("digest", "") ==
              sha("train-annotation"),
          "输出权威冻结标注摘要");
    check(jsConsumed["annotation_basis"].value("status", "") == "verified",
          "标注依据标记 verified");
}

void testTopArtifactUnavailable() {
    Fixture fixture;
    fixture.build();
    json jsRef = fixture.m_store.publish("input/missing.json", std::string("{}"));
    fixture.m_store.m_setFailPaths.insert("input/missing.json");
    EngineResult result = normalizeRecollectionEvidence(
        fixture.m_jsRegistered, jsRef,
        [&fixture](const json &jsInputRef, std::string &strBytes) {
            return fixture.m_store.readArtifact(jsInputRef, strBytes);
        },
        [&fixture](const std::string &strId) {
            return fixture.m_store.readSnapshot(strId);
        });
    check(result.m_nStatus == 404, "顶层输入不可读返回安全 404");
    check(result.m_jsBody["error"]["code"] == "not_found", "404 不泄露具体原因");
}

void testMissingSegmentsIsDiagnostic() {
    Fixture fixture;
    fixture.build();
    fixture.m_jsInput["training_segments"] = json::array();
    EngineResult result = fixture.run();
    check(result.m_nStatus == 200, "缺少训练段仍返回 200");
    check(!result.m_jsBody.value("complete", true), "缺少训练段 complete=false");
    check(hasCode(result.m_jsBody["reasons"], "training_segments_missing"),
          "缺少训练段有稳定原因");
}

void testUnknownRoleDisablesComplete() {
    Fixture fixture;
    fixture.build();
    // 重建 usage：加入未知角色。
    json jsUsage = {
        {"schema_version", 1},
        {"checkpoint_ref", fixture.m_jsCheckpoint},
        {"run_id", fixture.m_jsCheckpoint["run_id"]},
        {"attempt_id", fixture.m_jsCheckpoint["attempt_id"]},
        {"snapshot_id", fixture.m_strSnapshotId},
        {"snapshot_sha256", fixture.m_jsSnapshotRef["snapshot_sha256"]},
        {"scope", "CHECKPOINT"},
        {"through_step", fixture.m_jsCheckpoint["step"]},
        {"checkpoint_inventory_sha256", fixture.m_jsCheckpoint["checkpoint_inventory_sha256"]},
        {"coverage", "complete"},
        {"items", json::array({{{"episode_id", fixture.m_strTrainEpisode},
                                {"split", "train"},
                                {"sampling_exposures", 3},
                                {"input_roles", json::array({"OBSERVATION", "MYSTERY_ROLE"})},
                                {"exclusions", json::array()}}})}};
    fixture.m_jsInput["training_segments"][0]["data_usage_ref"] =
        fixture.m_store.publish("run/data-usage-unknown.json", jsUsage);
    EngineResult result = fixture.run();
    check(result.m_nStatus == 200, "未知角色仍返回 200");
    check(!result.m_jsBody.value("complete", true), "未知角色 complete=false");
    check(hasCode(result.m_jsBody["reasons"], "training_usage_role_unknown"),
          "未知角色有稳定原因");
}

void testZeroExposureRowIsReportedByGroup() {
    Fixture fixture;
    fixture.build();
    json jsUsage = {
        {"schema_version", 1},
        {"checkpoint_ref", fixture.m_jsCheckpoint},
        {"run_id", fixture.m_jsCheckpoint["run_id"]},
        {"attempt_id", fixture.m_jsCheckpoint["attempt_id"]},
        {"snapshot_id", fixture.m_strSnapshotId},
        {"snapshot_sha256", fixture.m_jsSnapshotRef["snapshot_sha256"]},
        {"scope", "CHECKPOINT"},
        {"through_step", fixture.m_jsCheckpoint["step"]},
        {"checkpoint_inventory_sha256", fixture.m_jsCheckpoint["checkpoint_inventory_sha256"]},
        {"coverage", "complete"},
        {"items", json::array({{{"episode_id", fixture.m_strTrainEpisode},
                                {"split", "train"},
                                {"sampling_exposures", 0},
                                {"input_roles", json::array({"OBSERVATION"})},
                                {"exclusions", json::array({{{"reason", "filtered"}}})}}})}};
    fixture.m_jsInput["training_segments"][0]["data_usage_ref"] =
        fixture.m_store.publish("run/data-usage-zero.json", jsUsage);
    EngineResult result = fixture.run();
    check(result.m_nStatus == 200, "零暴露仍返回 200");
    check(result.m_jsBody["groups"].size() == 1, "零暴露不丢失任务×场景分组");
    const json &jsGroup = result.m_jsBody["groups"][0];
    check(jsGroup.value("sampling_issues", false), "零暴露行标记 sampling_issues");
    check(jsGroup["sampling_items"].size() == 1, "零暴露行按权威分组输出");
    check(jsGroup["sampling_items"][0].value("episode_id", "") ==
              fixture.m_strTrainEpisode,
          "零暴露行 episode 可定位");
    check(jsGroup["consumed"].empty(), "零暴露不冒充已消费");
}

void testProtectedBatchLeak() {
    Fixture fixture;
    // 训练集与验证集同批：冻结快照的 batch 隔离被破坏。
    fixture.m_strTrainBatch = "batch-val";
    fixture.build();
    EngineResult result = fixture.run();
    check(result.m_nStatus == 200, "泄漏仍返回 200 诊断");
    check(!result.m_jsBody.value("complete", true), "protected batch 泄漏 complete=false");
    check(hasCode(result.m_jsBody["reasons"], "protected_batch_leak"),
          "protected batch 泄漏有稳定原因");
}

void testCaseTaskSceneMismatch() {
    Fixture fixture;
    fixture.build();
    fixture.m_jsCases["cases"][0]["scene_id"] = "wrong_scene";
    fixture.m_jsCasesRef = fixture.m_store.publish("cases/evaluation-cases-wrong.json",
                                                  fixture.m_jsCases);
    fixture.m_jsInput["evaluation_cases_ref"] = fixture.m_jsCasesRef;
    EngineResult result = fixture.run();
    check(result.m_nStatus == 200, "任务场景冲突仍返回 200");
    check(!result.m_jsBody.value("complete", true), "任务场景冲突 complete=false");
    check(hasCode(result.m_jsBody["reasons"], "evaluation_case_task_scene_mismatch"),
          "自填任务场景不得覆盖权威冻结证据");
    check(result.m_jsBody["groups"][0].value("scene_id", "") == fixture.m_strScene,
          "冲突时输出仍使用权威场景");
}

void testUnreadableCaseEvidenceIsNotClaimedValidated() {
    Fixture fixture;
    fixture.build();
    fixture.m_store.m_setFailPaths.insert("cases/evidence-1.json");
    EngineResult result = fixture.run();
    check(result.m_nStatus == 200, "案例证据不可读仍返回 200");
    check(!result.m_jsBody.value("complete", true), "案例证据不可读 complete=false");
    check(hasCode(result.m_jsBody["reasons"], "evaluation_case_evidence_unavailable"),
          "案例证据不可读有稳定原因");
    for (const json &jsRef : result.m_jsBody["evidence_refs"]) {
        check(!(jsRef.value("path", "") == "cases/evidence-1.json" &&
                jsRef.value("byte_validation", "") == "passed"),
              "不可读证据不得标记 byte_validation=passed");
    }
}

void testIdentityMismatchDoesNotClaimUsed() {
    Fixture fixture;
    fixture.build();
    json jsUsageDoc = {
        {"schema_version", 1},
        {"checkpoint_ref", fixture.m_jsCheckpoint},
        {"run_id", fixture.m_jsCheckpoint["run_id"]},
        {"attempt_id", fixture.m_jsCheckpoint["attempt_id"]},
        {"snapshot_id", fixture.m_strSnapshotId},
        {"snapshot_sha256", fixture.m_jsSnapshotRef["snapshot_sha256"]},
        {"scope", "CHECKPOINT"},
        {"through_step", fixture.m_jsCheckpoint["step"]},
        {"checkpoint_inventory_sha256", fixture.m_jsCheckpoint["checkpoint_inventory_sha256"]},
        {"coverage", "complete"},
        {"items", json::array({{{"episode_id", fixture.m_strTrainEpisode},
                                {"split", "train"},
                                {"source_group_id", fixture.m_strValSource},
                                {"sampling_exposures", 3},
                                {"input_roles", json::array({"ACTION_TARGET"})},
                                {"exclusions", json::array()}}})}};
    fixture.m_jsInput["training_segments"][0]["data_usage_ref"] =
        fixture.m_store.publish("run/data-usage-mismatch.json", jsUsageDoc);
    EngineResult result = fixture.run();
    check(result.m_nStatus == 200, "身份冲突仍返回 200");
    check(!result.m_jsBody.value("complete", true), "身份冲突 complete=false");
    check(hasCode(result.m_jsBody["reasons"], "consumed_identity_mismatch"),
          "身份冲突有稳定原因");
    check(result.m_jsBody["consumed_episode_ids"].empty(),
          "身份冲突不得声称 used/consumed");
}

void testMalformedInputRejected() {
    Fixture fixture;
    fixture.build();
    json jsBad = fixture.m_jsInput;
    jsBad["schema_version"] = 2;
    EngineResult result = normalizeRecollectionEvidence(
        fixture.m_jsRegistered, fixture.m_store.publish("input/bad.json", jsBad),
        [&fixture](const json &jsRef, std::string &strBytes) {
            return fixture.m_store.readArtifact(jsRef, strBytes);
        },
        [&fixture](const std::string &strId) {
            return fixture.m_store.readSnapshot(strId);
        });
    check(result.m_nStatus == 422, "未知 schema 拒绝");
    check(result.m_jsBody["error"]["code"] == "unsupported_recollection_schema",
          "未知 schema 错误码稳定");
}

}  // namespace

int main() {
    testPositive();
    testTwoSegmentResumeChainAndCanonicalStatus();
    testMismatchedDuplicateEpisodeIdentity();
    testDuplicateUsageRowsAreAmbiguous();
    testAnnotationTargetRequiresFrozenMatch();
    testAnnotationTargetVerifiedWithFrozenMatch();
    testTopArtifactUnavailable();
    testMissingSegmentsIsDiagnostic();
    testUnknownRoleDisablesComplete();
    testZeroExposureRowIsReportedByGroup();
    testProtectedBatchLeak();
    testCaseTaskSceneMismatch();
    testUnreadableCaseEvidenceIsNotClaimedValidated();
    testIdentityMismatchDoesNotClaimUsed();
    testMalformedInputRejected();

    std::cout << "复采证据归一化：" << g_nChecks << " 项检查，失败 " << g_nFailures
              << " 项\n";
    return g_nFailures == 0 ? 0 : 1;
}
