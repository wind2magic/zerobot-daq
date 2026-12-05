#pragma once

/**
 * @file collection_order_report.h
 * @brief 采集执行单 `reported_done` 生产者声明的纯规则（header-only）。
 *
 * 边界（与 docs/collection-task-management-design.md §4.2/§5.3/§7 对齐）：
 *   - 只校验执行方自报的 attempt/saved/coverage/attempt_ids，以及 append-only 当前
 *     报告的显式替换规则。不读 MetaState/RocksDB/Blob，不鉴权、不提交 Raft 写。
 *   - 声明是生产者事实，不是平台验收：从不替换 registered_attempt_count、delivered、
 *     qualification、assigned_quota、订单状态或设备状态，也不推断成功。
 *   - producer 只是报告来源声明，不是操作员认证；operator_id/robot_id 同样只是声明。
 *   - 同一 producer+record_id 的重放/冲突由调用方的 append-only 事件键裁决；本模块
 *     只负责 current 报告竞争：同 record 同内容视为同一当前报告，异内容冲突；不同
 *     record 必须显式 `supersedes_report_id`，且 event_seq/occurred_at 不得倒退。
 *   - `event_type` 允许 `reported_done`，但本模块只把它当 report-only 声明。
 */

#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <string_view>

#include "common/crypto.h"
#include "common/jsonutil.h"
#include "common/timeutil.h"

