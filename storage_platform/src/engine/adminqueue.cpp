/**
 * @file adminqueue.cpp
 * @brief 离线管理队列的诊断报告与失败条目确认处置（ack）。
 *
 * 约束：
 *   - 两条路径都要与服务争同一把实例锁（instance.lock），节点必须停机。
 *   - 先判现场再打开：数据目录或 raft/ 库缺任一即报未完成，不建目录、不建库。
 *   - 报告中的标识一律脱敏：长度 >= 32 的连续十六进制串折叠为 <redacted>，目标只露种类。
 *   - 只允许确认 blocked / anomaly 条目；已施加成功的条目拒绝被确认为失败。
 *   - ack 在同一 sync WriteBatch 内写归档、删条目、删诊断；任一步失败即不改动任何键。
 *   - 重复 ack 幂等：归档存在且 admin_op_id 相符时返回成功且不写键。
 */

#include "engine/adminqueue.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "common/fsutil.h"
#include "engine/keycodec.h"
#include "engine/metastate.h"
#include "engine/raftlog.h"

namespace sp {
namespace engine {
namespace {

namespace fs = std::filesystem;

// 单次扫描的条目上限：队列是启动期一次性消费的待办，正常规模为个位数。
// 该上限只用于锁死异常现场（人为灌入海量条目）的扫描成本，不是分页。
constexpr int kMaxQueueEntries = 100000;

int64_t currentTimeMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// 确认处置的操作者（OS 用户）：与 bootstrap-audit.jsonl 同口径，只作留痕，不是鉴权。
std::string currentOperator() {
    const char *szOper = std::getenv("USER");
    if (szOper == nullptr) {
        szOper = std::getenv("LOGNAME");
    }
    return szOper == nullptr ? std::string("unknown") : std::string(szOper);
}

bool isHexDigit(char cChar) {
    return (cChar >= '0' && cChar <= '9') || (cChar >= 'a' && cChar <= 'f') ||
           (cChar >= 'A' && cChar <= 'F');
}

// 脱敏：把长度 >= 32 的连续十六进制串替换为 <redacted>（§10.2）。
//
// - 资源 ID（32 位）与令牌摘要（64 位）都落在这个形态里；含中文或字母的文案不受影响。
// - 诊断与归档只输出按 op 白名单派生的目标，再加这层兜底。
// - 命令原文与凭据正文不进报告。
std::string redactHexRuns(const std::string &strIn, bool *pbRedacted) {
    std::string strOut;
    size_t nIndex = 0;
    while (nIndex < strIn.size()) {
        if (!isHexDigit(strIn[nIndex])) {
            strOut.push_back(strIn[nIndex]);
            ++nIndex;
            continue;
        }
        size_t nEnd = nIndex;
        while (nEnd < strIn.size() && isHexDigit(strIn[nEnd])) {
            ++nEnd;
        }
        if (nEnd - nIndex >= 32) {
            strOut += "<redacted>";
            if (pbRedacted != nullptr) {
                *pbRedacted = true;
            }
        } else {
            strOut.append(strIn, nIndex, nEnd - nIndex);
        }
        nIndex = nEnd;
    }
    return strOut;
}

// - 目标种类（user/project/token/feature/op）：只暴露种类，不暴露标识值。
std::string targetKind(const std::string &strTarget) {
    const size_t nColon = strTarget.find(':');
    return nColon == std::string::npos ? std::string() : strTarget.substr(0, nColon);
}

// - 队列载荷中诊断面需要的字段：去重键、动作与入队时刻；不改动业务字段。
struct QueueCommandView {
    bool m_bParsed = false;
    std::string m_strAdminOpId;
    std::string m_strOp;
    int64_t m_i64EnqueuedAtMs = 0;
};

QueueCommandView parseQueueCommand(const std::string &strPayload) {
    QueueCommandView view;
    try {
        const Json jsCommand = parseJsonStrict(strPayload, "admin queue entry");
        if (!jsCommand.is_object()) {
            return view;
        }
        view.m_bParsed = true;
        view.m_strAdminOpId = jsCommand.value("admin_op_id", std::string());
        view.m_strOp = jsCommand.value("op", std::string());
        view.m_i64EnqueuedAtMs = jsCommand.value("now_ms", int64_t{0});
    } catch (const std::exception &) {
        // - 条目不可解析时视图保持空，调用方按"无法判定"处理，不推断成功。
    }
    return view;
}

// - 本节点消费器落盘的失败诊断（raftlog.h 的键布局）。
struct QueueStatusView {
    bool m_bParsed = false;
    std::string m_strAdminOpId;
    std::string m_strAction;
    std::string m_strTarget;
    std::string m_strState;
    std::string m_strCode;
    std::string m_strMessage;
    int64_t m_i64Attempts = 0;
    int64_t m_i64FirstSeenMs = 0;
    int64_t m_i64UpdatedAtMs = 0;
};

QueueStatusView parseQueueStatus(const std::string &strPayload) {
    QueueStatusView view;
    try {
        const Json jsStatus = parseJsonStrict(strPayload, "admin queue status");
        if (!jsStatus.is_object()) {
            return view;
        }
        view.m_bParsed = true;
        view.m_strAdminOpId = jsStatus.value("admin_op_id", std::string());
        view.m_strAction = jsStatus.value("action", std::string());
        view.m_strTarget = jsStatus.value("target", std::string());
        view.m_strState = jsStatus.value("state", std::string());
        view.m_strCode = jsStatus.value("code", std::string());
        view.m_strMessage = jsStatus.value("message", std::string());
        view.m_i64Attempts = jsStatus.value("attempts", int64_t{0});
        view.m_i64FirstSeenMs = jsStatus.value("first_seen_ms", int64_t{0});
        view.m_i64UpdatedAtMs = jsStatus.value("updated_at_ms", int64_t{0});
    } catch (const std::exception &) {
        // - 诊断不可解析：调用方不得据此处置，因为无法确认"当前仍是该失败条目"。
    }
    return view;
}

// 状态机首结果缓存（adminop/<id>）的只读探测：判断该命令是否已施加成功。
//
// - 探测不可用（meta/ 缺失、只读打开失败、值损坏）一律报未施加。
// - 报未施加不会让条目变成可确认的失败；准入判定仍以诊断键为准。
class AppliedProbe {
public:
    explicit AppliedProbe(const Config &config) {
        const fs::path pathMeta = config.m_pathRoot / "meta";
        std::error_code resEc;
        if (!fs::is_directory(pathMeta, resEc)) {
            return;
        }
        try {
            m_upState = std::make_unique<MetaState>(config, config.m_strNodeId);
            m_upState->openReadOnly();
            m_bAvailable = true;
        } catch (const std::exception &) {
            m_upState.reset();
            m_bAvailable = false;
        }
    }

