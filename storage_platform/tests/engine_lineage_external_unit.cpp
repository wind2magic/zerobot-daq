/**
 * @file engine_lineage_external_unit.cpp
 * @brief 外部记录解析器单测：类型投影、字段校验、缺口与确定性。
 *
 * 约束：
 *   - 只用合成 payload 与索引记录；不读仓库文件、不依赖测试夹具、不访问时钟。
 *   - 断言只检查解析结果本体（主体、关系、缺口、回填字段），不推算摘要。
 */

#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

#include "engine/lineage.h"
#include "engine/lineage_external.h"

namespace {

using sp::Json;
using sp::engine::lineage::ParseContext;
using sp::engine::lineage::ParsedRecord;

int g_nChecks = 0;
int g_nFailures = 0;

void check(bool bCondition, const std::string &strMessage) {
    ++g_nChecks;
    if (!bCondition) {
        ++g_nFailures;
        std::cout << "FAIL: " << strMessage << "\n";
    }
}

std::string sha(char cChar) { return std::string(64, cChar); }

constexpr char kOccurredAt[] = "2026-11-10T00:00:00Z";

// ---------------------------------------------------------------------------
// 合成输入
// ---------------------------------------------------------------------------

Json producerJson() {
    return Json{{"component", "training-fixture/export"}, {"version", "synthetic-001"}};
}

Json indexRecord(const std::string &strType, const std::string &strRecordId) {
    return Json{{"record_type", strType},
                {"payload_schema_version", 1},
                {"record_id", strRecordId},
                {"producer", producerJson()},
                {"occurred_at", kOccurredAt},
                {"event_seq", nullptr},
                {"source",
                 Json{{"path", "record.json"},
                      {"sha256", sha('f')},
                      {"locator", Json{{"kind", "json_pointer"}, {"value", ""}}}}},
                {"correction", nullptr}};
}

Json eventIndex(const std::string &strType, const std::string &strRecordId, int64_t nSeq,
                const std::string &strTime) {
    Json jsIndex = indexRecord(strType, strRecordId);
    jsIndex["occurred_at"] = strTime;
    jsIndex["event_seq"] = nSeq;
    return jsIndex;
}

Json derivedRef(const std::string &strId, int64_t nVersion, int64_t nIndex) {
    return Json{{"kind", "derived_episode"},
                {"id", strId},
                {"version", nVersion},
                {"episode_index", nIndex}};
}

Json checkpointRefJson(int64_t nStep) {
    return Json{{"kind", "checkpoint"},
                {"run_id", "run-fixture-001"},
                {"attempt_id", "attempt-001"},
                {"step", nStep},
                {"digest", sha('4')}};
}

Json evaluationRefJson(const std::string &strId) {
    return Json{{"kind", "evaluation"}, {"id", strId}};
}

Json usageItem(const Json &jsRef, const std::string &strSplit,
               const std::vector<std::string> &vRoles, int64_t nExposures) {
    return Json{{"episode_ref", jsRef},
                {"split", strSplit},
                {"input_roles", vRoles},
                {"sampling_exposures", nExposures},
                {"exclusions", Json::array()}};
}

struct Outcome {
    bool m_bOk = false;
    std::string m_strErrorCode;
    std::string m_strErrorMessage;
    ParsedRecord m_record;
};

Outcome parse(const std::string &strType, const Json &jsPayload, const Json &jsIndex,
              const ParseContext &ctx = ParseContext{}) {
    Outcome outcome;
    outcome.m_bOk = sp::engine::lineage::parseExternalRecord(
        strType, jsPayload, jsIndex, ctx, outcome.m_record, outcome.m_strErrorCode,
        outcome.m_strErrorMessage);
    return outcome;
}

// ---------------------------------------------------------------------------
// 断言辅助
// ---------------------------------------------------------------------------

const Json &linksOf(const Outcome &outcome) { return outcome.m_record.m_vLinks; }
const Json &gapsOf(const Outcome &outcome) { return outcome.m_record.m_vGaps; }

const Json *findLink(const Json &jsLinks, const std::string &strType) {
    for (const Json &jsLink : jsLinks) {
        if (jsLink.value("type", std::string()) == strType) {
            return &jsLink;
        }
    }
    return nullptr;
}

bool hasLink(const Outcome &outcome, const std::string &strType) {
    return findLink(linksOf(outcome), strType) != nullptr;
}

bool hasLinkFrom(const Outcome &outcome, const std::string &strType,
                 const std::string &strFromKind) {
    for (const Json &jsLink : linksOf(outcome)) {
        if (jsLink.value("type", std::string()) == strType &&
            jsLink.at("from").value("kind", std::string()) == strFromKind) {
            return true;
        }
    }
    return false;
}

int countLinks(const Outcome &outcome) { return static_cast<int>(linksOf(outcome).size()); }

int countGaps(const Outcome &outcome) { return static_cast<int>(gapsOf(outcome).size()); }

const Json *findGap(const Json &jsGaps, const std::string &strField) {
    for (const Json &jsGap : jsGaps) {
        if (jsGap.value("field", std::string()) == strField) {
            return &jsGap;
        }
    }
    return nullptr;
}

bool hasGap(const Outcome &outcome, const std::string &strField) {
    return findGap(gapsOf(outcome), strField) != nullptr;
}

std::vector<std::string> rolesOf(const Json &jsLink) {
    std::vector<std::string> vRoles;
    for (const Json &jsRole : jsLink.at("input_roles")) {
        vRoles.push_back(jsRole.get<std::string>());
    }
    return vRoles;
}

bool subjectIs(const Outcome &outcome, const std::string &strKind, const std::string &strId) {
    const Json &jsSubject = outcome.m_record.m_jsSubject;
    return jsSubject.is_object() && jsSubject.value("kind", std::string()) == strKind &&
           jsSubject.value("id", std::string()) == strId;
}

bool endpointIs(const Json &jsLink, const char *szSide, const std::string &strKind,
                const std::string &strId) {
    const auto iter = jsLink.find(szSide);
    if (iter == jsLink.end() || !iter->is_object()) {
        return false;
    }
    return iter->value("kind", std::string()) == strKind &&
           iter->value("id", std::string()) == strId;
}

bool linkShape(const Outcome &outcome, const std::string &strType, const std::string &strScope,
               const std::string &strFromKind, const std::string &strFromId,
               const std::string &strToKind, const std::string &strToId) {
    const Json *pLink = findLink(linksOf(outcome), strType);
    if (pLink == nullptr) {
        return false;
    }
    return (*pLink).value("scope", std::string()) == strScope &&
           endpointIs(*pLink, "from", strFromKind, strFromId) &&
           endpointIs(*pLink, "to", strToKind, strToId);
}

bool registryClean(const Outcome &outcome) {
    std::string strError;
    if (!outcome.m_record.m_jsSubject.is_null() &&
        !sp::engine::lineage::validateEntityRef(outcome.m_record.m_jsSubject, strError)) {
        return false;
    }
    for (const Json &jsLink : linksOf(outcome)) {
        if (!sp::engine::lineage::validateRelationAssertion(jsLink, strError)) {
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// 合法 payload
// ---------------------------------------------------------------------------

Json episodeSummaryVerified() {
    return Json{{"schema_version", 1},
                {"episode_id", "robot-fixture/online/attempt-001"},
                {"robot_id", "robot-fixture"},
                {"recording_status", "summary_only"},
                {"deployment_ref",
                 Json{{"identity_status", "verified"},
                      {"identity_source", "bound_runtime_session"},
                      {"release_id", "release-fixture-001"},
                      {"release_sha256", sha('6')},
                      {"deployment_id", "deployment-fixture-001"},
                      {"service_run_id", "service-fixture-001"},
                      {"runtime_id", "runtime-fixture-001"},
                      {"runtime_manifest_sha256", sha('b')},
                      {"bound_at", kOccurredAt}}}};
}

Json trainingRunPayload() {
    return Json{{"schema_version", 1},
                {"run_id", "run-fixture-001"},
                {"attempt_id", "attempt-001"},
                {"snapshot_id", "snapshot-fixture-001"},
                {"snapshot_sha256", sha('9')},
                {"frozen_config_sha256", sha('8')},
                {"training_status", "succeeded"},
                {"initialization", nullptr},
                {"resume_from", nullptr},
                {"gaps",
                 Json::array({Json{{"field", "actual_usage"}, {"reason", "NOT_RECORDED"}},
                              Json{{"field", "evaluation"}, {"reason", "NOT_RETURNED"}}})}};
}

Json checkpointPayload() {
    return Json{{"schema_version", 1},
                {"run_id", "run-fixture-001"},
                {"attempt_id", "attempt-001"},
                {"step", 1000},
                {"inventory_file", "checkpoint-files.json"},
                {"inventory_sha256", sha('4')}};
}

Json dataUsageCheckpointPayload() {
    return Json{
        {"schema_version", 1},
        {"run_id", "run-fixture-001"},
        {"attempt_id", "attempt-001"},
        {"snapshot_id", "snapshot-fixture-001"},
        {"scope", "CHECKPOINT"},
        {"through_step", 1000},
        {"checkpoint_inventory_sha256", sha('4')},
        {"coverage", "partial"},
        {"coverage_reason", "ONLY_3_MEMBERS_REPORTED"},
        {"inherited_usage_refs", Json::array()},
        {"items",
         Json::array({usageItem(derivedRef("00000000000000000000000000000001", 6, 0), "train",
                                {"OBSERVATION", "ACTION_TARGET"}, 4),
                      usageItem(derivedRef("00000000000000000000000000000002", 6, 0), "train",
                                {"ACTION_TARGET", "OBSERVATION"}, 2)})}};
}

Json dataUsageRunPayload() {
    Json jsPayload = dataUsageCheckpointPayload();
    jsPayload["scope"] = "RUN";
    jsPayload["through_step"] = nullptr;
    jsPayload["checkpoint_inventory_sha256"] = nullptr;
    return jsPayload;
}

Json evaluationPayload() {
    return Json{{"schema_version", 1},
                {"evaluation_id", "evaluation-fixture-001"},
                {"checkpoint_ref", checkpointRefJson(1000)},
                {"split", "val"},
                {"report", Json{{"file", "reports/eval.json"}, {"sha256", sha('7')}}}};
}

Json approvalJson(const std::string &strState) {
    if (strState == "APPROVED") {
        return Json{{"state", "APPROVED"},
                    {"actor", "approver-001"},
                    {"at", kOccurredAt},
                    {"reason", "human review"},
                    {"evidence", Json{{"file", "approval/review.json"}, {"sha256", sha('5')}}}};
    }
    return Json{{"state", strState},
                {"actor", nullptr},
                {"at", nullptr},
                {"reason", nullptr},
                {"evidence", nullptr}};
}

Json candidatePayload(const std::string &strState) {
    return Json{{"schema_version", 1},
                {"candidate_id", "candidate-fixture-001"},
                {"checkpoint_ref", checkpointRefJson(1000)},
                {"approval", approvalJson(strState)}};
}

Json modelReleasePayload(bool bCandidate, bool bRuntime, bool bAttemptStep) {
    Json jsSource = {{"candidate_id", bCandidate ? Json("candidate-fixture-001") : Json()},
                     {"run_id", "run-fixture-001"},
                     {"snapshot_id", "snapshot-fixture-001"},
                     {"checkpoint_inventory_sha256", sha('4')}};
    if (bAttemptStep) {
        jsSource["attempt_id"] = "attempt-001";
        jsSource["step"] = 1000;
    }
    if (bCandidate) {
        jsSource["approval_file"] = "approval/review.json";
    }
    Json jsRuntime = bRuntime ? Json(Json{{"runtime_id", "runtime-fixture-001"},
                                          {"manifest_sha256", sha('b')}})
                              : Json();
    return Json{{"schema_version", 1},
                {"release_id", "release-fixture-001"},
                {"source", jsSource},
                {"model_inventory",
                 Json{{"file", "model-files.json"}, {"sha256", sha('2')}}},
                {"runtime", jsRuntime},
                {"gaps", Json::array()}};
}

Json modelAdaptationPayload() {
    return Json{{"schema_version", 1},
                {"checkpoint_ref", checkpointRefJson(1000)},
                {"release_id", "release-fixture-001"},
                {"model_inventory_sha256", sha('2')},
                {"program_version", "synthetic-adapter-001"},
                {"config_sha256", sha('3')}};
}

Json runtimeManifestPayload() {
    return Json{{"schema_version", 1},
                {"runtime_id", "runtime-fixture-001"},
                {"files_index", Json{{"file", "runtime-files.json"}, {"sha256", sha('a')}}}};
}

Json deploymentEventPayload() {
    return Json{{"schema_version", 1},
                {"deployment_id", "deployment-fixture-001"},
                {"robot_id", "robot-fixture"},
                {"kind", "start"},
                {"target_release_id", "release-fixture-001"},
                {"event_seq", 1},
                {"at", "2026-10-14T05:00:20Z"},
                {"phase", "committed"},
                {"service_run_id", "service-fixture-001"}};
}

Json runtimeEventPayload(const std::string &strEventType) {
    Json jsPayload = {{"schema_version", 1},
                      {"service_run_id", "service-fixture-001"},
                      {"robot_id", "robot-fixture"},
                      {"deployment_id", "deployment-fixture-001"},
                      {"event_type", strEventType},
                      {"event_seq", 2},
                      {"observed_at", "2026-10-14T05:00:20Z"},
                      {"load_status", "succeeded"},
                      {"selftest", "passed"},
                      {"ready", true},
                      {"failure_reason", nullptr}};
    if (strEventType == "loaded") {
        jsPayload["release_id"] = "release-fixture-001";
        jsPayload["release_sha256"] = sha('6');
        jsPayload["runtime_id"] = "runtime-fixture-001";
        jsPayload["runtime_manifest_sha256"] = sha('b');
        jsPayload["model_inventory_sha256"] = sha('2');
    }
    return jsPayload;
}

// ---------------------------------------------------------------------------
// 用例
// ---------------------------------------------------------------------------

void testIndexContract() {
    const Json jsPayload = trainingRunPayload();
    const Json jsIndex = indexRecord("training_run", "run-fixture-001/source/r1");
    const Outcome outcome = parse("training_run", jsPayload, jsIndex);
    check(outcome.m_bOk, "training_run 合法输入解析成功：" + outcome.m_strErrorMessage);
    check(outcome.m_record.m_strRecordType == "training_run", "record_type 原样回填");
    check(outcome.m_record.m_strRecordId == "run-fixture-001/source/r1", "record_id 原样回填");
    check(outcome.m_record.m_jsProducer.at("component") == "training-fixture/export",
          "producer.component 原样回填");
    check(outcome.m_record.m_jsProducer.at("version") == "synthetic-001",
          "producer.version 原样回填");
    check(outcome.m_record.m_jsOccurredAt == Json(kOccurredAt), "occurred_at 原样回填");
    check(outcome.m_record.m_jsEventSeq.is_null(), "event_seq 为 null 时原样回填");
    check(outcome.m_record.m_jsCorrection.is_null(), "correction 为 null 时原样回填");
    check(outcome.m_record.m_jsSource.at("path") == "record.json", "source 原样回填");
    check(outcome.m_record.m_jsPayload == jsPayload, "payload 逐字段原样保留");
    check(outcome.m_record.m_vLinks.is_array(), "links 始终是数组");
    check(outcome.m_record.m_vGaps.is_array(), "gaps 始终是数组");
    check(outcome.m_strErrorCode.empty(), "成功时错误码为空");

    Json jsCorrection = indexRecord("training_run", "run-fixture-001/source/r2");
    jsCorrection["correction"] =
        Json{{"supersedes_record_id", "run-fixture-001/source/r1"},
             {"corrected_by", "operator-001"},
             {"corrected_at", kOccurredAt},
             {"reason", "fix attempt id"}};
    const Outcome corrected = parse("training_run", jsPayload, jsCorrection);
    check(corrected.m_bOk, "带更正记录可解析：" + corrected.m_strErrorMessage);
    check(corrected.m_record.m_jsCorrection == jsCorrection["correction"],
          "correction 原样回填");

    Json jsBadType = jsIndex;
    jsBadType["record_type"] = "checkpoint";
    const Outcome badType = parse("training_run", jsPayload, jsBadType);
    check(!badType.m_bOk && badType.m_strErrorCode == "INVALID_PAYLOAD",
          "索引 record_type 与解析类型不一致被拒绝");

    Json jsNoVersion = jsIndex;
    jsNoVersion.erase("payload_schema_version");
    check(!parse("training_run", jsPayload, jsNoVersion).m_bOk,
          "索引缺少 payload_schema_version 被拒绝");
    Json jsBadVersion = jsIndex;
    jsBadVersion["payload_schema_version"] = 2;
    check(!parse("training_run", jsPayload, jsBadVersion).m_bOk,
          "索引 payload_schema_version=2 被拒绝");
    Json jsExtra = jsIndex;
    jsExtra["unexpected"] = 1;
    check(!parse("training_run", jsPayload, jsExtra).m_bOk, "索引未知字段被拒绝");
    Json jsNoProducer = jsIndex;
    jsNoProducer.erase("producer");
    check(!parse("training_run", jsPayload, jsNoProducer).m_bOk, "索引缺少 producer 被拒绝");
    Json jsExtraProducer = jsIndex;
    jsExtraProducer["producer"]["host"] = "train-01";
    check(!parse("training_run", jsPayload, jsExtraProducer).m_bOk,
          "producer 未知字段被拒绝");
    Json jsBadSource = jsIndex;
    jsBadSource["source"]["sha256"] = sha('A');
    check(!parse("training_run", jsPayload, jsBadSource).m_bOk,
          "source.sha256 非小写十六进制被拒绝");
    Json jsAbsolute = jsIndex;
    jsAbsolute["source"]["path"] = "/abs/record.json";
    check(!parse("training_run", jsPayload, jsAbsolute).m_bOk, "source.path 绝对路径被拒绝");
    Json jsBadLocator = jsIndex;
    jsBadLocator["source"]["locator"] = Json{{"kind", "jsonl_line"}, {"value", 0}};
    check(!parse("training_run", jsPayload, jsBadLocator).m_bOk,
          "locator.jsonl_line=0 被拒绝");
    Json jsBadTime = jsIndex;
    jsBadTime["occurred_at"] = "2026-11-10 00:00:00";
    check(!parse("training_run", jsPayload, jsBadTime).m_bOk, "occurred_at 非 RFC 3339 被拒绝");
    Json jsNegativeSeq = jsIndex;
    jsNegativeSeq["event_seq"] = -1;
    check(!parse("training_run", jsPayload, jsNegativeSeq).m_bOk, "event_seq 为负数被拒绝");
    Json jsEmptyId = jsIndex;
    jsEmptyId["record_id"] = "";
    check(!parse("training_run", jsPayload, jsEmptyId).m_bOk, "record_id 为空被拒绝");
    Json jsBadCorrection = jsIndex;
    jsBadCorrection["correction"] = Json{{"supersedes_record_id", "x"}, {"corrected_by", "y"},
                                         {"corrected_at", kOccurredAt}};
    check(!parse("training_run", jsPayload, jsBadCorrection).m_bOk,
          "correction 缺字段被拒绝");
    check(!parse("training_run", Json::array(), jsIndex).m_bOk, "payload 非对象被拒绝");

    Json jsBadPayloadVersion = jsPayload;
    jsBadPayloadVersion["schema_version"] = 2;
    const Outcome badVersion = parse("training_run", jsBadPayloadVersion, jsIndex);
    check(!badVersion.m_bOk && badVersion.m_strErrorCode == "INVALID_PAYLOAD",
          "payload.schema_version=2 被拒绝");

    Json jsSeqIndex = jsIndex;
    jsSeqIndex["event_seq"] = 5;
    Json jsSeqPayload = jsPayload;
    jsSeqPayload["event_seq"] = 7;
    const Outcome seqMismatch = parse("training_run", jsSeqPayload, jsSeqIndex);
    check(!seqMismatch.m_bOk, "payload.event_seq 与索引不一致被拒绝");
    check(seqMismatch.m_strErrorMessage.find("event_seq") != std::string::npos,
          "event_seq 不一致给出字段名");
    jsSeqPayload["event_seq"] = 5;
    check(parse("training_run", jsSeqPayload, jsSeqIndex).m_bOk,
          "payload.event_seq 与索引一致时通过");
    Json jsSeqNoIndex = jsPayload;
    jsSeqNoIndex["event_seq"] = 7;
    check(parse("training_run", jsSeqNoIndex, jsIndex).m_bOk,
          "索引 event_seq 为 null 时不比较 payload 扩展字段");

    Json jsTimePayload = jsPayload;
    jsTimePayload["occurred_at"] = "2026-11-10T09:00:00+08:00";
    const Outcome timeMismatch = parse("training_run", jsTimePayload, jsIndex);
    check(!timeMismatch.m_bOk, "payload.occurred_at 与索引不一致被拒绝");
    jsTimePayload["occurred_at"] = "2026-11-10T08:00:00+08:00";
    check(parse("training_run", jsTimePayload, jsIndex).m_bOk,
          "同一时刻的时区偏移写法被接受");
    Json jsBadTimePayload = jsPayload;
    jsBadTimePayload["occurred_at"] = "not-a-time";
    check(!parse("training_run", jsBadTimePayload, jsIndex).m_bOk,
          "payload.occurred_at 非 RFC 3339 被拒绝");

    const Outcome unknown =
        parse("future_record_type", Json::object(), indexRecord("future_record_type", "x/1"));
    check(!unknown.m_bOk && unknown.m_strErrorCode == "UNSUPPORTED_PARSER",
          "未注册类型返回 UNSUPPORTED_PARSER");
    check(!unknown.m_strErrorMessage.empty(), "未注册类型给出原因");
    const Outcome native =
        parse("platform_package", Json::object(), indexRecord("platform_package", "x/1"));
    check(!native.m_bOk && native.m_strErrorCode == "UNSUPPORTED_PARSER",
          "内部类型不由外部解析器处理");
}

void testEpisodeSummary() {
    const Json jsIndex = indexRecord("episode_summary", "episode/summary/r1");
    const Outcome verified = parse("episode_summary", episodeSummaryVerified(), jsIndex);
    check(verified.m_bOk, "episode_summary verified 解析成功：" + verified.m_strErrorMessage);
    check(subjectIs(verified, "episode", "robot-fixture/online/attempt-001"),
          "主体为 episode(id=episode_id)");
    check(!verified.m_record.m_jsSubject.contains("digest"), "episode 主体不带摘要");
    check(countLinks(verified) == 1, "verified 只生成 used_by_episode 一条关系");
    check(linkShape(verified, "used_by_episode", "RECORD", "service", "service-fixture-001",
                    "episode", "robot-fixture/online/attempt-001"),
          "used_by_episode 方向为 service→episode");
    const Json *pLink = findLink(linksOf(verified), "used_by_episode");
    check(pLink != nullptr && rolesOf(*pLink).empty(), "used_by_episode 的 input_roles 为空");
    check(countGaps(verified) == 0, "verified 无缺口");

    Json jsMissing = episodeSummaryVerified();
    jsMissing["deployment_ref"] = Json{{"identity_status", "missing"},
                                       {"missing_reason", "legacy_record_without_session"}};
    const Outcome missing = parse("episode_summary", jsMissing, jsIndex);
    check(missing.m_bOk, "identity_status=missing 仍有效：" + missing.m_strErrorMessage);
    check(countLinks(missing) == 0, "缺失服务绑定不生成 used_by_episode");
    check(subjectIs(missing, "episode", "robot-fixture/online/attempt-001"),
          "缺失绑定时主体仍为 episode");
    check(hasGap(missing, "deployment_ref.service_run_id"),
          "缺失绑定保留 REFERENCE_MISSING 缺口");
    const Json *pGap = findGap(gapsOf(missing), "deployment_ref.service_run_id");
    check(pGap != nullptr && pGap->value("reason", std::string()) == "REFERENCE_MISSING",
          "缺口原因为 REFERENCE_MISSING");

    Json jsMissingNoReason = jsMissing;
    jsMissingNoReason["deployment_ref"].erase("missing_reason");
    check(!parse("episode_summary", jsMissingNoReason, jsIndex).m_bOk,
          "identity_status=missing 缺 missing_reason 被拒绝");

    Json jsNotApplicable = episodeSummaryVerified();
    jsNotApplicable["deployment_ref"] = Json{{"identity_status", "not_applicable"}};
    const Outcome notApplicable = parse("episode_summary", jsNotApplicable, jsIndex);
    check(notApplicable.m_bOk, "not_applicable 合法：" + notApplicable.m_strErrorMessage);
    check(countLinks(notApplicable) == 0, "not_applicable 不建边");
    check(countGaps(notApplicable) == 0, "not_applicable 不补缺口");

    Json jsBadSource = episodeSummaryVerified();
    jsBadSource["deployment_ref"]["identity_source"] = "desired_config";
    check(!parse("episode_summary", jsBadSource, jsIndex).m_bOk,
          "identity_source=desired_config 被拒绝");

    Json jsNoSource = episodeSummaryVerified();
    jsNoSource["deployment_ref"].erase("identity_source");
    const Outcome noSource = parse("episode_summary", jsNoSource, jsIndex);
    check(noSource.m_bOk && countLinks(noSource) == 1,
          "缺 identity_source 仍按服务绑定建边");
    check(hasGap(noSource, "deployment_ref.identity_source"),
          "缺 identity_source 保留缺口");

    Json jsNoService = episodeSummaryVerified();
    jsNoService["deployment_ref"].erase("service_run_id");
    check(!parse("episode_summary", jsNoService, jsIndex).m_bOk,
          "verified 缺 service_run_id 被拒绝");
    Json jsServiceAlias = episodeSummaryVerified();
    jsServiceAlias["deployment_ref"].erase("service_run_id");
    jsServiceAlias["deployment_ref"]["service_id"] = "service-fixture-001";
    const Outcome serviceAlias = parse("episode_summary", jsServiceAlias, jsIndex);
    check(serviceAlias.m_bOk, "service_id 兼容写法被接受：" + serviceAlias.m_strErrorMessage);
    check(linkShape(serviceAlias, "used_by_episode", "RECORD", "service", "service-fixture-001",
                    "episode", "robot-fixture/online/attempt-001"),
          "service_id 兼容写法建立服务使用边");
    Json jsServiceConflict = episodeSummaryVerified();
    jsServiceConflict["deployment_ref"]["service_id"] = "service-fixture-002";
    check(!parse("episode_summary", jsServiceConflict, jsIndex).m_bOk,
          "service_id 与 service_run_id 不一致被拒绝");
    Json jsNoReleaseSha = episodeSummaryVerified();
    jsNoReleaseSha["deployment_ref"].erase("release_sha256");
    check(!parse("episode_summary", jsNoReleaseSha, jsIndex).m_bOk,
          "verified 缺 release_sha256 被拒绝");
    Json jsBadStatus = episodeSummaryVerified();
    jsBadStatus["recording_status"] = "unknown";
    check(!parse("episode_summary", jsBadStatus, jsIndex).m_bOk, "recording_status 非法被拒绝");
    Json jsNoRobot = episodeSummaryVerified();
    jsNoRobot.erase("robot_id");
    check(!parse("episode_summary", jsNoRobot, jsIndex).m_bOk, "缺 robot_id 被拒绝");
    Json jsNoBinding = episodeSummaryVerified();
    jsNoBinding.erase("deployment_ref");
    check(!parse("episode_summary", jsNoBinding, jsIndex).m_bOk, "缺 deployment_ref 被拒绝");
    Json jsBadBindingStatus = episodeSummaryVerified();
    jsBadBindingStatus["deployment_ref"]["identity_status"] = "unknown";
    check(!parse("episode_summary", jsBadBindingStatus, jsIndex).m_bOk,
          "identity_status 非法被拒绝");
}

void testTrainingRun() {
    const Json jsIndex = indexRecord("training_run", "run-fixture-001/source/r1");
    const Outcome outcome = parse("training_run", trainingRunPayload(), jsIndex);
    check(outcome.m_bOk, "training_run 解析成功：" + outcome.m_strErrorMessage);
    check(subjectIs(outcome, "run", "run-fixture-001"), "主体为 run(id=run_id)");
    check(countLinks(outcome) == 1, "空初始化/恢复只生成声明来源关系");
    const Json *pLink = findLink(linksOf(outcome), "declared_input_of_run");
    check(pLink != nullptr, "生成 declared_input_of_run");
    check(pLink != nullptr && endpointIs(*pLink, "from", "snapshot", "snapshot-fixture-001"),
          "声明来源端点为 snapshot(snapshot_id)");
    check(pLink != nullptr && pLink->at("from").value("digest", std::string()) == sha('9'),
          "snapshot 端点摘要取 snapshot_sha256");
    check(pLink != nullptr && endpointIs(*pLink, "to", "run", "run-fixture-001"),
          "声明来源端点为 run");
    check(pLink != nullptr && pLink->value("scope", std::string()) == "RECORD",
          "declared_input_of_run scope 为 RECORD");
    check(countGaps(outcome) == 2, "payload 自带的 2 条缺口被保留");
    check(hasGap(outcome, "actual_usage") && hasGap(outcome, "evaluation"),
          "缺口字段名保留");

    Json jsBoth = trainingRunPayload();
    jsBoth["initialization"] = checkpointRefJson(500);
    jsBoth["resume_from"] = checkpointRefJson(900);
    const Outcome both = parse("training_run", jsBoth, jsIndex);
    check(both.m_bOk, "带初始化与恢复来源解析成功：" + both.m_strErrorMessage);
    check(countLinks(both) == 3, "初始化与恢复各生成一条关系");
    check(linkShape(both, "initialized_from", "RECORD", "run", "run-fixture-001", "checkpoint",
                    ""),
          "initialized_from 方向为 run→checkpoint");
    check(linkShape(both, "resumed_from", "RECORD", "run", "run-fixture-001", "checkpoint", ""),
          "resumed_from 方向为 run→checkpoint");
    const Json *pInit = findLink(linksOf(both), "initialized_from");
    const Json *pResume = findLink(linksOf(both), "resumed_from");
    check(pInit != nullptr && pInit->at("to").value("step", int64_t{0}) == 500,
          "initialized_from 保留来源步数");
    check(pResume != nullptr && pResume->at("to").value("step", int64_t{0}) == 900,
          "resumed_from 保留来源步数");

    Json jsOnlyResume = trainingRunPayload();
    jsOnlyResume["resume_from"] = checkpointRefJson(900);
    const Outcome onlyResume = parse("training_run", jsOnlyResume, jsIndex);
    check(onlyResume.m_bOk && countLinks(onlyResume) == 2, "只有恢复来源时只多一条边");
    check(!hasLink(onlyResume, "initialized_from"), "未声明初始化时不建 initialized_from");

    Json jsBadKind = trainingRunPayload();
    jsBadKind["resume_from"] = Json{{"kind", "run"}, {"id", "run-fixture-001"}};
    check(!parse("training_run", jsBadKind, jsIndex).m_bOk,
          "resume_from 非 checkpoint 引用被拒绝");
    Json jsNoSnapshotSha = trainingRunPayload();
    jsNoSnapshotSha.erase("snapshot_sha256");
    check(!parse("training_run", jsNoSnapshotSha, jsIndex).m_bOk, "缺 snapshot_sha256 被拒绝");
    Json jsBadStatus = trainingRunPayload();
    jsBadStatus["training_status"] = "done";
    check(!parse("training_run", jsBadStatus, jsIndex).m_bOk, "training_status 非法被拒绝");
    Json jsBadGap = trainingRunPayload();
    jsBadGap["gaps"] = Json::array({Json{{"field", "x"}, {"reason", ""}}});
    check(!parse("training_run", jsBadGap, jsIndex).m_bOk, "缺口原因为空被拒绝");
    Json jsGapExtra = trainingRunPayload();
    jsGapExtra["gaps"] = Json::array({Json{{"field", "x"}, {"reason", "y"}, {"extra", 1}}});
    check(!parse("training_run", jsGapExtra, jsIndex).m_bOk, "缺口未知字段被拒绝");
    Json jsNoAttempt = trainingRunPayload();
    jsNoAttempt.erase("attempt_id");
    check(!parse("training_run", jsNoAttempt, jsIndex).m_bOk, "缺 attempt_id 被拒绝");
    check(registryClean(outcome), "training_run 投影通过注册表与实体引用校验");
}

void testCheckpoint() {
    const Json jsIndex = indexRecord("checkpoint", "run-fixture-001/attempt-001/cp/1000");
    const Outcome outcome = parse("checkpoint", checkpointPayload(), jsIndex);
    check(outcome.m_bOk, "checkpoint 解析成功：" + outcome.m_strErrorMessage);
    const Json &jsSubject = outcome.m_record.m_jsSubject;
    check(jsSubject.value("kind", std::string()) == "checkpoint", "主体 kind 为 checkpoint");
    check(jsSubject.value("run_id", std::string()) == "run-fixture-001", "主体含 run_id");
    check(jsSubject.value("attempt_id", std::string()) == "attempt-001", "主体含 attempt_id");
    check(jsSubject.value("step", int64_t{0}) == 1000, "主体含 step");
    check(jsSubject.value("digest", std::string()) == sha('4'),
          "主体摘要取清单 inventory_sha256");
    check(countLinks(outcome) == 1, "checkpoint 只生成 produced_checkpoint 一条关系");
    check(linkShape(outcome, "produced_checkpoint", "RECORD", "run", "run-fixture-001",
                    "checkpoint", ""),
          "produced_checkpoint 方向为 run→checkpoint");
    check(countGaps(outcome) == 0, "checkpoint 不含缺口");

    ParseContext ctxWithInventory;
    ctxWithInventory.m_jsInventories =
        Json{{sha('4'), Json{{"schema_version", 1},
                             {"files", Json::array({Json{{"path", "weights/params.bin"},
                                                         {"size_bytes", 4096},
                                                         {"sha256", sha('a')}}})}}}};
    check(parse("checkpoint", checkpointPayload(), jsIndex, ctxWithInventory).m_bOk,
          "命中的清单结构合法时通过");
    ParseContext ctxBadInventory = ctxWithInventory;
    ctxBadInventory.m_jsInventories[sha('4')]["schema_version"] = 2;
    check(!parse("checkpoint", checkpointPayload(), jsIndex, ctxBadInventory).m_bOk,
          "命中清单 schema_version 非法被拒绝");
    ParseContext ctxEmptyFiles = ctxWithInventory;
    ctxEmptyFiles.m_jsInventories[sha('4')]["files"] = Json::array();
    check(!parse("checkpoint", checkpointPayload(), jsIndex, ctxEmptyFiles).m_bOk,
          "命中清单 files 为空被拒绝");
    ParseContext ctxBadEntry = ctxWithInventory;
    ctxBadEntry.m_jsInventories[sha('4')]["files"][0]["extra"] = 1;
    check(!parse("checkpoint", checkpointPayload(), jsIndex, ctxBadEntry).m_bOk,
          "清单条目未知字段被拒绝");
    ParseContext ctxOther = ctxWithInventory;
    ctxOther.m_jsInventories = Json{{sha('5'), Json::object()}};
    check(parse("checkpoint", checkpointPayload(), jsIndex, ctxOther).m_bOk,
          "未命中的清单不影响记录");

    Json jsNegative = checkpointPayload();
    jsNegative["step"] = -1;
    check(!parse("checkpoint", jsNegative, jsIndex).m_bOk, "step 为负数被拒绝");
    Json jsAbsolute = checkpointPayload();
    jsAbsolute["inventory_file"] = "/abs/checkpoint-files.json";
    check(!parse("checkpoint", jsAbsolute, jsIndex).m_bOk, "inventory_file 绝对路径被拒绝");
    Json jsUpperSha = checkpointPayload();
    jsUpperSha["inventory_sha256"] = sha('C');
    check(!parse("checkpoint", jsUpperSha, jsIndex).m_bOk, "inventory_sha256 大写被拒绝");
    Json jsNoAttempt = checkpointPayload();
    jsNoAttempt.erase("attempt_id");
    check(!parse("checkpoint", jsNoAttempt, jsIndex).m_bOk, "缺 attempt_id 被拒绝");
    check(registryClean(outcome), "checkpoint 投影通过注册表与实体引用校验");
}

void testDataUsageCheckpoint() {
    const Json jsIndex = indexRecord("data_usage", "run-fixture-001/attempt-001/usage/1000");
    const Outcome outcome = parse("data_usage", dataUsageCheckpointPayload(), jsIndex);
    check(outcome.m_bOk, "data_usage CHECKPOINT 解析成功：" + outcome.m_strErrorMessage);
    check(outcome.m_record.m_jsSubject.is_null(), "data_usage 没有自身主体");
    check(countLinks(outcome) == 2, "两个 train 成员各生成 consumed_for_train");
    check(!hasLink(outcome, "consumed_by_run"), "CHECKPOINT 范围不生成运行级关系");
    const Json *pLink = findLink(linksOf(outcome), "consumed_for_train");
    check(pLink != nullptr && pLink->value("scope", std::string()) == "CHECKPOINT",
          "consumed_for_train scope 为 CHECKPOINT");
    check(pLink != nullptr && endpointIs(*pLink, "to", "checkpoint", ""),
          "consumed_for_train 终点为 checkpoint");
    check(pLink != nullptr && pLink->at("to").value("step", int64_t{0}) == 1000,
          "检查点步数取 through_step");
    check(pLink != nullptr && pLink->at("to").value("digest", std::string()) == sha('4'),
          "检查点摘要取清单摘要");
    check(pLink != nullptr && rolesOf(*pLink).size() == 2, "使用角色写入关系");
    bool bSortedRoles = true;
    if (pLink != nullptr) {
        const std::vector<std::string> vRoles = rolesOf(*pLink);
        bSortedRoles = vRoles.size() == 2 && vRoles[0] == "ACTION_TARGET" &&
                       vRoles[1] == "OBSERVATION";
    }
    check(bSortedRoles, "重复/乱序角色被排序去重");
    check(countGaps(outcome) == 0, "完整 CHECKPOINT 记录无缺口");
    check(registryClean(outcome), "data_usage 关系方向通过注册表校验");

    Json jsRun = dataUsageRunPayload();
    const Outcome run = parse("data_usage", jsRun, jsIndex);
    check(run.m_bOk, "data_usage RUN 解析成功：" + run.m_strErrorMessage);
    check(countLinks(run) == 2, "RUN 范围每个成员生成 consumed_by_run");
    const Json *pRunLink = findLink(linksOf(run), "consumed_by_run");
    check(pRunLink != nullptr && pRunLink->value("scope", std::string()) == "RUN",
          "consumed_by_run scope 为 RUN");
    check(pRunLink != nullptr && endpointIs(*pRunLink, "to", "run", "run-fixture-001"),
          "consumed_by_run 终点为 run");
    check(pRunLink != nullptr && pRunLink->at("to").value("kind", std::string()) == "run",
          "RUN 关系不带检查点端点");

    Json jsRunWithStep = dataUsageRunPayload();
    jsRunWithStep["through_step"] = 1000;
    const Outcome runWithStep = parse("data_usage", jsRunWithStep, jsIndex);
    check(!runWithStep.m_bOk, "scope=RUN 带 through_step 被拒绝");
    check(runWithStep.m_strErrorMessage.find("RUN") != std::string::npos,
          "scope=RUN 冲突给出明确原因");

    Json jsCheckpointNoStep = dataUsageCheckpointPayload();
    jsCheckpointNoStep["through_step"] = nullptr;
    check(!parse("data_usage", jsCheckpointNoStep, jsIndex).m_bOk,
          "scope=CHECKPOINT 缺 through_step 被拒绝");
    Json jsCheckpointNoSha = dataUsageCheckpointPayload();
    jsCheckpointNoSha["checkpoint_inventory_sha256"] = nullptr;
    check(!parse("data_usage", jsCheckpointNoSha, jsIndex).m_bOk,
          "scope=CHECKPOINT 缺清单摘要被拒绝");

    Json jsZeroExposure = dataUsageCheckpointPayload();
    jsZeroExposure["items"] =
        Json::array({usageItem(derivedRef("00000000000000000000000000000001", 6, 0), "train",
                               {"OBSERVATION"}, 0)});
    const Outcome zero = parse("data_usage", jsZeroExposure, jsIndex);
    check(zero.m_bOk && countLinks(zero) == 0, "暴露数为 0 不生成确认使用边");

    Json jsNoExposure = dataUsageCheckpointPayload();
    jsNoExposure["items"] =
        Json::array({usageItem(derivedRef("00000000000000000000000000000001", 6, 0), "train",
                               {"OBSERVATION"}, 0)});
    jsNoExposure["items"][0].erase("sampling_exposures");
    const Outcome noExposure = parse("data_usage", jsNoExposure, jsIndex);
    check(noExposure.m_bOk && countLinks(noExposure) == 0,
          "缺暴露数不生成确认使用边");
    check(hasGap(noExposure, "items[0].sampling_exposures"), "缺暴露数记使用量缺口");

    Json jsNoRoles = dataUsageCheckpointPayload();
    jsNoRoles["items"] =
        Json::array({usageItem(derivedRef("00000000000000000000000000000001", 6, 0), "train",
                               {"OBSERVATION"}, 3)});
    jsNoRoles["items"][0].erase("input_roles");
    const Outcome noRoles = parse("data_usage", jsNoRoles, jsIndex);
    check(noRoles.m_bOk, "未声明角色仍有效：" + noRoles.m_strErrorMessage);
    const Json *pNoRoles = findLink(linksOf(noRoles), "consumed_for_train");
    check(pNoRoles != nullptr && rolesOf(*pNoRoles) == std::vector<std::string>{"UNKNOWN"},
          "未声明角色投影为 UNKNOWN");

    Json jsAdmission = dataUsageCheckpointPayload();
    jsAdmission["items"] =
        Json::array({usageItem(derivedRef("00000000000000000000000000000001", 6, 0), "train",
                               {"ADMISSION"}, 3)});
    check(!parse("data_usage", jsAdmission, jsIndex).m_bOk,
          "ADMISSION 不是使用角色，被拒绝");

    Json jsBadKind = dataUsageCheckpointPayload();
    jsBadKind["items"] =
        Json::array({usageItem(Json{{"kind", "run"}, {"id", "run-fixture-001"}}, "train",
                               {"OBSERVATION"}, 3)});
    check(!parse("data_usage", jsBadKind, jsIndex).m_bOk,
          "episode_ref 非 derived_episode 被拒绝");

    Json jsMissingSplit = dataUsageCheckpointPayload();
    jsMissingSplit["items"] = Json::array({Json{{"episode_ref",
                                                 derivedRef("00000000000000000000000000000001",
                                                            6, 0)}}});
    check(!parse("data_usage", jsMissingSplit, jsIndex).m_bOk, "缺 split 被拒绝");

    Json jsBadSplit = dataUsageCheckpointPayload();
    jsBadSplit["items"] = Json::array({usageItem(
        derivedRef("00000000000000000000000000000001", 6, 0), "holdout", {"OBSERVATION"}, 3)});
    check(!parse("data_usage", jsBadSplit, jsIndex).m_bOk, "split=holdout 被拒绝");

    Json jsCompleteEmpty = dataUsageCheckpointPayload();
    jsCompleteEmpty["coverage"] = "complete";
    jsCompleteEmpty["items"] = Json::array();
    check(!parse("data_usage", jsCompleteEmpty, jsIndex).m_bOk,
          "coverage=complete 但无成员被拒绝");

    Json jsNoReason = dataUsageCheckpointPayload();
    jsNoReason["coverage_reason"] = nullptr;
    const Outcome noReason = parse("data_usage", jsNoReason, jsIndex);
    check(noReason.m_bOk && hasGap(noReason, "coverage_reason"),
          "非 complete 缺原因时补缺口");

    Json jsBadInherited = dataUsageCheckpointPayload();
    jsBadInherited["inherited_usage_refs"] = Json::array({Json{{"kind", "run"}}});
    check(!parse("data_usage", jsBadInherited, jsIndex).m_bOk, "继承引用非法被拒绝");

    Json jsExcluded = dataUsageCheckpointPayload();
    Json jsExcludedItem = usageItem(derivedRef("00000000000000000000000000000003", 6, 0),
                                    "train", {"ACTION_TARGET"}, 5);
    jsExcludedItem["exclusions"] =
        Json::array({Json{{"field", "tail"}, {"reason", "incomplete_tail"}}});
    jsExcluded["items"] = Json::array({jsExcludedItem});
    const Outcome excluded = parse("data_usage", jsExcluded, jsIndex);
    check(excluded.m_bOk, "带排除项的记录可解析：" + excluded.m_strErrorMessage);
    check(countLinks(excluded) == 2, "同时保留使用与排除事实");
    const Json *pExcluded = findLink(linksOf(excluded), "excluded_from_run");
    check(pExcluded != nullptr, "生成 excluded_from_run");
    check(pExcluded != nullptr && pExcluded->value("scope", std::string()) == "CHECKPOINT",
          "排除关系 scope 沿用 usage 范围");
    check(pExcluded != nullptr && endpointIs(*pExcluded, "to", "run", "run-fixture-001"),
          "排除关系终点为 run");

    Json jsBadExclusion = dataUsageCheckpointPayload();
    jsBadExclusion["items"][0]["exclusions"] = Json::array({Json{{"field", "x"}}});
    check(!parse("data_usage", jsBadExclusion, jsIndex).m_bOk, "排除项缺 reason 被拒绝");

    Json jsAnnotationMissing = dataUsageCheckpointPayload();
    jsAnnotationMissing["items"] =
        Json::array({usageItem(derivedRef("00000000000000000000000000000001", 6, 0), "train",
                               {"OBSERVATION", "ANNOTATION_TARGET"}, 3)});
    const Outcome annotationMissing = parse("data_usage", jsAnnotationMissing, jsIndex);
    check(annotationMissing.m_bOk, "声明标注目标但无精确引用仍有效");
    check(countLinks(annotationMissing) == 1, "缺精确标注引用只保留成员使用边");
    check(hasGap(annotationMissing, "items[0].annotation_ref"),
          "缺精确标注引用保留标注目标缺口");

    Json jsAnnotation = dataUsageCheckpointPayload();
    Json jsAnnotationItem = usageItem(derivedRef("00000000000000000000000000000001", 6, 0),
                                      "train", {"OBSERVATION", "ANNOTATION_TARGET"}, 3);
    jsAnnotationItem["annotation_ref"] =
        Json{{"kind", "annotation"},
             {"id", "0000000000000000000000000000000a"},
             {"version", 3},
             {"episode_index", 0},
             {"digest", sha('e')}};
    jsAnnotation["items"] = Json::array({jsAnnotationItem});
    const Outcome annotation = parse("data_usage", jsAnnotation, jsIndex);
    check(annotation.m_bOk, "精确标注引用解析成功：" + annotation.m_strErrorMessage);
    check(countLinks(annotation) == 2, "标注目标生成额外的使用边");
    const Json *pAnnotationEdge = findLink(linksOf(annotation), "consumed_for_train");
    bool bFoundAnnotation = false;
    for (const Json &jsLink : linksOf(annotation)) {
        if (jsLink.value("type", std::string()) == "consumed_for_train" &&
            jsLink.at("from").value("kind", std::string()) == "annotation") {
            bFoundAnnotation = true;
            check(rolesOf(jsLink) == std::vector<std::string>{"ANNOTATION_TARGET"},
                  "标注边只带 ANNOTATION_TARGET 角色");
        }
    }
    (void)pAnnotationEdge;
    check(bFoundAnnotation, "存在 annotation→checkpoint 的使用边");

    Json jsOverflow = dataUsageRunPayload();
    Json vItems = Json::array();
    for (int nIndex = 0; nIndex < 101; ++nIndex) {
        vItems.push_back(usageItem(
            derivedRef("00000000000000000000000000000001", 6, nIndex), "train", {"OBSERVATION"},
            1));
    }
    jsOverflow["items"] = vItems;
    const Outcome overflow = parse("data_usage", jsOverflow, jsIndex);
    check(!overflow.m_bOk, "超过 100 条关系的记录被拒绝");
    check(overflow.m_strErrorMessage.find("100") != std::string::npos,
          "超限原因给出 100 条上限");
}

void testDataUsageEvaluation() {
    const Json jsIndex = indexRecord("data_usage", "run-fixture-001/attempt-001/usage/1000");
    Json jsVal = dataUsageCheckpointPayload();
    Json jsValItem = usageItem(derivedRef("00000000000000000000000000000003", 6, 0), "val",
                               {"OBSERVATION"}, 1);
    jsValItem["evaluation_ref"] = evaluationRefJson("evaluation-fixture-001");
    jsVal["items"] = Json::array({jsValItem});
    const Outcome val = parse("data_usage", jsVal, jsIndex);
    check(val.m_bOk, "val 使用项解析成功：" + val.m_strErrorMessage);
    check(countLinks(val) == 1, "val 使用项只进入评估分支");
    check(hasLink(val, "used_for_val"), "val 生成 used_for_val");
    check(!hasLink(val, "consumed_for_train"), "val 不生成训练使用边");
    const Json *pVal = findLink(linksOf(val), "used_for_val");
    check(pVal != nullptr && pVal->value("scope", std::string()) == "CHECKPOINT",
          "used_for_val scope 沿用 usage 范围");
    check(pVal != nullptr && endpointIs(*pVal, "to", "evaluation", "evaluation-fixture-001"),
          "used_for_val 终点为 evaluation");

    Json jsTest = jsVal;
    jsTest["items"][0]["split"] = "test";
    jsTest["items"][0]["evaluation_ref"] = evaluationRefJson("evaluation-fixture-002");
    const Outcome test = parse("data_usage", jsTest, jsIndex);
    check(test.m_bOk && hasLink(test, "used_for_test"), "test 生成 used_for_test");
    check(!hasLink(test, "used_for_val"), "test 不生成 used_for_val");

    Json jsValRun = jsVal;
    jsValRun["scope"] = "RUN";
    jsValRun["through_step"] = nullptr;
    jsValRun["checkpoint_inventory_sha256"] = nullptr;
    const Outcome valRun = parse("data_usage", jsValRun, jsIndex);
    check(valRun.m_bOk && hasLink(valRun, "used_for_val"), "RUN 范围也可声明 val 使用");
    const Json *pValRun = findLink(linksOf(valRun), "used_for_val");
    check(pValRun != nullptr && pValRun->value("scope", std::string()) == "RUN",
          "RUN 范围的 used_for_val scope 为 RUN");

    Json jsNoEvaluation = jsVal;
    jsNoEvaluation["items"][0].erase("evaluation_ref");
    const Outcome noEvaluation = parse("data_usage", jsNoEvaluation, jsIndex);
    check(noEvaluation.m_bOk, "val 缺评估绑定仍有效：" + noEvaluation.m_strErrorMessage);
    check(!hasLink(noEvaluation, "used_for_val"), "缺评估绑定不猜测评估终点");
    check(hasGap(noEvaluation, "items[0].evaluation_ref"), "缺评估绑定保留缺口");

    Json jsBadEvaluationKind = jsVal;
    jsBadEvaluationKind["items"][0]["evaluation_ref"] =
        Json{{"kind", "release"}, {"id", "release-fixture-001"}};
    check(!parse("data_usage", jsBadEvaluationKind, jsIndex).m_bOk,
          "evaluation_ref.kind 非法被拒绝");

    ParseContext ctxVal;
    ctxVal.m_jsSnapshotContext =
        Json{{"snapshot-fixture-001",
              Json{{"members",
                    Json::array({Json{{"episode_id", "robot-fixture/val/attempt-001"},
                                      {"episode_ref",
                                       derivedRef("00000000000000000000000000000003", 6, 0)},
                                      {"split", "val"}}})}}}};
    const Outcome confirmed = parse("data_usage", jsVal, jsIndex, ctxVal);
    check(confirmed.m_bOk && hasLink(confirmed, "used_for_val"),
          "快照成员与 split 一致时确认 val 使用");
    check(countGaps(confirmed) == 0, "成员与 split 一致时无缺口");

    ParseContext ctxWrongSplit = ctxVal;
    ctxWrongSplit.m_jsSnapshotContext["snapshot-fixture-001"]["members"][0]["split"] = "train";
    const Outcome wrongSplit = parse("data_usage", jsVal, jsIndex, ctxWrongSplit);
    check(wrongSplit.m_bOk && !hasLink(wrongSplit, "used_for_val"),
          "冻结 split 不一致时不建评估边");
    check(hasGap(wrongSplit, "items[0].split"), "冻结 split 不一致保留缺口");

    ParseContext ctxNoMember;
    ctxNoMember.m_jsSnapshotContext =
        Json{{"snapshot-fixture-001", Json{{"members", Json::array()}}}};
    const Outcome noMember = parse("data_usage", jsVal, jsIndex, ctxNoMember);
    check(noMember.m_bOk && !hasLink(noMember, "used_for_val"),
          "成员不在快照内时不建评估边");
    check(hasGap(noMember, "items[0].episode_ref"), "成员不在快照内保留缺口");

    Json jsAlias = jsVal;
    jsAlias["items"][0] = Json{{"episode_id", "robot-fixture/val/attempt-001"},
                               {"split", "val"},
                               {"input_roles", Json::array({"OBSERVATION"})},
                               {"sampling_exposures", 1},
                               {"evaluation_ref", evaluationRefJson("evaluation-fixture-001")}};
    const Outcome unresolved = parse("data_usage", jsAlias, jsIndex);
    check(unresolved.m_bOk, "episode_id 兼容写法可解析：" + unresolved.m_strErrorMessage);
    check(!hasLink(unresolved, "used_for_val"), "无法解析的 episode_id 不建边");
    check(hasGap(unresolved, "items[0].episode_id"), "无法解析的 episode_id 保留缺口");
    const Outcome resolved = parse("data_usage", jsAlias, jsIndex, ctxVal);
    check(resolved.m_bOk && hasLink(resolved, "used_for_val"),
          "快照内唯一映射的 episode_id 被接受");

    Json jsBoth = jsAlias;
    jsBoth["items"][0]["episode_ref"] = derivedRef("00000000000000000000000000000009", 6, 0);
    const Outcome conflict = parse("data_usage", jsBoth, jsIndex, ctxVal);
    check(!conflict.m_bOk, "episode_ref 与 episode_id 指向不同派生集被拒绝");

    Json jsNoItems = dataUsageCheckpointPayload();
    jsNoItems["items"] = Json::array();
    jsNoItems["coverage"] = "unknown";
    const Outcome noItems = parse("data_usage", jsNoItems, jsIndex);
    check(noItems.m_bOk && countGaps(noItems) == 0, "空成员清单保持有效且不臆造缺口");
}

void testEvaluation() {
    const Json jsIndex = indexRecord("evaluation", "evaluation-fixture-001/r1");
    const Outcome outcome = parse("evaluation", evaluationPayload(), jsIndex);
    check(outcome.m_bOk, "evaluation 解析成功：" + outcome.m_strErrorMessage);
    check(subjectIs(outcome, "evaluation", "evaluation-fixture-001"),
          "主体为 evaluation(id=evaluation_id)");
    check(countLinks(outcome) == 1, "无成员清单时只生成 evaluated_checkpoint");
    check(linkShape(outcome, "evaluated_checkpoint", "RECORD", "checkpoint", "", "evaluation",
                    "evaluation-fixture-001"),
          "evaluated_checkpoint 方向为 checkpoint→evaluation");
    check(hasGap(outcome, "items"), "无成员清单保留成员缺口");

    Json jsItems = evaluationPayload();
    jsItems["items"] = Json::array(
        {Json{{"episode_ref", derivedRef("00000000000000000000000000000001", 6, 0)},
              {"split", "val"},
              {"input_roles", Json::array({"OBSERVATION"})}},
         Json{{"episode_ref", derivedRef("00000000000000000000000000000002", 6, 0)},
              {"split", "val"}}});
    const Outcome withItems = parse("evaluation", jsItems, jsIndex);
    check(withItems.m_bOk, "带成员清单的评估解析成功：" + withItems.m_strErrorMessage);
    check(countLinks(withItems) == 3, "评估主体加两个成员使用边");
    check(countGaps(withItems) == 0, "成员齐全时无缺口");
    const Json *pUsed = findLink(linksOf(withItems), "used_for_val");
    check(pUsed != nullptr && pUsed->value("scope", std::string()) == "CHECKPOINT",
          "评估成员使用边 scope 为 CHECKPOINT");

    Json jsTestSplit = evaluationPayload();
    jsTestSplit["split"] = "test";
    jsTestSplit["items"] = Json::array(
        {Json{{"episode_ref", derivedRef("00000000000000000000000000000001", 6, 0)},
              {"split", "test"}}});
    const Outcome testSplit = parse("evaluation", jsTestSplit, jsIndex);
    check(testSplit.m_bOk && hasLink(testSplit, "used_for_test"),
          "split=test 生成 used_for_test");

    Json jsWrongSplit = evaluationPayload();
    jsWrongSplit["split"] = "train";
    check(!parse("evaluation", jsWrongSplit, jsIndex).m_bOk,
          "evaluation.split=train 被拒绝（只允许 val/test）");

    Json jsItemMismatch = evaluationPayload();
    jsItemMismatch["items"] = Json::array(
        {Json{{"episode_ref", derivedRef("00000000000000000000000000000001", 6, 0)},
              {"split", "test"}}});
    const Outcome itemMismatch = parse("evaluation", jsItemMismatch, jsIndex);
    check(itemMismatch.m_bOk, "成员 split 与评估不一致时记录仍有效");
    check(!hasLink(itemMismatch, "used_for_val"), "成员 split 不一致不建使用边");
    check(hasGap(itemMismatch, "items[0].split"), "成员 split 不一致保留缺口");

    Json jsNoReport = evaluationPayload();
    jsNoReport.erase("report");
    check(!parse("evaluation", jsNoReport, jsIndex).m_bOk, "缺 report 被拒绝");
    Json jsBadReport = evaluationPayload();
    jsBadReport["report"]["file"] = "../eval.json";
    check(!parse("evaluation", jsBadReport, jsIndex).m_bOk, "report.file 上跳被拒绝");
    Json jsBadCheckpoint = evaluationPayload();
    jsBadCheckpoint["checkpoint_ref"] =
        Json{{"kind", "run"}, {"id", "run-fixture-001"}};
    check(!parse("evaluation", jsBadCheckpoint, jsIndex).m_bOk,
          "checkpoint_ref 非 checkpoint 被拒绝");
    Json jsNoEvalId = evaluationPayload();
    jsNoEvalId.erase("evaluation_id");
    check(!parse("evaluation", jsNoEvalId, jsIndex).m_bOk, "缺 evaluation_id 被拒绝");
    Json jsAlias = evaluationPayload();
    jsAlias["items"] = Json::array({Json{{"episode_id", "robot-fixture/val/attempt-001"},
                                         {"split", "val"}}});
    const Outcome alias = parse("evaluation", jsAlias, jsIndex);
    check(alias.m_bOk && !hasLink(alias, "used_for_val"),
          "无快照上下文时 episode_id 不建边");
    check(hasGap(alias, "items[0].episode_id"), "无快照上下文时 episode_id 记缺口");
    check(registryClean(withItems), "evaluation 投影通过注册表校验");
}

void testCandidate() {
    const Json jsIndex = indexRecord("candidate", "candidate-fixture-001/r1");
    const Outcome approved = parse("candidate", candidatePayload("APPROVED"), jsIndex);
    check(approved.m_bOk, "APPROVED 候选解析成功：" + approved.m_strErrorMessage);
    check(subjectIs(approved, "candidate", "candidate-fixture-001"),
          "主体为 candidate(id=candidate_id)");
    check(countLinks(approved) == 2, "APPROVED 生成候选声明与批准两条关系");
    check(linkShape(approved, "proposed_as_candidate", "RECORD", "checkpoint", "", "candidate",
                    "candidate-fixture-001"),
          "proposed_as_candidate 方向为 checkpoint→candidate");
    check(hasLink(approved, "approved_as_candidate"), "APPROVED 生成 approved_as_candidate");
    check(countGaps(approved) == 0, "APPROVED 无缺口");

    const Outcome pending = parse("candidate", candidatePayload("PENDING"), jsIndex);
    check(pending.m_bOk, "PENDING 候选解析成功：" + pending.m_strErrorMessage);
    check(countLinks(pending) == 1, "PENDING 只生成候选声明");
    check(!hasLink(pending, "approved_as_candidate"), "PENDING 不生成批准关系");

    const Outcome rejected = parse("candidate", candidatePayload("REJECTED"), jsIndex);
    check(rejected.m_bOk && countLinks(rejected) == 1, "REJECTED 只生成候选声明");
    check(!hasLink(rejected, "approved_as_candidate"), "REJECTED 不生成批准关系");

    Json jsNoActor = candidatePayload("APPROVED");
    jsNoActor["approval"]["actor"] = nullptr;
    check(!parse("candidate", jsNoActor, jsIndex).m_bOk, "APPROVED 缺 actor 被拒绝");
    Json jsNoAt = candidatePayload("APPROVED");
    jsNoAt["approval"]["at"] = nullptr;
    check(!parse("candidate", jsNoAt, jsIndex).m_bOk, "APPROVED 缺 at 被拒绝");
    Json jsNoEvidence = candidatePayload("APPROVED");
    jsNoEvidence["approval"]["evidence"] = nullptr;
    check(!parse("candidate", jsNoEvidence, jsIndex).m_bOk, "APPROVED 缺批准文件被拒绝");
    Json jsBadEvidence = candidatePayload("APPROVED");
    jsBadEvidence["approval"]["evidence"]["file"] = "approval/../x.json";
    check(!parse("candidate", jsBadEvidence, jsIndex).m_bOk, "批准文件路径上跳被拒绝");
    Json jsEvidenceExtra = candidatePayload("APPROVED");
    jsEvidenceExtra["approval"]["evidence"]["note"] = "ok";
    check(!parse("candidate", jsEvidenceExtra, jsIndex).m_bOk, "批准文件未知字段被拒绝");
    Json jsBadState = candidatePayload("APPROVED");
    jsBadState["approval"]["state"] = "MAYBE";
    check(!parse("candidate", jsBadState, jsIndex).m_bOk, "approval.state 非法被拒绝");
    Json jsApprovalExtra = candidatePayload("PENDING");
    jsApprovalExtra["approval"]["comment"] = "x";
    check(!parse("candidate", jsApprovalExtra, jsIndex).m_bOk, "approval 未知字段被拒绝");
    Json jsBadCheckpoint = candidatePayload("PENDING");
    jsBadCheckpoint["checkpoint_ref"].erase("digest");
    check(!parse("candidate", jsBadCheckpoint, jsIndex).m_bOk,
          "checkpoint_ref 缺 digest 被拒绝");
    check(registryClean(approved), "candidate 投影通过注册表校验");
}

void testModelRelease() {
    Json jsIndex = indexRecord("model_release", "release-fixture-001/source/r1");
    jsIndex["source"]["sha256"] = sha('6');
    const Outcome outcome = parse("model_release", modelReleasePayload(false, true, true), jsIndex);
    check(outcome.m_bOk, "model_release 解析成功：" + outcome.m_strErrorMessage);
    check(subjectIs(outcome, "release", "release-fixture-001"),
          "主体为 release(id=release_id)");
    check(outcome.m_record.m_jsSubject.value("digest", std::string()) == sha('6'),
          "整对象定位时主体摘要取发布清单字节摘要");
    check(countLinks(outcome) == 2, "声明来源与运行环境各一条关系");
    check(linkShape(outcome, "declared_release_source", "RECORD", "checkpoint", "", "release",
                    "release-fixture-001"),
          "declared_release_source 方向为 checkpoint→release");
    const Json *pSource = findLink(linksOf(outcome), "declared_release_source");
    check(pSource != nullptr && pSource->at("from").value("step", int64_t{0}) == 1000,
          "声明来源检查点保留步数");
    check(linkShape(outcome, "requires_runtime", "RECORD", "release", "release-fixture-001",
                    "runtime", "runtime-fixture-001"),
          "requires_runtime 方向为 release→runtime");
    const Json *pRuntime = findLink(linksOf(outcome), "requires_runtime");
    check(pRuntime != nullptr && pRuntime->at("to").value("digest", std::string()) == sha('b'),
          "runtime 端点摘要取 manifest_sha256");
    check(hasGap(outcome, "source.candidate_id"), "未给候选时保留候选缺口");
    check(countGaps(outcome) == 1, "只补候选缺口");

    const Outcome withCandidate =
        parse("model_release", modelReleasePayload(true, true, true), jsIndex);
    check(withCandidate.m_bOk, "带候选的发布解析成功：" + withCandidate.m_strErrorMessage);
    check(countLinks(withCandidate) == 3, "候选与检查点来源各一条关系");
    check(hasLinkFrom(withCandidate, "declared_release_source", "candidate"),
          "候选来源方向为 candidate→release");
    check(hasLinkFrom(withCandidate, "declared_release_source", "checkpoint"),
          "检查点来源方向为 checkpoint→release");
    check(countGaps(withCandidate) == 0, "候选与批准文件齐全时无缺口");

    Json jsCandidateNoApproval = modelReleasePayload(true, true, true);
    jsCandidateNoApproval["source"].erase("approval_file");
    const Outcome candidateNoApproval = parse("model_release", jsCandidateNoApproval, jsIndex);
    check(candidateNoApproval.m_bOk, "候选缺批准文件仍有效");
    check(hasGap(candidateNoApproval, "source.approval_file"), "候选缺批准文件保留缺口");

    const Outcome noCandidate = parse("model_release", modelReleasePayload(false, true, true),
                                      jsIndex);
    check(noCandidate.m_bOk && countLinks(noCandidate) == 2,
          "只给检查点来源时生成检查点关系");
    check(!hasLink(noCandidate, "declared_release_source") ||
              findLink(linksOf(noCandidate), "declared_release_source")
                      ->at("from")
                      .value("kind", std::string()) == "checkpoint",
          "无候选时声明来源端点为 checkpoint");

    const Outcome noAttempt = parse("model_release", modelReleasePayload(false, true, false),
                                    jsIndex);
    check(noAttempt.m_bOk, "缺 attempt_id/step 的发布仍有效：" + noAttempt.m_strErrorMessage);
    check(!hasLink(noAttempt, "declared_release_source"),
          "缺 attempt_id/step 时不猜测检查点");
    check(hasGap(noAttempt, "source.attempt_id") && hasGap(noAttempt, "source.step"),
          "缺 attempt_id/step 保留待补缺口");
    check(hasLink(noAttempt, "requires_runtime"), "仍保留运行环境关系");

    const Outcome noRuntime = parse("model_release", modelReleasePayload(false, false, true),
                                    jsIndex);
    check(noRuntime.m_bOk && hasGap(noRuntime, "runtime"), "未给运行环境时保留缺口");
    check(!hasLink(noRuntime, "requires_runtime"), "未给运行环境时不建环境关系");

    Json jsPointerIndex = jsIndex;
    jsPointerIndex["source"]["locator"] = Json{{"kind", "json_pointer"},
                                               {"value", "/release"}};
    const Outcome pointer = parse("model_release", modelReleasePayload(false, true, true),
                                  jsPointerIndex);
    check(pointer.m_bOk && !pointer.m_record.m_jsSubject.contains("digest"),
          "指针定位时不把源文件摘要当发布摘要");

    Json jsNoInventory = modelReleasePayload(false, true, true);
    jsNoInventory.erase("model_inventory");
    check(!parse("model_release", jsNoInventory, jsIndex).m_bOk, "缺 model_inventory 被拒绝");
    Json jsNoRuntimeField = modelReleasePayload(false, true, true);
    jsNoRuntimeField.erase("runtime");
    check(!parse("model_release", jsNoRuntimeField, jsIndex).m_bOk, "缺 runtime 字段被拒绝");
    Json jsNoRunId = modelReleasePayload(false, true, true);
    jsNoRunId["source"].erase("run_id");
    check(!parse("model_release", jsNoRunId, jsIndex).m_bOk, "source 缺 run_id 被拒绝");
    Json jsBadRuntime = modelReleasePayload(false, true, true);
    jsBadRuntime["runtime"]["extra"] = 1;
    check(!parse("model_release", jsBadRuntime, jsIndex).m_bOk, "runtime_ref 未知字段被拒绝");
    check(registryClean(outcome), "model_release 投影通过注册表校验");
}

void testModelAdaptation() {
    const Json jsIndex = indexRecord("model_adaptation", "release-fixture-001/adaptation/r1");
    const Outcome outcome = parse("model_adaptation", modelAdaptationPayload(), jsIndex);
    check(outcome.m_bOk, "model_adaptation 解析成功：" + outcome.m_strErrorMessage);
    check(outcome.m_record.m_jsSubject.is_null(), "适配记录没有自身主体");
    check(countLinks(outcome) == 1, "适配记录只生成 adapted_to_release");
    check(linkShape(outcome, "adapted_to_release", "RECORD", "checkpoint", "", "release",
                    "release-fixture-001"),
          "adapted_to_release 方向为 checkpoint→release");

    ParseContext ctxMatch;
    ctxMatch.m_jsReleases = Json{{"release-fixture-001",
                                  Json{{"manifest_sha256", sha('6')},
                                       {"model_inventory_sha256", sha('2')}}}};
    const Outcome match = parse("model_adaptation", modelAdaptationPayload(), jsIndex, ctxMatch);
    check(match.m_bOk && countLinks(match) == 1, "发布清单摘要一致时建立适配边");
    const Json *pMatch = findLink(linksOf(match), "adapted_to_release");
    check(pMatch != nullptr && pMatch->at("to").value("digest", std::string()) == sha('6'),
          "冻结发布摘要写入终点");

    ParseContext ctxMismatch = ctxMatch;
    ctxMismatch.m_jsReleases["release-fixture-001"]["model_inventory_sha256"] = sha('7');
    const Outcome mismatch = parse("model_adaptation", modelAdaptationPayload(), jsIndex,
                                   ctxMismatch);
    check(mismatch.m_bOk && countLinks(mismatch) == 0,
          "模型清单摘要不一致时不建适配边");
    check(hasGap(mismatch, "model_inventory_sha256"), "摘要不一致保留缺口");

    Json jsBadProgram = modelAdaptationPayload();
    jsBadProgram["program_version"] = "";
    check(!parse("model_adaptation", jsBadProgram, jsIndex).m_bOk,
          "program_version 为空被拒绝");
    Json jsBadCheckpoint = modelAdaptationPayload();
    jsBadCheckpoint["checkpoint_ref"].erase("run_id");
    check(!parse("model_adaptation", jsBadCheckpoint, jsIndex).m_bOk,
          "checkpoint_ref 缺字段被拒绝");
    Json jsNoConfig = modelAdaptationPayload();
    jsNoConfig.erase("config_sha256");
    check(!parse("model_adaptation", jsNoConfig, jsIndex).m_bOk, "缺 config_sha256 被拒绝");
    check(registryClean(outcome), "model_adaptation 投影通过注册表校验");
}

void testRuntimeManifest() {
    Json jsIndex = indexRecord("runtime_manifest", "runtime-fixture-001/manifest");
    jsIndex["source"]["sha256"] = sha('b');
    const Outcome outcome = parse("runtime_manifest", runtimeManifestPayload(), jsIndex);
    check(outcome.m_bOk, "runtime_manifest 解析成功：" + outcome.m_strErrorMessage);
    check(subjectIs(outcome, "runtime", "runtime-fixture-001"),
          "主体为 runtime(id=runtime_id)");
    check(outcome.m_record.m_jsSubject.value("digest", std::string()) == sha('b'),
          "主体摘要取运行环境清单字节摘要");
    check(countLinks(outcome) == 0, "runtime_manifest 不生成关系");
    check(countGaps(outcome) == 0, "runtime_manifest 无缺口");

    Json jsPointerIndex = jsIndex;
    jsPointerIndex["source"]["locator"] = Json{{"kind", "json_pointer"}, {"value", "/runtime"}};
    const Outcome pointer = parse("runtime_manifest", runtimeManifestPayload(), jsPointerIndex);
    check(pointer.m_bOk && !pointer.m_record.m_jsSubject.contains("digest"),
          "指针定位时不写入清单摘要");

    Json jsNoIndex = runtimeManifestPayload();
    jsNoIndex.erase("files_index");
    check(!parse("runtime_manifest", jsNoIndex, jsIndex).m_bOk, "缺 files_index 被拒绝");
    Json jsBadIndex = runtimeManifestPayload();
    jsBadIndex["files_index"]["file"] = "/abs/runtime-files.json";
    check(!parse("runtime_manifest", jsBadIndex, jsIndex).m_bOk,
          "files_index 绝对路径被拒绝");
    Json jsNoRuntimeId = runtimeManifestPayload();
    jsNoRuntimeId.erase("runtime_id");
    check(!parse("runtime_manifest", jsNoRuntimeId, jsIndex).m_bOk, "缺 runtime_id 被拒绝");
}

void testDeploymentEvent() {
    const Json jsIndex = eventIndex("deployment_event", "deployment-fixture-001/start/1", 1,
                                    "2026-10-14T05:00:20Z");
    const Outcome outcome = parse("deployment_event", deploymentEventPayload(), jsIndex);
    check(outcome.m_bOk, "deployment_event 解析成功：" + outcome.m_strErrorMessage);
    check(subjectIs(outcome, "deployment", "deployment-fixture-001"),
          "主体为 deployment(id=deployment_id)");
    check(countLinks(outcome) == 2, "目标发布与服务操作各一条关系");
    check(linkShape(outcome, "targeted_by_deployment", "RECORD", "release",
                    "release-fixture-001", "deployment", "deployment-fixture-001"),
          "targeted_by_deployment 方向为 release→deployment");
    check(linkShape(outcome, "operated_service", "RECORD", "deployment",
                    "deployment-fixture-001", "service", "service-fixture-001"),
          "operated_service 方向为 deployment→service");
    check(!hasLink(outcome, "loaded_by_service"), "部署事件不声称加载成功");
    check(outcome.m_record.m_jsEventSeq == Json(1), "事件序号原样回填");

    Json jsNoService = deploymentEventPayload();
    jsNoService.erase("service_run_id");
    const Outcome noService = parse("deployment_event", jsNoService, jsIndex);
    check(noService.m_bOk && countLinks(noService) == 1, "无服务实例时只建目标发布关系");
    check(!hasLink(noService, "operated_service"), "无服务实例不建操作关系");

    Json jsSeqMismatch = deploymentEventPayload();
    jsSeqMismatch["event_seq"] = 2;
    const Outcome seqMismatch = parse("deployment_event", jsSeqMismatch, jsIndex);
    check(!seqMismatch.m_bOk, "payload.event_seq 与索引不一致被拒绝");
    check(seqMismatch.m_strErrorMessage.find("event_seq") != std::string::npos,
          "序号不一致给出字段名");

    Json jsNullIndexSeq = indexRecord("deployment_event", "deployment-fixture-001/start/1");
    jsNullIndexSeq["occurred_at"] = "2026-10-14T05:00:20Z";
    check(!parse("deployment_event", deploymentEventPayload(), jsNullIndexSeq).m_bOk,
          "事件流缺索引 event_seq 被拒绝");

    Json jsTimeMismatch = deploymentEventPayload();
    jsTimeMismatch["at"] = "2026-10-14T05:00:21Z";
    check(!parse("deployment_event", jsTimeMismatch, jsIndex).m_bOk,
          "payload.at 与索引 occurred_at 不一致被拒绝");

    Json jsOffset = deploymentEventPayload();
    jsOffset["at"] = "2026-10-14T13:00:20+08:00";
    check(parse("deployment_event", jsOffset, jsIndex).m_bOk,
          "同一时刻的时区偏移写法被接受");

    Json jsBadKind = deploymentEventPayload();
    jsBadKind["kind"] = "deploy";
    check(!parse("deployment_event", jsBadKind, jsIndex).m_bOk, "kind 非法被拒绝");
    Json jsEmptyPhase = deploymentEventPayload();
    jsEmptyPhase["phase"] = "";
    check(!parse("deployment_event", jsEmptyPhase, jsIndex).m_bOk, "phase 为空被拒绝");
    Json jsNoTarget = deploymentEventPayload();
    jsNoTarget.erase("target_release_id");
    check(!parse("deployment_event", jsNoTarget, jsIndex).m_bOk, "缺 target_release_id 被拒绝");
    check(registryClean(outcome), "deployment_event 投影通过注册表校验");
}

void testRuntimeEvent() {
    const Json jsIndex = eventIndex("runtime_event", "service-fixture-001/loaded/2", 2,
                                    "2026-10-14T05:00:20Z");
    const Outcome loaded = parse("runtime_event", runtimeEventPayload("loaded"), jsIndex);
    check(loaded.m_bOk, "runtime_event loaded 解析成功：" + loaded.m_strErrorMessage);
    check(subjectIs(loaded, "service", "service-fixture-001"),
          "主体为 service(id=service_run_id)");
    check(countLinks(loaded) == 2, "加载记录生成加载与操作两条关系");
    check(linkShape(loaded, "loaded_by_service", "RECORD", "release", "release-fixture-001",
                    "service", "service-fixture-001"),
          "loaded_by_service 方向为 release→service");
    const Json *pLoaded = findLink(linksOf(loaded), "loaded_by_service");
    check(pLoaded != nullptr &&
              pLoaded->at("from").value("digest", std::string()) == sha('6'),
          "加载端点摘要取 release_sha256");
    check(linkShape(loaded, "operated_service", "RECORD", "deployment", "deployment-fixture-001",
                    "service", "service-fixture-001"),
          "运行记录保留部署操作关联");

    const Outcome loading = parse("runtime_event", runtimeEventPayload("loading"), jsIndex);
    check(loading.m_bOk, "loading 事件解析成功：" + loading.m_strErrorMessage);
    check(!hasLink(loading, "loaded_by_service"), "loading 不声称加载成功");
    check(hasLink(loading, "operated_service"), "loading 仍保留部署操作关联");

    const Outcome ready = parse("runtime_event", runtimeEventPayload("ready"), jsIndex);
    check(ready.m_bOk && !hasLink(ready, "loaded_by_service"), "ready 不声称加载成功");

    const Json jsLoadedIndex = eventIndex("runtime_loaded", "service-fixture-001/loaded/2", 2,
                                          "2026-10-14T05:00:20Z");
    const Outcome compat = parse("runtime_loaded", runtimeEventPayload("loaded"), jsLoadedIndex);
    check(compat.m_bOk, "runtime_loaded 兼容名解析成功：" + compat.m_strErrorMessage);
    check(hasLink(compat, "loaded_by_service"), "兼容名归一到 runtime_event 业务流");
    check(compat.m_record.m_strRecordType == "runtime_loaded", "记录类型保留索引原名");

    const Outcome compatBad = parse("runtime_loaded", runtimeEventPayload("ready"),
                                    jsLoadedIndex);
    check(!compatBad.m_bOk, "runtime_loaded 只接受 event_type=loaded");
    check(compatBad.m_strErrorMessage.find("runtime_loaded") != std::string::npos,
          "兼容名拒绝原因含记录类型");

    Json jsNoReleaseSha = runtimeEventPayload("loaded");
    jsNoReleaseSha.erase("release_sha256");
    check(!parse("runtime_event", jsNoReleaseSha, jsIndex).m_bOk,
          "loaded 缺 release_sha256 被拒绝");
    Json jsNoRuntimeSha = runtimeEventPayload("loaded");
    jsNoRuntimeSha.erase("runtime_manifest_sha256");
    check(!parse("runtime_event", jsNoRuntimeSha, jsIndex).m_bOk,
          "loaded 缺 runtime_manifest_sha256 被拒绝");
    Json jsNoModelSha = runtimeEventPayload("loaded");
    jsNoModelSha.erase("model_inventory_sha256");
    check(!parse("runtime_event", jsNoModelSha, jsIndex).m_bOk,
          "loaded 缺 model_inventory_sha256 被拒绝");
    Json jsFailedLoad = runtimeEventPayload("loaded");
    jsFailedLoad["load_status"] = "failed";
    check(!parse("runtime_event", jsFailedLoad, jsIndex).m_bOk,
          "loaded 且 load_status=failed 被拒绝");
    Json jsFaulted = runtimeEventPayload("faulted");
    jsFaulted["load_status"] = "failed";
    check(!parse("runtime_event", jsFaulted, jsIndex).m_bOk,
          "faulted 缺 failure_reason 被拒绝");
    jsFaulted["failure_reason"] = "gpu error";
    const Outcome faulted = parse("runtime_event", jsFaulted, jsIndex);
    check(faulted.m_bOk && !hasLink(faulted, "loaded_by_service"),
          "faulted 带原因时不声称加载成功");
    Json jsBadReady = runtimeEventPayload("ready");
    jsBadReady["ready"] = "yes";
    check(!parse("runtime_event", jsBadReady, jsIndex).m_bOk, "ready 非布尔被拒绝");
    Json jsBadSelftest = runtimeEventPayload("ready");
    jsBadSelftest["selftest"] = "ok";
    check(!parse("runtime_event", jsBadSelftest, jsIndex).m_bOk, "selftest 非法被拒绝");
    Json jsSeqMismatch = runtimeEventPayload("loaded");
    jsSeqMismatch["event_seq"] = 3;
    check(!parse("runtime_event", jsSeqMismatch, jsIndex).m_bOk,
          "运行事件 event_seq 不一致被拒绝");
    Json jsTimeMismatch = runtimeEventPayload("loaded");
    jsTimeMismatch["observed_at"] = "2026-10-14T05:00:21Z";
    check(!parse("runtime_event", jsTimeMismatch, jsIndex).m_bOk,
          "运行事件 observed_at 不一致被拒绝");
    Json jsNoDeployment = runtimeEventPayload("loaded");
    jsNoDeployment.erase("deployment_id");
    check(!parse("runtime_event", jsNoDeployment, jsIndex).m_bOk, "缺 deployment_id 被拒绝");
    check(registryClean(loaded), "runtime_event 投影通过注册表校验");
}

void testDeterminism() {
    const Json jsIndex = indexRecord("data_usage", "run-fixture-001/attempt-001/usage/1000");
    Json jsFirst = dataUsageCheckpointPayload();
    Json jsSecond = jsFirst;
    jsSecond["items"][0]["input_roles"] = Json::array({"ACTION_TARGET", "OBSERVATION"});
    jsSecond["items"][1]["input_roles"] = Json::array({"OBSERVATION", "ACTION_TARGET"});
    const Outcome first = parse("data_usage", jsFirst, jsIndex);
    const Outcome second = parse("data_usage", jsSecond, jsIndex);
    check(first.m_bOk && second.m_bOk, "两次解析均成功");
    check(sp::dumpJson(linksOf(first)) == sp::dumpJson(linksOf(second)),
          "角色顺序不影响关系输出");
    check(sp::dumpJson(first.m_record.m_jsSubject) == sp::dumpJson(second.m_record.m_jsSubject),
          "主体输出稳定");

    Json jsGapA = trainingRunPayload();
    jsGapA["gaps"] = Json::array({Json{{"field", "beta"}, {"reason", "NOT_RECORDED"}},
                                  Json{{"field", "alpha"}, {"reason", "NOT_RETURNED"}}});
    Json jsGapB = trainingRunPayload();
    jsGapB["gaps"] = Json::array({Json{{"field", "alpha"}, {"reason", "NOT_RETURNED"}},
                                  Json{{"field", "beta"}, {"reason", "NOT_RECORDED"}}});
    const Json jsRunIndex = indexRecord("training_run", "run/source/r1");
    const Outcome gapA = parse("training_run", jsGapA, jsRunIndex);
    const Outcome gapB = parse("training_run", jsGapB, jsRunIndex);
    check(gapA.m_bOk && gapB.m_bOk, "缺口顺序不同的输入均解析成功");
    check(sp::dumpJson(gapsOf(gapA)) == sp::dumpJson(gapsOf(gapB)),
          "缺口按字段排序，顺序不影响输出");
    check(countGaps(gapA) == 2, "不同字段的缺口全部保留");

    Json jsDuplicateGap = trainingRunPayload();
    jsDuplicateGap["gaps"] = Json::array({Json{{"field", "alpha"}, {"reason", "X"}},
                                          Json{{"field", "alpha"}, {"reason", "X"}}});
    const Outcome duplicateGap = parse("training_run", jsDuplicateGap, jsRunIndex);
    check(duplicateGap.m_bOk && countGaps(duplicateGap) == 1, "完全相同的缺口被去重");

    Json jsDuplicateItem = dataUsageCheckpointPayload();
    const Json jsSameItem = usageItem(derivedRef("00000000000000000000000000000001", 6, 0),
                                      "train", {"OBSERVATION"}, 4);
    jsDuplicateItem["items"] = Json::array({jsSameItem, jsSameItem});
    const Outcome duplicateItem = parse("data_usage", jsDuplicateItem, jsIndex);
    check(duplicateItem.m_bOk && countLinks(duplicateItem) == 1,
          "重复成员不产生重复关系");

    const Outcome repeat = parse("data_usage", jsFirst, jsIndex);
    check(sp::dumpJson(linksOf(repeat)) == sp::dumpJson(linksOf(first)),
          "同一输入重复解析输出一致");
    check(sp::dumpJson(gapsOf(repeat)) == sp::dumpJson(gapsOf(first)),
          "同一输入重复解析缺口一致");
}

void testAllValidProjectionsAreRegistryClean() {
    struct Case {
        const char *m_szType;
        Json m_jsPayload;
        Json m_jsIndex;
        const char *m_szSubjectKind;
    };
    const std::string strTimes = "2026-10-14T05:00:20Z";
    std::vector<Case> vCases;
    vCases.push_back({"episode_summary", episodeSummaryVerified(),
                      indexRecord("episode_summary", "e/1"), "episode"});
    vCases.push_back({"training_run", trainingRunPayload(), indexRecord("training_run", "r/1"),
                      "run"});
    vCases.push_back({"checkpoint", checkpointPayload(), indexRecord("checkpoint", "c/1"),
                      "checkpoint"});
    vCases.push_back({"data_usage", dataUsageCheckpointPayload(),
                      indexRecord("data_usage", "u/1"), ""});
    vCases.push_back({"evaluation", evaluationPayload(), indexRecord("evaluation", "v/1"),
                      "evaluation"});
    vCases.push_back(
        {"candidate", candidatePayload("APPROVED"), indexRecord("candidate", "k/1"),
         "candidate"});
    vCases.push_back({"model_release", modelReleasePayload(false, true, true),
                      indexRecord("model_release", "s/1"), "release"});
    vCases.push_back({"model_adaptation", modelAdaptationPayload(),
                      indexRecord("model_adaptation", "a/1"), ""});
    vCases.push_back({"runtime_manifest", runtimeManifestPayload(),
                      indexRecord("runtime_manifest", "t/1"), "runtime"});
    vCases.push_back({"deployment_event", deploymentEventPayload(),
                      eventIndex("deployment_event", "d/1", 1, strTimes), "deployment"});
    vCases.push_back({"runtime_event", runtimeEventPayload("loaded"),
                      eventIndex("runtime_event", "svc/1", 2, strTimes), "service"});
    vCases.push_back({"runtime_event", runtimeEventPayload("ready"),
                      eventIndex("runtime_event", "svc/1", 2, strTimes), "service"});
    for (const Case &entry : vCases) {
        const Outcome outcome = parse(entry.m_szType, entry.m_jsPayload, entry.m_jsIndex);
        check(outcome.m_bOk, std::string(entry.m_szType) + " 合法投影成功：" +
                                 outcome.m_strErrorMessage);
        check(registryClean(outcome), std::string(entry.m_szType) +
                                          " 投影通过注册表与实体引用校验");
        check(countLinks(outcome) <= 100, std::string(entry.m_szType) + " 关系数不超过 100");
        if (entry.m_szSubjectKind[0] == '\0') {
            check(outcome.m_record.m_jsSubject.is_null(),
                  std::string(entry.m_szType) + " 无自身主体");
        } else {
            check(!outcome.m_record.m_jsSubject.is_null() &&
                      outcome.m_record.m_jsSubject.value("kind", std::string()) ==
                          entry.m_szSubjectKind,
                  std::string(entry.m_szType) + " 主体类型正确");
        }
        for (const Json &jsLink : linksOf(outcome)) {
            check(jsLink.contains("scope") && jsLink.at("scope").is_string(),
                  std::string(entry.m_szType) + " 关系带 scope");
            check(jsLink.contains("input_roles") && jsLink.at("input_roles").is_array(),
                  std::string(entry.m_szType) + " 关系带 input_roles");
        }
        for (const Json &jsGap : gapsOf(outcome)) {
            check(jsGap.at("reason").get<std::string>().size() <= 512,
                  std::string(entry.m_szType) + " 缺口原因长度合法");
            check(!jsGap.at("field").get<std::string>().empty(),
                  std::string(entry.m_szType) + " 缺口字段非空");
        }
    }
}

}  // namespace

int main() {
    testIndexContract();
    testEpisodeSummary();
    testTrainingRun();
    testCheckpoint();
    testDataUsageCheckpoint();
    testDataUsageEvaluation();
    testEvaluation();
    testCandidate();
    testModelRelease();
    testModelAdaptation();
    testRuntimeManifest();
    testDeploymentEvent();
    testRuntimeEvent();
    testDeterminism();
    testAllValidProjectionsAreRegistryClean();
    std::cout << "血缘外部解析：" << g_nChecks << " 项检查，失败 " << g_nFailures << " 项\n";
    return g_nFailures == 0 ? 0 : 1;
}