namespace sp::engine {

inline constexpr std::uint64_t kCollectionOrderReportMaxCount = 1000000;
inline constexpr std::size_t kCollectionOrderReportMaxAttemptIds = 512;
inline constexpr std::size_t kCollectionOrderReportMaxRecordIdBytes = 256;

inline constexpr char kCollectionOrderReportCoverageComplete[] = "complete";
inline constexpr char kCollectionOrderReportCoveragePartial[] = "partial";
inline constexpr char kCollectionOrderReportCoverageUnknown[] = "unknown";

inline constexpr char kCollectionOrderReportCodeInvalid[] = "invalid_request";
inline constexpr char kCollectionOrderReportCodeInvalidCounts[] = "invalid_report_counts";
inline constexpr char kCollectionOrderReportCodeInvalidCoverage[] =
    "invalid_report_coverage";
inline constexpr char kCollectionOrderReportCodeContentConflict[] = "content_conflict";
inline constexpr char kCollectionOrderReportCodePredecessorConflict[] =
    "predecessor_conflict";
inline constexpr char kCollectionOrderReportCodeReportConflict[] = "report_conflict";

/// 一条已归一化的 reporter 声明；不包含任何平台验收结论。
struct CollectionOrderReportSummary {
    std::uint64_t m_u64ReportedAttemptCount = 0;
    std::uint64_t m_u64ReportedSavedCount = 0;
    std::string m_strCoverage;
    Json m_jsAttemptIds = Json::array();
    /// 空表示不替换 current；非空必须精确等于 current.record_id。
    std::string m_strSupersedesReportId;
};

/// 当前订单上已持久化的报告指针（从 order 记录的投影字段解析）。
struct CollectionOrderReportCurrent {
    std::string m_strRecordId;
    /// event_seq 是 producer 本地序列；替换必须留在同一 producer.component 域内。
    std::string m_strProducerComponent;
    std::uint64_t m_u64EventSeq = 0;
    std::string m_strOccurredAt;
    std::uint64_t m_u64ReportedAttemptCount = 0;
    std::uint64_t m_u64ReportedSavedCount = 0;
    std::string m_strCoverage;
    Json m_jsAttemptIds = Json::array();
};

enum class CollectionOrderReportOutcome {
    kNoCurrent = 0,
    kSameCurrent,
    kSupersede,
    kContentConflict,
    kPredecessorConflict,
    kReportConflict,
};

inline bool isCollectionOrderReportCoverage(const std::string &strCoverage) {
    return strCoverage == kCollectionOrderReportCoverageComplete ||
           strCoverage == kCollectionOrderReportCoveragePartial ||
           strCoverage == kCollectionOrderReportCoverageUnknown;
}

// 新提交的 collector 声明只允许 complete/partial；unknown 只用于缺失/历史投影。
inline bool isCollectionOrderReportDeclaredCoverage(const std::string &strCoverage) {
    return strCoverage == kCollectionOrderReportCoverageComplete ||
           strCoverage == kCollectionOrderReportCoveragePartial;
}

inline bool isCollectionOrderReportRecordId(const std::string &strValue) {
    if (strValue.empty() || strValue.size() > kCollectionOrderReportMaxRecordIdBytes) {
        return false;
    }
    for (unsigned char byValue : strValue) {
        if (byValue < 0x20 || byValue == 0x7F) return false;
    }
    return true;
}

namespace detail {

inline bool readOrderReportUint(const Json &jsValue, std::uint64_t &u64Out) {
    if (jsValue.is_number_unsigned()) {
        u64Out = jsValue.get<std::uint64_t>();
        return true;
    }
    if (jsValue.is_number_integer()) {
        const std::int64_t i64Value = jsValue.get<std::int64_t>();
        if (i64Value < 0) return false;
        u64Out = static_cast<std::uint64_t>(i64Value);
        return true;
    }
    return false;
}

inline bool readOrderReportField(const Json &jsObject, const char *szKey,
                                 std::uint64_t &u64Out) {
    const auto iterField = jsObject.find(szKey);
    return iterField != jsObject.end() && readOrderReportUint(*iterField, u64Out);
}

inline bool isStringArray(const Json &jsValue, std::size_t nMaxEntries,
                          std::set<std::string> *pSetOut = nullptr) {
    if (!jsValue.is_array() || jsValue.size() > nMaxEntries) return false;
    for (const Json &jsItem : jsValue) {
        if (!jsItem.is_string()) return false;
        const std::string strItem = jsItem.get<std::string>();
        if (!isCollectionOrderReportRecordId(strItem)) return false;
        if (pSetOut != nullptr && !pSetOut->insert(strItem).second) return false;
    }
    return true;
}

}  // namespace detail

/// 解析 manifest 中 `reported_done` 事件携带的报告汇总；字段缺失/越界失败关闭。
inline bool parseCollectionOrderReportSummary(const Json &jsEvent,
                                              const std::string &strRecordId,
                                              CollectionOrderReportSummary &out,
                                              std::string &strCode,
                                              std::string &strMessage) {
    strCode = kCollectionOrderReportCodeInvalid;
    strMessage.clear();
    if (!jsEvent.is_object()) {
        strMessage = "执行事件必须是 JSON 对象";
        return false;
    }
    if (!detail::readOrderReportField(jsEvent, "reported_attempt_count",
                                      out.m_u64ReportedAttemptCount) ||
        !detail::readOrderReportField(jsEvent, "reported_saved_count",
                                      out.m_u64ReportedSavedCount) ||
        out.m_u64ReportedSavedCount > out.m_u64ReportedAttemptCount ||
        out.m_u64ReportedAttemptCount > kCollectionOrderReportMaxCount) {
        strCode = kCollectionOrderReportCodeInvalidCounts;
        strMessage =
            "reported_attempt_count/reported_saved_count 必须是 0..max 的整数且 saved<=attempt";
        return false;
    }
    const auto iterCoverage = jsEvent.find("coverage");
    if (iterCoverage == jsEvent.end() || !iterCoverage->is_string()) {
        strCode = kCollectionOrderReportCodeInvalidCoverage;
        strMessage = "coverage 缺失或不是字符串";
        return false;
    }
    out.m_strCoverage = iterCoverage->get<std::string>();
    if (!isCollectionOrderReportDeclaredCoverage(out.m_strCoverage)) {
        strCode = kCollectionOrderReportCodeInvalidCoverage;
        strMessage = "coverage 只支持 complete/partial";
        return false;
    }
    out.m_jsAttemptIds = Json::array();
    const bool bHasAttemptIds = jsEvent.contains("attempt_ids");
    if (bHasAttemptIds) {
        std::set<std::string> setAttemptIds;
        if (!detail::isStringArray(jsEvent["attempt_ids"],
                                   kCollectionOrderReportMaxAttemptIds,
                                   &setAttemptIds)) {
            strMessage = "attempt_ids 必须是唯一、有界的字符串数组";
            return false;
        }
        out.m_jsAttemptIds = jsEvent["attempt_ids"];
        // complete 表示已枚举全部尝试；给了 identity 时长度必须与声明一致。
        // partial/unknown 允许只列出部分 identity，不补造缺失项；未给数组仍合法。
        if (out.m_strCoverage == kCollectionOrderReportCoverageComplete &&
            static_cast<std::uint64_t>(out.m_jsAttemptIds.size()) !=
                out.m_u64ReportedAttemptCount) {
            strCode = kCollectionOrderReportCodeInvalidCounts;
            strMessage =
                "coverage=complete 时 attempt_ids 长度必须等于 reported_attempt_count";
            return false;
        }
    }
    if (jsEvent.contains("supersedes_report_id")) {
        const Json &jsSupersedes = jsEvent["supersedes_report_id"];
        if (!jsSupersedes.is_string()) {
            strCode = kCollectionOrderReportCodePredecessorConflict;
            strMessage = "supersedes_report_id 必须是字符串";
            return false;
        }
        out.m_strSupersedesReportId = jsSupersedes.get<std::string>();
        if (!isCollectionOrderReportRecordId(out.m_strSupersedesReportId) ||
            out.m_strSupersedesReportId == strRecordId) {
            strCode = kCollectionOrderReportCodePredecessorConflict;
            strMessage = "supersedes_report_id 无效或指向自身";
            return false;
        }
    }
    strCode.clear();
    return true;
}

inline Json collectionOrderReportSummaryJson(const CollectionOrderReportSummary &summary) {
    return Json{{"reported_attempt_count", summary.m_u64ReportedAttemptCount},
                {"reported_saved_count", summary.m_u64ReportedSavedCount},
                {"coverage", summary.m_strCoverage},
                {"attempt_ids", summary.m_jsAttemptIds},
                {"supersedes_report_id",
                 summary.m_strSupersedesReportId.empty()
                     ? Json(nullptr)
                     : Json(summary.m_strSupersedesReportId)}};
}

inline std::string collectionOrderReportSummaryDigest(
    const CollectionOrderReportSummary &summary) {
    return sha256Hex(canonicalJson(collectionOrderReportSummaryJson(summary)));
}

/**
 * @brief 已落盘执行事件必须整体绑定同一项目/任务/转移/执行单固定引用。
 *
 * `producer + record_id` 只是稳定的存取身份入口，不是可搬运的令牌：同一身份出现在
 * 另一任务、另一转移或另一执行单时，必须按冲突处理，不能当成本事件的重放，也不能
 * 另外写一条事件去改变第二个执行单的报告投影。只有绑定整体相同且内容摘要一致才可
 * 幂等重放；本函数只比较不可变绑定，不读取数据库、不鉴权。
 */
inline bool isSameCollectionExecutionEventBinding(
    const Json &jsStored, const std::string &strProjectId,
    const std::string &strTaskId, const std::string &strTransferId,
    const Json &jsExecutionOrderRef) {
    if (!jsStored.is_object()) return false;
    return jsStored.value("project_id", Json()) == Json(strProjectId) &&
           jsStored.value("collection_task_id", Json()) == Json(strTaskId) &&
           jsStored.value("transfer_id", Json()) == Json(strTransferId) &&
           jsStored.value("execution_order_ref", Json()) == jsExecutionOrderRef;
}

/// 从 order 记录的 current 投影字段解析；没有 `report_record_id` 时返回 false。
inline bool parseCollectionOrderReportCurrent(const Json &jsOrder,
                                              CollectionOrderReportCurrent &out) {
    if (!jsOrder.is_object()) return false;
    const auto iterRecordId = jsOrder.find("report_record_id");
    if (iterRecordId == jsOrder.end() || iterRecordId->is_null()) return false;
    if (!iterRecordId->is_string()) return false;
    out.m_strRecordId = iterRecordId->get<std::string>();
    if (!isCollectionOrderReportRecordId(out.m_strRecordId)) return false;
    const auto iterProducer = jsOrder.find("report_producer");
    if (iterProducer == jsOrder.end() || !iterProducer->is_object()) return false;
    const auto iterComponent = iterProducer->find("component");
    if (iterComponent == iterProducer->end() || !iterComponent->is_string()) {
        return false;
    }
    out.m_strProducerComponent = iterComponent->get<std::string>();
    if (!isCollectionOrderReportRecordId(out.m_strProducerComponent)) return false;
    if (!detail::readOrderReportField(jsOrder, "report_event_seq", out.m_u64EventSeq)) {
        out.m_u64EventSeq = 0;
    }
    const auto iterOccurredAt = jsOrder.find("reported_at");
    if (iterOccurredAt == jsOrder.end() || !iterOccurredAt->is_string()) return false;
    out.m_strOccurredAt = iterOccurredAt->get<std::string>();
    if (!parseRfc3339(out.m_strOccurredAt).has_value()) return false;
    if (!detail::readOrderReportField(jsOrder, "reported_attempt_count",
                                      out.m_u64ReportedAttemptCount) ||
        !detail::readOrderReportField(jsOrder, "reported_saved_count",
                                      out.m_u64ReportedSavedCount)) {
        return false;
    }
    const auto iterCoverage = jsOrder.find("coverage");
    if (iterCoverage == jsOrder.end() || !iterCoverage->is_string()) return false;
    out.m_strCoverage = iterCoverage->get<std::string>();
    if (!isCollectionOrderReportCoverage(out.m_strCoverage)) return false;
    out.m_jsAttemptIds = Json::array();
    if (jsOrder.contains("report_attempt_ids")) {
        std::set<std::string> setAttemptIds;
        if (!detail::isStringArray(jsOrder["report_attempt_ids"],
                                   kCollectionOrderReportMaxAttemptIds,
                                   &setAttemptIds)) {
            return false;
        }
        out.m_jsAttemptIds = jsOrder["report_attempt_ids"];
    }
    return true;
}

inline bool isSameCollectionOrderReportSummary(
    const CollectionOrderReportSummary &summary,
    const CollectionOrderReportCurrent &current) {
    return summary.m_u64ReportedAttemptCount == current.m_u64ReportedAttemptCount &&
           summary.m_u64ReportedSavedCount == current.m_u64ReportedSavedCount &&
           summary.m_strCoverage == current.m_strCoverage &&
           summary.m_jsAttemptIds == current.m_jsAttemptIds;
}

/**
 * @brief 判定一条已通过 append-only 事件去重的报告应如何对待 current。
 *
 * 调用方仍在事件键上执行“同 producer+record_id 同内容重放/异内容冲突”；本函数只
 * 决定 current 是否可新建、可被显式替换，或必须作为竞争/回退报告拒绝。替换必须
 * 留在当前报告的 producer.component 域内：event_seq 只是 producer 本地序列，不能
 * 用另一个 component 的更大编号证明后继关系。
 */
inline CollectionOrderReportOutcome evaluateCollectionOrderReportSuccession(
    const CollectionOrderReportSummary &summary, const std::string &strRecordId,
    const std::string &strProducerComponent, std::uint64_t u64EventSeq,
    const std::string &strOccurredAt,
    const std::optional<CollectionOrderReportCurrent> &optCurrent) {
    if (!optCurrent.has_value()) {
        return summary.m_strSupersedesReportId.empty()
            ? CollectionOrderReportOutcome::kNoCurrent
            : CollectionOrderReportOutcome::kPredecessorConflict;
    }
    // event_seq 只在 producer 本地单调；跨 component 的替换没有可比序列，而且
    // 一个订单只允许一个报告 producer 域。这里先于 record/seq 判定 fail-closed。
    if (strProducerComponent != optCurrent->m_strProducerComponent) {
        return CollectionOrderReportOutcome::kPredecessorConflict;
    }
    if (strRecordId == optCurrent->m_strRecordId) {
        return isSameCollectionOrderReportSummary(summary, *optCurrent)
            ? CollectionOrderReportOutcome::kSameCurrent
            : CollectionOrderReportOutcome::kContentConflict;
    }
    if (summary.m_strSupersedesReportId.empty()) {
        // 竞争 current 却没有声明替换对象：这是报告竞争，不是 predecessor 写错。
        return CollectionOrderReportOutcome::kReportConflict;
    }
    if (summary.m_strSupersedesReportId != optCurrent->m_strRecordId) {
        return CollectionOrderReportOutcome::kPredecessorConflict;
    }
    if (u64EventSeq <= optCurrent->m_u64EventSeq) {
        return CollectionOrderReportOutcome::kReportConflict;
    }
    const auto optNewTime = parseRfc3339(strOccurredAt);
    const auto optCurrentTime = parseRfc3339(optCurrent->m_strOccurredAt);
    if (!optNewTime.has_value() || !optCurrentTime.has_value() ||
        *optNewTime < *optCurrentTime) {
        return CollectionOrderReportOutcome::kReportConflict;
    }
    return CollectionOrderReportOutcome::kSupersede;
}

}  // namespace sp::engine