    bool available() const { return m_bAvailable; }

    // 成功首结果存在时返回 true，并经 *pi64AppliedAtMs 给出该记录的时刻。
    //
    // - 时刻取命令携带的 now_ms；apply 不读时钟。
    // - 失败首结果不算"已施加成功"。
    bool isApplied(const std::string &strAdminOpId, int64_t *pi64AppliedAtMs) const {
        if (!m_bAvailable || m_upState == nullptr || strAdminOpId.empty()) {
            return false;
        }
        try {
            const auto optRaw =
                m_upState->getGeneric(MetaState::cfMeta(), keyAdminOp(strAdminOpId));
            if (!optRaw.has_value()) {
                return false;
            }
            const Json jsRecord = parseJsonStrict(*optRaw, "adminop");
            if (!jsRecord.is_object()) {
                return false;
            }
            const Json jsResult = jsRecord.value("result", Json::object());
            if (!jsResult.is_object() || !jsResult.value("ok", false)) {
                return false;
            }
            if (pi64AppliedAtMs != nullptr) {
                *pi64AppliedAtMs = jsRecord.value("created_at_ms", int64_t{0});
            }
            return true;
        } catch (const std::exception &) {
            return false;
        }
    }

private:
    std::unique_ptr<MetaState> m_upState;
    bool m_bAvailable = false;
};

// - 报告 entry 的公共形状：诊断族、归档族与队列条目三者共用。
Json buildEntryJson(uint64_t u64Seq, const std::string &strAdminOpId, const std::string &strOp,
                    const std::string &strState, const std::string &strCode,
                    const std::string &strMessage, const std::string &strTarget,
                    int64_t i64EnqueuedAtMs, int64_t i64AppliedAtMs, int64_t i64FirstSeenMs,
                    int64_t i64UpdatedAtMs, int64_t i64AckedAtMs, const std::string &strAckedBy,
                    bool bHeadBlocked, bool bRedacted) {
    Json jsEntry = {{"seq", u64Seq},
                    {"admin_op_id", strAdminOpId},
                    {"op", strOp},
                    {"state", strState},
                    {"code", strCode},
                    {"message", strMessage},
                    {"target", strTarget},
                    {"target_kind", targetKind(strTarget)},
                    {"enqueued_at_ms", i64EnqueuedAtMs > 0 ? Json(i64EnqueuedAtMs) : Json(nullptr)},
                    {"applied_at_ms", i64AppliedAtMs > 0 ? Json(i64AppliedAtMs) : Json(nullptr)},
                    {"first_seen_ms", i64FirstSeenMs > 0 ? Json(i64FirstSeenMs) : Json(nullptr)},
                    {"updated_at_ms", i64UpdatedAtMs > 0 ? Json(i64UpdatedAtMs) : Json(nullptr)},
                    {"acked_at_ms", i64AckedAtMs > 0 ? Json(i64AckedAtMs) : Json(nullptr)},
                    {"acked_by", strAckedBy.empty() ? Json(nullptr) : Json(strAckedBy)},
                    {"head_blocked", bHeadBlocked},
                    {"redacted", bRedacted}};
    return jsEntry;
}

// - 数据目录与 Raft 库的存在性检查：离线入口在任何写入之前先判现场。
// - 与 rebuild-snapshot、audit-manifests 同一约定：缺什么就报未完成，不先建库再给结论。
bool checkOfflineRoot(const Config &config, std::string *pstrError) {
    std::error_code resEc;
    if (!fs::is_directory(config.m_pathRoot, resEc)) {
        *pstrError = "数据目录不存在（离线入口不创建）: " + config.m_pathRoot.string();
        return false;
    }
    if (!fs::is_directory(config.m_pathRoot / "raft", resEc)) {
        *pstrError = "本节点 Raft 库目录不存在（离线入口不创建）: " +
                     (config.m_pathRoot / "raft").string();
        return false;
    }
    return true;
}

}  // namespace

AdminQueueInspection inspectOfflineAdminQueue(const Config &config,
                                              const std::vector<std::string> &vStates) {
    AdminQueueInspection result;
    // - 报告骨架先落地：所有"未完成"路径（缺目录、缺库、锁被占、打开失败）返回同一形状，
    // 调用方（--json）不必按退出码猜字段是否存在。
    result.m_jsReport = {
        {"format", 1},
        {"node_id", config.m_strNodeId},
        {"instance_lock_held", false},
        {"applied_detection", "unavailable"},
        {"filter", vStates},
        {"entries", Json::array()},
        {"counts", {{"total", 0}, {"pending", 0}, {"applied", 0}, {"failed", 0}, {"blocked", 0},
                    {"acked", 0}}},
        {"head_blocked_seq", nullptr},
        {"orphan_diagnostics", 0},
        {"target_redaction", "hex_runs-><redacted>"}};
    const auto fnFinish = [&result]() {
        result.m_jsReport["overall"] = {
            {"status", result.m_nExitCode == 0 ? "complete" : "incomplete"},
            {"exit_code", result.m_nExitCode},
            {"reason", result.m_strError}};
        return result;
    };

    // - 数据目录或 Raft 库缺失 → 未完成（退出码 1），不创建任何东西。
    if (!checkOfflineRoot(config, &result.m_strError)) {
        result.m_jsReport["entries"] = Json::array();
        result.m_jsReport["counts"] = {{"total", 0}};
        result.m_jsReport["head_blocked_seq"] = nullptr;
        return fnFinish();
    }

    // - 与服务同一把实例锁：运行中诊断会读到写了一半的键空间、也会与服务争 RocksDB。
    std::unique_ptr<InstanceLock> upLock;
    try {
        upLock = std::make_unique<InstanceLock>(config.m_pathRoot / "instance.lock");
    } catch (const std::exception &errorLock) {
        result.m_strError = std::string("未取得实例锁（节点应处于停机状态）: ") + errorLock.what();
        result.m_nExitCode = 2;
        result.m_jsReport["entries"] = Json::array();
        result.m_jsReport["counts"] = {{"total", 0}};
        result.m_jsReport["head_blocked_seq"] = nullptr;
        return fnFinish();
    }
    result.m_bLockHeld = true;
    result.m_jsReport["instance_lock_held"] = true;

    // - 只读打开本节点 Raft 库：不建目录、不建 CF、不写键。
    std::unique_ptr<RaftLog> upRaft;
    try {
        upRaft = std::make_unique<RaftLog>(config, config.m_strNodeId);
        upRaft->openReadOnly();
    } catch (const std::exception &errorOpen) {
        result.m_strError = std::string("本节点 Raft 库只读打开失败: ") + errorOpen.what();
        return fnFinish();
    }

    std::map<uint64_t, std::string> mapQueue;
    std::map<uint64_t, std::string> mapStatus;
    std::map<uint64_t, std::string> mapArchive;
    try {
        for (const auto &[u64Seq, strPayload] : upRaft->listAdminQueueEntries(kMaxQueueEntries)) {
            mapQueue[u64Seq] = strPayload;
        }
        for (const auto &[u64Seq, strPayload] : upRaft->listAdminQueueStatuses(kMaxQueueEntries)) {
            mapStatus[u64Seq] = strPayload;
        }
        for (const auto &[u64Seq, strPayload] : upRaft->listAdminQueueArchives(kMaxQueueEntries)) {
            mapArchive[u64Seq] = strPayload;
        }
    } catch (const std::exception &errorScan) {
        result.m_strError = std::string("队列键族扫描失败: ") + errorScan.what();
        return fnFinish();
    }
    upRaft->close();

    // - 带状态过滤时只返回匹配条目；集合外的取值不匹配任何条目，不退化为全量。
    std::set<std::string> setStates(vStates.begin(), vStates.end());

    // - 首结果探测是可选增强：状态机不可读时只报队列态，不改变退出码。
    const AppliedProbe probe(config);
    result.m_bAppliedDetection = probe.available();

    std::set<uint64_t> setSeqs;
    for (const auto &[u64Seq, strPayload] : mapQueue) {
        setSeqs.insert(u64Seq);
    }
    for (const auto &[u64Seq, strPayload] : mapArchive) {
        setSeqs.insert(u64Seq);  // 已确认处置的归档，跨重启保留
    }
    uint64_t u64HeadBlockedSeq = 0;
    uint64_t u64OrphanStatuses = 0;
    std::map<std::string, uint64_t> mapCounts = {{"total", 0},   {"pending", 0}, {"applied", 0},
                                                 {"failed", 0},  {"blocked", 0}, {"acked", 0}};

    // - 队首阻塞项：消费器按序遇到第一条 blocked/failed 就停下，它就是最小的阻塞序号。
    // - 后续条目全部被它挡住，不越过该序号。
    for (const uint64_t u64Seq : setSeqs) {
        const auto iterQueue = mapQueue.find(u64Seq);
        if (iterQueue == mapQueue.end()) {
            continue;
        }
        const auto iterStatus = mapStatus.find(u64Seq);
        if (iterStatus == mapStatus.end()) {
            continue;
        }
        const QueueStatusView status = parseQueueStatus(iterStatus->second);
        if (status.m_bParsed && (status.m_strState == "blocked" || status.m_strState == "anomaly")) {
            if (u64HeadBlockedSeq == 0 || u64Seq < u64HeadBlockedSeq) {
                u64HeadBlockedSeq = u64Seq;
            }
        }
    }
    for (const auto &[u64Seq, strPayload] : mapStatus) {
        if (mapQueue.find(u64Seq) == mapQueue.end() && mapArchive.find(u64Seq) == mapArchive.end()) {
            ++u64OrphanStatuses;
        }
    }

    Json jsEntries = Json::array();
    for (const uint64_t u64Seq : setSeqs) {
        const auto iterQueue = mapQueue.find(u64Seq);
        const auto iterArchive = mapArchive.find(u64Seq);
        std::string strState;
        std::string strAdminOpId;
        std::string strOp;
        std::string strCode;
        std::string strMessage;
        std::string strTarget;
        int64_t i64EnqueuedAtMs = 0;
        int64_t i64AppliedAtMs = 0;
        int64_t i64FirstSeenMs = 0;
        int64_t i64UpdatedAtMs = 0;
        int64_t i64AckedAtMs = 0;
        std::string strAckedBy;
        if (iterQueue != mapQueue.end()) {
            const QueueCommandView command = parseQueueCommand(iterQueue->second);
            strAdminOpId = command.m_strAdminOpId;
            strOp = command.m_strOp;
            i64EnqueuedAtMs = command.m_i64EnqueuedAtMs;
            const auto iterStatus = mapStatus.find(u64Seq);
            const QueueStatusView status =
                iterStatus == mapStatus.end() ? QueueStatusView()
                                              : parseQueueStatus(iterStatus->second);
            const bool bSameOp = status.m_bParsed &&
                                 status.m_strAdminOpId == command.m_strAdminOpId;
            bool bApplied = false;
            int64_t i64AppliedAt = 0;
            if (probe.isApplied(strAdminOpId, &i64AppliedAt)) {
                bApplied = true;
                i64AppliedAtMs = i64AppliedAt;
            }
            if (bSameOp && status.m_strState == "blocked") {
                strState = "blocked";
            } else if (bSameOp && status.m_strState == "anomaly") {
                strState = "failed";
            } else if (bApplied) {
                strState = "applied";
            } else {
                strState = "pending";
            }
            if (bSameOp) {
                strCode = status.m_strCode;
                strMessage = status.m_strMessage;
                strTarget = status.m_strTarget;
                i64FirstSeenMs = status.m_i64FirstSeenMs;
                i64UpdatedAtMs = status.m_i64UpdatedAtMs;
                if (!status.m_strAction.empty()) {
                    strOp = status.m_strAction;
                }
            }
        } else if (iterArchive != mapArchive.end()) {
            // - 已确认处置：条目与诊断都已移除，处置回执（归档）是唯一可见记录。
            strState = "acked";
            try {
                const Json jsArchive = parseJsonStrict(iterArchive->second, "admin_queue_archive");
                if (jsArchive.is_object()) {
                    strAdminOpId = jsArchive.value("admin_op_id", std::string());
                    strOp = jsArchive.value("op", jsArchive.value("action", std::string()));
                    strCode = jsArchive.value("code", std::string());
                    strMessage = jsArchive.value("message", std::string());
                    strTarget = jsArchive.value("target", std::string());
                    i64EnqueuedAtMs = jsArchive.value("enqueued_at_ms", int64_t{0});
                    i64FirstSeenMs = jsArchive.value("first_seen_ms", int64_t{0});
                    i64UpdatedAtMs = jsArchive.value("updated_at_ms", int64_t{0});
                    i64AckedAtMs = jsArchive.value("acked_at_ms", int64_t{0});
                    strAckedBy = jsArchive.value("acked_by", std::string());
                }
            } catch (const std::exception &) {
                // - 归档不可解析：仍报 acked（它证明处置已发生），字段留空，不伪造时间。
            }
        } else {
            continue;
        }
        // - 归档里的目标在写入时已脱敏，重新读取不会命中新的十六进制串，两者都算已脱敏。
        // - 报告中的 redacted 表示"这条记录的标识不透明"，不是"本次折叠了几段"。
        const bool bRedacted = strTarget.find("<redacted>") != std::string::npos;
        std::string strTargetOut = redactHexRuns(strTarget, nullptr);
        const std::string strMessageOut = redactHexRuns(strMessage, nullptr);
        if (!setStates.empty() && setStates.count(strState) == 0) {
            continue;
        }
        jsEntries.push_back(buildEntryJson(
            u64Seq, strAdminOpId, strOp, strState, strCode, strMessageOut, strTargetOut,
            i64EnqueuedAtMs, i64AppliedAtMs, i64FirstSeenMs, i64UpdatedAtMs, i64AckedAtMs,
            strAckedBy, strState == "blocked" || strState == "failed" ? u64Seq == u64HeadBlockedSeq
                                                                      : false,
            bRedacted));
        ++mapCounts["total"];
        ++mapCounts[strState];
    }

    result.m_bComplete = true;
    result.m_nExitCode = 0;
    result.m_jsReport = {
        {"format", 1},
        {"node_id", config.m_strNodeId},
        {"instance_lock_held", result.m_bLockHeld},
        {"applied_detection", result.m_bAppliedDetection ? "available" : "unavailable"},
        {"filter", vStates},
        {"entries", jsEntries},
        {"counts", mapCounts},
        {"head_blocked_seq",
         u64HeadBlockedSeq == 0 ? Json(nullptr) : Json(u64HeadBlockedSeq)},
        {"orphan_diagnostics", u64OrphanStatuses},
        {"target_redaction", "hex_runs-><redacted>"}};
    return fnFinish();
}

AdminQueueAck ackOfflineAdminQueueFailure(const Config &config, uint64_t u64Seq,
                                          const std::string &strAdminOpId) {
    AdminQueueAck result;
    const auto fnFinish = [&result]() {
        result.m_jsReport["overall"] = {
            {"status", result.m_nExitCode == 0 ? "acked" : "incomplete"},
            {"exit_code", result.m_nExitCode},
            {"reason", result.m_strError}};
        return result;
    };

    if (u64Seq == 0) {
        result.m_strError = "序号必须为正整数（--seq）";
        return fnFinish();
    }
    if (!checkOfflineRoot(config, &result.m_strError)) {
        return fnFinish();
    }
    std::unique_ptr<InstanceLock> upLock;
    try {
        upLock = std::make_unique<InstanceLock>(config.m_pathRoot / "instance.lock");
    } catch (const std::exception &errorLock) {
        result.m_strError = std::string("未取得实例锁（节点应处于停机状态）: ") + errorLock.what();
        result.m_nExitCode = 2;
        return fnFinish();
    }
    result.m_bLockHeld = true;

    std::unique_ptr<RaftLog> upRaft;
    try {
        upRaft = std::make_unique<RaftLog>(config, config.m_strNodeId);
        upRaft->open();
    } catch (const std::exception &errorOpen) {
        result.m_strError = std::string("本节点 Raft 库打开失败: ") + errorOpen.what();
        return fnFinish();
    }

    bool bQueueReadError = false;
    bool bStatusReadError = false;
    bool bArchiveReadError = false;
    const auto optQueue = upRaft->getAdminQueueEntry(u64Seq, &bQueueReadError);
    const auto optStatus = upRaft->getAdminQueueStatus(u64Seq, &bStatusReadError);
    const auto optArchive = upRaft->getAdminQueueArchive(u64Seq, &bArchiveReadError);
    // - 读失败不是"不存在"：幂等分支会把"读不到归档"当成"既无条目也无归档"，
    // 也会把"读不到条目"当成"早已确认过"，两种都会把没读到的现场报成成功。
    if (bQueueReadError || bStatusReadError || bArchiveReadError) {
        result.m_strError = "读取序号 " + std::to_string(u64Seq) +
                            " 的队列条目/诊断/归档失败（RocksDB 读错误），无法判定其状态；"
                            "未改动任何键，请修复存储后重试";
        return fnFinish();
    }

    // - 幂等路径：条目与诊断都已移除、归档存在，说明该 seq 已确认过；成功返回且不写键。
    if (!optQueue.has_value()) {
        if (!optArchive.has_value()) {
            result.m_strError = "队列中不存在序号 " + std::to_string(u64Seq) +
                                " 的条目（既无待处置条目也无处置归档）";
            return fnFinish();
        }
        Json jsArchive = Json::object();
        try {
            jsArchive = parseJsonStrict(*optArchive, "admin_queue_archive");
        } catch (const std::exception &) {
            result.m_strError = "该序号已有处置归档但不可解析，拒绝重复确认（无法核对目标）";
            return fnFinish();
        }
        const std::string strArchivedOpId = jsArchive.value("admin_op_id", std::string());
        if (!strAdminOpId.empty() && strAdminOpId != strArchivedOpId) {
            result.m_strError = "该序号已确认的条目是另一条命令（admin_op_id 不符：期望 " +
                                strAdminOpId + "，归档为 " + strArchivedOpId + "）";
            return fnFinish();
        }
        const int64_t i64ArchivedAtMs = jsArchive.value("acked_at_ms", int64_t{0});
        result.m_bComplete = true;
        result.m_bIdempotent = true;
        result.m_nExitCode = 0;
        result.m_jsReport = {
            {"format", 1},
            {"status", "ACKED"},
            {"seq", u64Seq},
            {"admin_op_id", strArchivedOpId},
            {"op", jsArchive.value("op", jsArchive.value("action", std::string()))},
            {"state", "acked"},
            {"acked_at_ms", i64ArchivedAtMs},
            {"first_acked_at_ms", i64ArchivedAtMs},
            {"acked_by", jsArchive.value("acked_by", std::string())},
            {"ack_source", jsArchive.value("ack_source", std::string("offline_ack"))},
            {"idempotent", true},
            {"queue_entry_removed", true},
            {"diagnostic_removed", true},
            {"archive_written", false},
            {"node_id", config.m_strNodeId}};
        return fnFinish();
    }

    // - 前置条件：只允许确认本节点已判定为失败或阻塞的条目。
    const QueueCommandView command = parseQueueCommand(*optQueue);
    // - 已施加成功（首结果在状态机里、只因删除失败留在队列）不是失败，不能确认成失败。
    // - 否则真实成功会被记成"人工放弃的失败"，成功缓存与归档互相矛盾。
    // - 该判定必须先于"无诊断 = pending"：applied 现场通常没有失败诊断。
    const AppliedProbe probe(config);
    int64_t i64AppliedAtMs = 0;
    if (probe.isApplied(command.m_strAdminOpId, &i64AppliedAtMs)) {
        result.m_strError = "序号 " + std::to_string(u64Seq) +
                            " 的命令已施加成功（applied，首结果已在状态机里），"
                            "拒绝把它确认为失败；重启后由成功缓存重放并清理条目";
        return fnFinish();
    }
    if (!optStatus.has_value()) {
        result.m_strError = "序号 " + std::to_string(u64Seq) +
                            " 的条目尚未被判定失败（pending），拒绝确认处置";
        return fnFinish();
    }
    const QueueStatusView status = parseQueueStatus(*optStatus);
    if (!status.m_bParsed) {
        result.m_strError = "序号 " + std::to_string(u64Seq) +
                            " 的失败诊断不可解析，无法确认它仍是该失败条目，拒绝处置";
        return fnFinish();
    }
    if (status.m_strAdminOpId != command.m_strAdminOpId) {
        result.m_strError = "序号 " + std::to_string(u64Seq) +
                            " 上的诊断属于另一条命令（admin_op_id 不符），拒绝处置";
        return fnFinish();
    }
    if (status.m_strState != "blocked" && status.m_strState != "anomaly") {
        result.m_strError = "序号 " + std::to_string(u64Seq) + " 的条目不处于失败/阻塞态（" +
                            status.m_strState + "），只能处置 blocked/failed 条目";
        return fnFinish();
    }
    if (!strAdminOpId.empty() && strAdminOpId != command.m_strAdminOpId) {
        result.m_strError = "序号 " + std::to_string(u64Seq) + " 的条目 admin_op_id 不符（期望 " +
                            strAdminOpId + "，实际 " + command.m_strAdminOpId + "）";
        return fnFinish();
    }

    // - 归档回执、移除条目与移除诊断在同一 sync WriteBatch 内完成（§10.2）。
    bool bRedacted = false;
    const std::string strTarget = redactHexRuns(status.m_strTarget, &bRedacted);
    const std::string strMessage = redactHexRuns(status.m_strMessage, &bRedacted);
    const int64_t i64NowMs = currentTimeMs();
    const std::string strOperator = currentOperator();
    Json jsArchive = {
        {"format", 1},
        {"seq", u64Seq},
        {"admin_op_id", command.m_strAdminOpId},
        {"action", status.m_strAction.empty() ? command.m_strOp : status.m_strAction},
        {"op", command.m_strOp},
        {"target", strTarget},
        {"target_kind", targetKind(strTarget)},
        {"state", "acked"},
        {"disposition", "acknowledged_failure"},
        {"confirm", "give_up_original_failure"},
        {"followup", "new_admin_op_id_required"},
        {"code", status.m_strCode},
        {"message", strMessage},
        {"attempts", status.m_i64Attempts},
        {"enqueued_at_ms", command.m_i64EnqueuedAtMs},
        {"applied_at_ms", i64AppliedAtMs},
        {"first_seen_ms", status.m_i64FirstSeenMs},
        {"updated_at_ms", status.m_i64UpdatedAtMs},
        {"acked_at_ms", i64NowMs},
        {"acked_by", strOperator},
        {"ack_source", "offline_ack"},
        {"node_id", config.m_strNodeId}};
    if (!upRaft->ackAdminQueueFailure(u64Seq, dumpJson(jsArchive))) {
        result.m_strError = "确认处置落盘失败：条目、诊断与归档均未改动（请检查磁盘后重试）";
        return fnFinish();
    }

    result.m_bComplete = true;
    result.m_nExitCode = 0;
    result.m_jsReport = {
        {"format", 1},
        {"status", "ACKED"},
        {"seq", u64Seq},
        {"admin_op_id", command.m_strAdminOpId},
        {"op", command.m_strOp},
        {"state", "acked"},
        {"acked_at_ms", i64NowMs},
        {"first_acked_at_ms", i64NowMs},
        {"acked_by", strOperator},
        {"ack_source", "offline_ack"},
        {"idempotent", false},
        {"queue_entry_removed", true},
        {"diagnostic_removed", true},
        {"archive_written", true},
        {"node_id", config.m_strNodeId}};
    return fnFinish();
}

}  // namespace engine
}  // namespace sp
