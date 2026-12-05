/**
 * @file collection_order_report_unit.cpp
 * @brief 采集执行单 `reported_done` 生产者声明的纯规则单测
 *        （header-only，无数据库/网络/时钟）。
 *
 * 覆盖：
 *   - saved <= total、attempt 非负（允许真实 0/0 complete）、coverage 仅
 *     complete/partial，历史投影仍可读 unknown；
 *   - attempt_ids 唯一/有界，supersedes 不得指向自身；
 *   - current 报告同 record 同内容不变、异内容冲突；
 *   - 竞争 current 必须显式 supersedes，且 event_seq/occurred_at 不得倒退。
 */

#include <cstdint>
#include <iostream>
#include <optional>
#include <string>

#include "common/jsonutil.h"
#include "engine/collection_order_report.h"

namespace {

using sp::Json;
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

Json reportEvent(const std::string &strRecordId = "order/report/1") {
    return Json{{"record_id", strRecordId},
                {"event_seq", 2},
                {"occurred_at", "2026-10-16T06:00:00Z"},
                {"reported_attempt_count", 4},
                {"reported_saved_count", 3},
                {"coverage", "complete"},
                {"attempt_ids",
                 Json::array({"robot_007/batch/attempt-000001",
                              "robot_007/batch/attempt-000002",
                              "robot_007/batch/attempt-000003",
                              "robot_007/batch/attempt-000004"})}};
}

CollectionOrderReportCurrent current(const std::string &strRecordId,
                                     std::uint64_t u64Seq,
                                     const std::string &strOccurredAt,
                                     std::uint64_t u64Total = 4,
                                     std::uint64_t u64Saved = 3,
                                     const std::string &strCoverage = "complete",
                                     const std::string &strComponent =
                                         "robot-one/recorder") {
    CollectionOrderReportCurrent value;
    value.m_strRecordId = strRecordId;
    value.m_strProducerComponent = strComponent;
    value.m_u64EventSeq = u64Seq;
    value.m_strOccurredAt = strOccurredAt;
    value.m_u64ReportedAttemptCount = u64Total;
    value.m_u64ReportedSavedCount = u64Saved;
    value.m_strCoverage = strCoverage;
    value.m_jsAttemptIds = reportEvent()["attempt_ids"];
    return value;
}

bool parseEvent(const Json &jsEvent, CollectionOrderReportSummary &out,
                std::string &strCode, std::string &strMessage) {
    return parseCollectionOrderReportSummary(jsEvent, "order/report/1", out, strCode,
                                             strMessage);
}

CollectionOrderReportOutcome evaluate(
    const CollectionOrderReportSummary &summary, const std::string &strRecordId,
    std::uint64_t u64EventSeq, const std::string &strOccurredAt,
    const std::optional<CollectionOrderReportCurrent> &optCurrent,
    const std::string &strComponent = "robot-one/recorder") {
    return evaluateCollectionOrderReportSuccession(
        summary, strRecordId, strComponent, u64EventSeq, strOccurredAt, optCurrent);
}

void testParseValidSummary() {
    CollectionOrderReportSummary summary;
    std::string strCode;
    std::string strMessage;
    check(parseEvent(reportEvent(), summary, strCode, strMessage),
          "合法 reported_done 汇总可解析");
    check(summary.m_u64ReportedAttemptCount == 4 &&
              summary.m_u64ReportedSavedCount == 3 &&
              summary.m_strCoverage == kCollectionOrderReportCoverageComplete &&
              summary.m_jsAttemptIds.size() == 4,
          "汇总字段归一化正确");
    check(!collectionOrderReportSummaryDigest(summary).empty(),
          "汇总有稳定摘要");

    // 0/0 complete 是合法的“本轮没有任何尝试”报告：不补造 attempt_ids，
    // 也不能把 0 当成缺失/未知。
    Json jsZero = reportEvent();
    jsZero["reported_attempt_count"] = 0;
    jsZero["reported_saved_count"] = 0;
    jsZero.erase("attempt_ids");
    check(parseEvent(jsZero, summary, strCode, strMessage),
          "0/0 complete 报告合法");
    check(summary.m_u64ReportedAttemptCount == 0 &&
              summary.m_u64ReportedSavedCount == 0 &&
              summary.m_strCoverage == kCollectionOrderReportCoverageComplete &&
              summary.m_jsAttemptIds.empty(),
          "0/0 complete 保留零值与缺失 identity");

    Json jsZeroIds = jsZero;
    jsZeroIds["attempt_ids"] = Json::array();
    check(parseEvent(jsZeroIds, summary, strCode, strMessage) &&
              summary.m_jsAttemptIds.empty(),
          "0/0 complete 的空 attempt_ids 与声明一致");

    // partial 只枚举部分 identity 合法，不要求长度等于总数。
    Json jsPartial = reportEvent();
    jsPartial["coverage"] = "partial";
    jsPartial["attempt_ids"] = Json::array({"a", "b"});
    check(parseEvent(jsPartial, summary, strCode, strMessage) &&
              summary.m_jsAttemptIds.size() == 2,
          "partial 允许只列出部分 attempt_ids");
}

void testRejectedSummaries() {
    CollectionOrderReportSummary summary;
    std::string strCode;
    std::string strMessage;

    Json jsSavedTooLarge = reportEvent();
    jsSavedTooLarge["reported_saved_count"] = 5;
    check(!parseEvent(jsSavedTooLarge, summary, strCode, strMessage) &&
              strCode == kCollectionOrderReportCodeInvalidCounts,
          "saved > total 被拒绝");

    Json jsNegativeAttempts = reportEvent();
    jsNegativeAttempts["reported_attempt_count"] = -1;
    jsNegativeAttempts["reported_saved_count"] = 0;
    check(!parseEvent(jsNegativeAttempts, summary, strCode, strMessage) &&
              strCode == kCollectionOrderReportCodeInvalidCounts,
          "负 attempt 被拒绝");

    Json jsFloatAttempts = reportEvent();
    jsFloatAttempts["reported_attempt_count"] = 3.5;
    check(!parseEvent(jsFloatAttempts, summary, strCode, strMessage) &&
              strCode == kCollectionOrderReportCodeInvalidCounts,
          "非整数 attempt 被拒绝");

    Json jsOverMax = reportEvent();
    jsOverMax["reported_attempt_count"] =
        static_cast<std::uint64_t>(kCollectionOrderReportMaxCount) + 1;
    jsOverMax["reported_saved_count"] = 0;
    check(!parseEvent(jsOverMax, summary, strCode, strMessage) &&
              strCode == kCollectionOrderReportCodeInvalidCounts,
          "超过上限的 attempt 被拒绝");

    Json jsBadCoverage = reportEvent();
    jsBadCoverage["coverage"] = "whole_episode";
    check(!parseEvent(jsBadCoverage, summary, strCode, strMessage) &&
              strCode == kCollectionOrderReportCodeInvalidCoverage,
          "coverage 非枚举被拒绝");

    // unknown 只保留给缺失/历史投影；新报告不能把未知冒充为声明。
    Json jsUnknown = reportEvent();
    jsUnknown["coverage"] = "unknown";
    check(!parseEvent(jsUnknown, summary, strCode, strMessage) &&
              strCode == kCollectionOrderReportCodeInvalidCoverage,
          "新报告的 coverage=unknown 被拒绝");

    Json jsDuplicateIds = reportEvent();
    jsDuplicateIds["attempt_ids"] = Json::array({"a", "a"});
    check(!parseEvent(jsDuplicateIds, summary, strCode, strMessage),
          "attempt_ids 重复被拒绝");

    Json jsCompleteLengthMismatch = reportEvent();
    jsCompleteLengthMismatch["attempt_ids"] = Json::array({"a", "b"});
    check(!parseEvent(jsCompleteLengthMismatch, summary, strCode, strMessage) &&
              strCode == kCollectionOrderReportCodeInvalidCounts,
          "complete 的 attempt_ids 长度必须等于 reported_attempt_count");

    Json jsZeroLengthMismatch = reportEvent();
    jsZeroLengthMismatch["reported_attempt_count"] = 0;
    jsZeroLengthMismatch["reported_saved_count"] = 0;
    jsZeroLengthMismatch["attempt_ids"] = Json::array({"a"});
    check(!parseEvent(jsZeroLengthMismatch, summary, strCode, strMessage) &&
              strCode == kCollectionOrderReportCodeInvalidCounts,
          "0/0 complete 不能带非空 attempt_ids");

    Json jsSelfSupersede = reportEvent();
    jsSelfSupersede["supersedes_report_id"] = "order/report/1";
    check(!parseEvent(jsSelfSupersede, summary, strCode, strMessage) &&
              strCode == kCollectionOrderReportCodePredecessorConflict,
          "supersedes 不能指向自身 record_id");
}

void testSuccession() {
    CollectionOrderReportSummary summary;
    std::string strCode;
    std::string strMessage;
    check(parseEvent(reportEvent(), summary, strCode, strMessage),
          "替换测试输入可解析");

    check(evaluate(summary, "order/report/1", 2,
                                                  "2026-10-16T06:00:00Z",
                                                  std::nullopt) ==
              CollectionOrderReportOutcome::kNoCurrent,
          "无 current 的首条报告可新建");

    const auto optCurrent = current("order/report/0", 1, "2026-10-16T05:00:00Z");
    check(evaluate(summary, "order/report/1", 2,
                                                  "2026-10-16T06:00:00Z",
                                                  optCurrent) ==
              CollectionOrderReportOutcome::kReportConflict,
          "竞争 current 未显式 supersedes 返回 report_conflict");

    Json jsWrongPredecessor = reportEvent("order/report/1");
    jsWrongPredecessor["supersedes_report_id"] = "order/report/9";
    check(parseEvent(jsWrongPredecessor, summary, strCode, strMessage),
          "错误 predecessor 输入可解析");
    check(evaluate(summary, "order/report/1", 2,
                                                  "2026-10-16T06:00:00Z",
                                                  optCurrent) ==
              CollectionOrderReportOutcome::kPredecessorConflict,
          "supersedes 指向非当前报告返回 predecessor_conflict");

    Json jsSupersede = reportEvent("order/report/1");
    jsSupersede["supersedes_report_id"] = "order/report/0";
    check(parseEvent(jsSupersede, summary, strCode, strMessage),
          "显式替换输入可解析");
    check(evaluate(summary, "order/report/1", 2,
                                                  "2026-10-16T06:00:00Z",
                                                  optCurrent) ==
              CollectionOrderReportOutcome::kSupersede,
          "显式 supersedes 且版本前进可替换");

    // event_seq 是 producer 本地序列；跨 component 不能借更大的编号声明后继。
    check(evaluate(summary, "order/report/1", 2,
                                                  "2026-10-16T06:00:00Z",
                                                  optCurrent,
                                                  "robot-two/recorder") ==
              CollectionOrderReportOutcome::kPredecessorConflict,
          "跨 component 的 supersedes 返回 predecessor_conflict");

    check(evaluate(summary, "order/report/1", 1,
                                                  "2026-10-16T06:00:00Z",
                                                  optCurrent) ==
              CollectionOrderReportOutcome::kReportConflict,
          "event_seq 不前进返回 report_conflict");

    check(evaluate(summary, "order/report/1", 2,
                                                  "2026-10-16T04:59:59Z",
                                                  optCurrent) ==
              CollectionOrderReportOutcome::kReportConflict,
          "occurred_at 倒退返回 report_conflict");

    const auto optSameCurrent = current("order/report/1", 2, "2026-10-16T06:00:00Z");
    check(evaluate(summary, "order/report/1", 2,
                                                  "2026-10-16T06:00:00Z",
                                                  optSameCurrent) ==
              CollectionOrderReportOutcome::kSameCurrent,
          "同 record 同内容不替换 current");

    CollectionOrderReportSummary sameSummary;
    check(parseEvent(reportEvent("order/report/1"), sameSummary, strCode,
                     strMessage),
          "同 identity 重放输入可解析");
    check(evaluate(sameSummary, "order/report/1", 2,
                                                  "2026-10-16T06:00:00Z",
                                                  optSameCurrent,
                                                  "robot-two/recorder") ==
              CollectionOrderReportOutcome::kPredecessorConflict,
          "另一 component 不能认领同 record 的 current");

    CollectionOrderReportSummary changed = summary;
    changed.m_u64ReportedSavedCount = 2;
    check(evaluate(changed, "order/report/1", 2,
                                                  "2026-10-16T06:00:00Z",
                                                  optSameCurrent) ==
              CollectionOrderReportOutcome::kContentConflict,
          "同 record 异内容冲突");

    CollectionOrderReportSummary orphan = summary;
    orphan.m_strSupersedesReportId = "order/report/9";
    check(evaluate(orphan, "order/report/1", 2,
                                                  "2026-10-16T06:00:00Z",
                                                  std::nullopt) ==
              CollectionOrderReportOutcome::kPredecessorConflict,
          "无 current 的显式 supersedes 返回 predecessor_conflict");
}

void testEventBindingIdentity() {
    const std::string strProject = "project-1";
    const std::string strTask = "ct-task-1";
    const std::string strTransfer = "transfer-1";
    const Json jsOrderRef = {{"execution_order_id", "order-1"},
                             {"revision", 1},
                             {"sha256", std::string(64, 'a')}};
    const Json jsStored = {{"project_id", strProject},
                           {"collection_task_id", strTask},
                           {"transfer_id", strTransfer},
                           {"execution_order_ref", jsOrderRef}};
    check(isSameCollectionExecutionEventBinding(jsStored, strProject, strTask,
                                                strTransfer, jsOrderRef),
          "同项目/任务/转移/执行单绑定可幂等重放");
    check(!isSameCollectionExecutionEventBinding(jsStored, strProject, strTask,
                                                 "transfer-2", jsOrderRef),
          "同一 record_id 换转移必须冲突");
    check(!isSameCollectionExecutionEventBinding(jsStored, strProject, "ct-task-2",
                                                 strTransfer, jsOrderRef),
          "同一 record_id 换任务必须冲突");
    Json jsOtherOrderRef = jsOrderRef;
    jsOtherOrderRef["sha256"] = std::string(64, 'b');
    check(!isSameCollectionExecutionEventBinding(jsStored, strProject, strTask,
                                                 strTransfer, jsOtherOrderRef),
          "同一 record_id 换执行单固定引用必须冲突");
    check(!isSameCollectionExecutionEventBinding(jsStored, "project-2", strTask,
                                                 strTransfer, jsOrderRef),
          "同一 record_id 换项目必须冲突");
    check(!isSameCollectionExecutionEventBinding(Json(), strProject, strTask,
                                                 strTransfer, jsOrderRef),
          "缺失事件绑定时失败关闭");
}

void testOrderCurrentShape() {
    const Json jsOrder = {
        {"report_record_id", "order/report/1"},
        {"report_producer",
         {{"component", "robot-one/recorder"}, {"version", "1"}}},
        {"report_event_seq", 2},
        {"reported_at", "2026-10-16T06:00:00Z"},
        {"reported_attempt_count", 4},
        {"reported_saved_count", 3},
        {"coverage", "partial"},
        {"report_attempt_ids", Json::array({"a", "b"})}};
    CollectionOrderReportCurrent currentValue;
    check(parseCollectionOrderReportCurrent(jsOrder, currentValue),
          "合法 order report 投影可解析");
    check(currentValue.m_strRecordId == "order/report/1" &&
              currentValue.m_strProducerComponent == "robot-one/recorder" &&
              currentValue.m_u64EventSeq == 2 &&
              currentValue.m_strCoverage == kCollectionOrderReportCoveragePartial,
          "order report 投影字段正确");

    const Json jsZeroOrder = {
        {"report_record_id", "order/report/zero"},
        {"report_producer",
         {{"component", "robot-one/recorder"}, {"version", "1"}}},
        {"report_event_seq", 2},
        {"reported_at", "2026-10-16T06:00:00Z"},
        {"reported_attempt_count", 0},
        {"reported_saved_count", 0},
        {"coverage", "complete"},
        {"report_attempt_ids", Json::array()}};
    check(parseCollectionOrderReportCurrent(jsZeroOrder, currentValue),
          "0/0 complete 投影可解析");
    check(currentValue.m_u64ReportedAttemptCount == 0 &&
              currentValue.m_u64ReportedSavedCount == 0 &&
              currentValue.m_strCoverage == kCollectionOrderReportCoverageComplete &&
              currentValue.m_jsAttemptIds.empty(),
          "0/0 complete 与缺失/unknown 投影是不同状态");

    // unknown 是缺失/历史投影的合法值，必须仍可读取，不能与 0/0 complete 混淆。
    Json jsUnknownOrder = jsOrder;
    jsUnknownOrder["coverage"] = "unknown";
    check(parseCollectionOrderReportCurrent(jsUnknownOrder, currentValue) &&
              currentValue.m_strCoverage == kCollectionOrderReportCoverageUnknown,
          "历史 unknown 投影仍可读取");

    Json jsNoReport = jsOrder;
    jsNoReport.erase("report_record_id");
    check(!parseCollectionOrderReportCurrent(jsNoReport, currentValue),
          "无 report_record_id 表示没有签名报告");

    Json jsNoProducer = jsOrder;
    jsNoProducer.erase("report_producer");
    check(!parseCollectionOrderReportCurrent(jsNoProducer, currentValue),
          "缺 report_producer 的 current 失败关闭");
}

}  // namespace

int main() {
    testParseValidSummary();
    testRejectedSummaries();
    testSuccession();
    testEventBindingIdentity();
    testOrderCurrentShape();
    if (g_nFailures != 0) {
        std::cerr << g_nFailures << "/" << g_nChecks << " checks failed\n";
        return 1;
    }
    std::cout << "collection_order_report_unit: " << g_nChecks << " checks passed\n";
    return 0;
}
