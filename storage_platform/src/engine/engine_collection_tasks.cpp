/**
 * @file engine_collection_tasks.cpp
 * @brief 采集任务与执行单管理的引擎实现（docs/collection-task-management-design.md §7）。
 *
 * 边界：
 *   - 独立于主动学习工作流：不读取计划、不改写其占用，也不自动派发采集。
 *   - 写操作经独立 cv=17 `collection_task_v1` 提交。Leader 负责权限初判、固定 Episode
 *     证据解析、可读性检查与闭项前的重新核验；apply 只按命令携带的确定性输入复核权限、
 *     状态版本、执行单归属、固定引用、证据守卫与项目级去重占用，不读时钟、不做 Blob I/O。
 *   - 读操作（capability/list/get）走 ReadIndex 新鲜读，不提交命令。
 *   - 任务要求与执行单分配字段一经写入不可变；处置、登记、刷新、结项与重开追加记录，
 *     历史依据保留在复制审计与不可变结项记录中。
 *   - 所有写操作要求 Idempotency-Key，去重绑定项目、操作者与请求指纹；业务写入、去重
 *     占用、审计与幂等结果在同一 WriteBatch 原子落盘。
 *
 * 命令版本：交接（issue）与回流（return-import）和人工任务同属尚未发布的 cv=17
 * `collection_task_v1` 功能族，因此扩展该族子操作而不新增 cv18。若 cv=17 已经发布到
 * 混跑集群，后续扩展必须先提升到独立命令版本，避免旧 cv=17 二进制把新子操作当成
 * 未知 operation 而在 apply 侧 fail-stop。
 */

#include "engine/distributed_engine.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "common/crypto.h"
#include "common/error.h"
#include "common/jsonutil.h"
#include "common/timeutil.h"
#include "engine/active_learning_evidence.h"
#include "engine/collection_attribution.h"
#include "engine/collection_attribution_store.h"
#include "engine/collection_order_report.h"
#include "engine/collection_plan_feedback.h"
#include "engine/collection_plan_source.h"
#include "engine/command.h"
#include "engine/recollection_commitment.h"
#include "engine/engine_internal.h"
#include "engine/keycodec.h"
#include "engine/metastate.h"

namespace sp::engine {
namespace {

// ---- 固定枚举、上限与文案 ----

constexpr std::size_t kCtMaxIdBytes = 128;
constexpr std::size_t kCtMaxEpisodeIdBytes = 512;
constexpr std::size_t kCtMaxReasonBytes = 4096;
constexpr std::size_t kCtMaxInstructionBytes = 4096;
constexpr std::size_t kCtMaxListLimit = 200;
constexpr int kCtDefaultListLimit = 50;
constexpr uint64_t kCtMaxCount = 1000000;
constexpr std::size_t kCtMaxOrders = 128;
constexpr std::size_t kCtMaxEpisodes = 512;
constexpr std::size_t kCtMaxClosures = 128;
constexpr std::size_t kCtMaxReasonCodes = 32;
constexpr std::size_t kCtMaxAuditDetails = 64;
// 首版离线交接只接受有界 JSON 描述文件：单次回流最多 16 集、64 个声明文件、
// 256 条机器执行事件。原始轨迹等二进制仍由 Episode 固定引用单独核验，不塞进本清单。
constexpr std::size_t kCtMaxReturnEpisodes = 16;
constexpr std::size_t kCtMaxReturnFiles = 64;
constexpr std::size_t kCtMaxExecutionEvents = 256;
// 执行方在单条 reported_done 中声明的尝试 id 上限；只作有界原始声明留存，
// 不参与平台验收/训练。
constexpr std::size_t kCtMaxTransferIdBytes = 64;
constexpr std::size_t kCtMaxEventRecordIdBytes = 256;
constexpr std::size_t kCtMaxProducerComponentBytes = 128;
constexpr std::size_t kCtMaxProducerVersionBytes = 64;
constexpr std::size_t kCtMaxPathBytes = 1024;
// 修订模型：单任务最多保留 128 个修订（含 r1、草稿、已丢弃与已取代）。
constexpr std::size_t kCtMaxRevisions = 128;
constexpr std::size_t kCtMaxAttributionOverlays = 200;
// 每个任务最多保留的 pending_reference 回流声明；只存紧凑身份与摘要，不存清单/字节。
constexpr std::size_t kCtMaxPendingReturns = 64;
constexpr uint64_t kCtRevisionModelV2 = 2;

// 只读采集追溯（GET /v1/lineage/collection-trace）的页/扫描上限。分页单位是
// 采集任务，而不是单个节点；单任务内的修订/执行单/结项仍受既有硬上限约束。
constexpr std::size_t kCtTraceMaxTasksPerPage = 50;
constexpr std::size_t kCtTraceDefaultTasksPerPage = 25;
constexpr std::size_t kCtTraceMaxScannedTasks = 2000;
constexpr std::size_t kCtTraceMaxPlanEvents = 64;
constexpr std::size_t kCtTraceMaxPageNodes = 25000;

const std::set<std::string> &ctReadOperations() {
    static const std::set<std::string> s_setOperations = {
        "capability", "list", "get", "revision-list", "closure-export",
        "observation-export", "order-revision-list", "plan-feedback-template",
        "plan-feedback-get", "assignment-differences", "handover-get", "return-get",
        "handover-list", "return-list",
        "collection-trace"};
    return s_setOperations;
}

const std::set<std::string> &ctWriteOperations() {
    static const std::set<std::string> s_setOperations = {
        "create", "confirm", "assign", "register", "refresh", "dispose", "close", "reopen",
        "issue", "return-import", "revise", "activate", "discard-revision",
        "order-revise", "cancel-request", "cancel-confirm", "plan-feedback",
        "record-attribution-difference", "record-attribution-correction",
        "pending-acceptance", "resume", "cancel"};
    return s_setOperations;
}

bool ctRevisionOperation(const std::string &strOperation) {
    return strOperation == "revise" || strOperation == "activate" ||
           strOperation == "discard-revision";
}

bool ctOrderLifecycleOperation(const std::string &strOperation) {
    return strOperation == "order-revise" || strOperation == "cancel-request" ||
           strOperation == "cancel-confirm";
}

const std::set<std::string> &ctExecutionEventTypes() {
    static const std::set<std::string> s_setTypes = {
        "received", "started", "reported_done", "cancel_received"};
    return s_setTypes;
}

// 网关按路由传短操作名。这里也接受 collection-task-<name> 前缀，便于脚本/测试直接调用。
std::string ctCanonicalOperation(const std::string &strOperation) {
    static const std::string s_strPrefix = "collection-task-";
    if (strOperation.compare(0, s_strPrefix.size(), s_strPrefix) == 0) {
        return strOperation.substr(s_strPrefix.size());
    }
    return strOperation;
}

int ctHttpStatus(const std::string &strCode) {
    static const std::map<std::string, int> s_mapStatus = {
        {"invalid_request", 400},
        {"invalid_evidence", 422},
        {"forbidden", 403},
        {"not_found", 404},
        {"task_conflict", 409},
        {"version_conflict", 409},
        {"invalid_state", 409},
        {"idempotency_conflict", 409},
        {"evidence_changed", 409},
        {"evidence_unavailable", 409},
        {"reference_mismatch", 409},
        {"duplicate_episode", 409},
        {"duplicate_source", 409},
        {"target_not_met", 409},
        {"capacity_exceeded", 409},
        {"transfer_conflict", 409},
        {"episode_conflict", 409},
        {"event_conflict", 409},
        {"task_migrated", 409},
        {"task_not_migrated", 409},
        {"task_cancelled", 409},
        {"completion_lifecycle_required", 409},
        {"revision_conflict", 409},
        {"revision_not_confirmed", 409},
        {"no_changes", 409},
        {"cancel_requested", 409},
        {"cancel_conflict", 409},
        {"order_superseded", 409},
        {"recollection_conflict", 409},
        {"recollection_quota_exceeded", 409},
        {"attribution_resolve_not_enabled", 409},
        {"subject_missing", 404},
        {"content_conflict", 409},
        {"predecessor_conflict", 409},
        {"report_conflict", 409},
        {"stored_event_invalid", 503},
        {"stored_current_invalid", 503},
        {"snapshot_changed", 503},
        {"record_too_large", 413},
        {"watermark_missing", 409},
        {"watermark_mismatch", 409},
        {"storage_failure", 503},
        {"invalid_stored_record", 503},
        {"conflict", 409},
        {"checksum_mismatch", 422},
        {"manifest_invalid", 422},
        {"request_too_large", 413},
        {"blob_unavailable", 503},
        {"cluster_version_too_old", 503},
        {"predecessor_conf_in_flight", 503},
        {"database_unavailable", 503},
    };
    const auto iterStatus = s_mapStatus.find(strCode);
    return iterStatus == s_mapStatus.end() ? 409 : iterStatus->second;
}

// 暂态失败不能写成终态回执：整条命令在提交前失败，客户端用同一请求重试即可。
// 只有确定性的内容冲突/无效证据才允许逐项落盘为可见回执。
bool ctRetryableFailure(int nStatus, const std::string &strCode) {
    if (nStatus == 503) return true;
    static const std::set<std::string> s_setRetryable = {
        "evidence_unavailable", "evidence_changed", "database_unavailable",
        "blob_unavailable", "cluster_version_too_old", "predecessor_conf_in_flight"};
    return s_setRetryable.contains(strCode);
}

bool ctConflictCode(const std::string &strCode) {
    static const std::set<std::string> s_setConflict = {
        "reference_mismatch", "episode_conflict", "duplicate_source", "duplicate_episode",
        "checksum_mismatch", "event_conflict"};
    return s_setConflict.contains(strCode);
}

EngineResult ctError(int nStatus, const std::string &strCode, const std::string &strMessage,
                     Json jsDetails = Json::object()) {
    Json jsError = {{"code", strCode}, {"message", strMessage}};
    if (jsDetails.is_object() && !jsDetails.empty()) {
        jsError["details"] = std::move(jsDetails);
    }
    EngineResult result{nStatus, {{"error", std::move(jsError)}}};
    result.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
    return result;
}

struct CtOutcome {
    bool m_bOk = false;
    std::string m_strCode;
    std::string m_strMessage;
    Json m_jsDetails = Json::object();
    Json m_jsResponse = Json::object();

    static CtOutcome success(Json jsResponse) {
        CtOutcome outcome;
        outcome.m_bOk = true;
        outcome.m_jsResponse = std::move(jsResponse);
        return outcome;
    }
    static CtOutcome failure(const std::string &strCode, const std::string &strMessage,
                             Json jsDetails = Json::object()) {
        CtOutcome outcome;
        outcome.m_strCode = strCode;
        outcome.m_strMessage = strMessage;
        outcome.m_jsDetails = std::move(jsDetails);
        return outcome;
    }
};

// ---- 标量校验 ----

bool ctJsonUnsigned(const Json &jsValue, uint64_t &u64Out) {
    if (jsValue.is_number_unsigned()) {
        u64Out = jsValue.get<uint64_t>();
        return true;
    }
    if (jsValue.is_number_integer()) {
        const int64_t i64Value = jsValue.get<int64_t>();
        if (i64Value < 0) return false;
        u64Out = static_cast<uint64_t>(i64Value);
        return true;
    }
    return false;
}

// 读接口的 revision 可能来自网关查询串（字符串）或 JSON 数字；写正文仍要求数字。
bool ctJsonRevisionValue(const Json &jsValue, uint64_t &u64Out) {
    if (ctJsonUnsigned(jsValue, u64Out)) return true;
    if (!jsValue.is_string()) return false;
    const std::string strText = jsValue.get<std::string>();
    if (strText.empty() || strText.size() > 20) return false;
    uint64_t u64Value = 0;
    for (char chValue : strText) {
        if (chValue < '0' || chValue > '9') return false;
        const uint64_t u64Digit = static_cast<uint64_t>(chValue - '0');
        if (u64Value > (std::numeric_limits<uint64_t>::max() - u64Digit) / 10) {
            return false;
        }
        u64Value = u64Value * 10 + u64Digit;
    }
    u64Out = u64Value;
    return true;
}

uint64_t ctUnsignedField(const Json &jsObject, const char *szKey, uint64_t u64Default = 0) {
    const auto iterField = jsObject.find(szKey);
    uint64_t u64Value = 0;
    if (iterField == jsObject.end() || !ctJsonUnsigned(*iterField, u64Value)) return u64Default;
    return u64Value;
}

bool ctBoolField(const Json &jsObject, const char *szKey, bool bDefault = false) {
    const auto iterField = jsObject.find(szKey);
    if (iterField == jsObject.end() || !iterField->is_boolean()) return bDefault;
    return iterField->get<bool>();
}

std::string ctStringField(const Json &jsObject, const char *szKey) {
    const auto iterField = jsObject.find(szKey);
    if (iterField == jsObject.end() || !iterField->is_string()) return std::string();
    return iterField->get<std::string>();
}

Json ctObjectField(const Json &jsObject, const char *szKey) {
    const auto iterField = jsObject.find(szKey);
    if (iterField == jsObject.end() || !iterField->is_object()) return Json::object();
    return *iterField;
}

int64_t ctIntField(const Json &jsObject, const char *szKey, int64_t i64Default = 0) {
    const auto iterField = jsObject.find(szKey);
    if (iterField == jsObject.end()) return i64Default;
    if (iterField->is_number_integer()) return iterField->get<int64_t>();
    if (iterField->is_number_unsigned()) {
        const uint64_t u64Value = iterField->get<uint64_t>();
        if (u64Value > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
            return i64Default;
        }
        return static_cast<int64_t>(u64Value);
    }
    return i64Default;
}

bool ctIsLowerHex(const std::string &strValue, std::size_t nLength) {
    if (strValue.size() != nLength) return false;
    for (char chValue : strValue) {
        const bool bDigit = chValue >= '0' && chValue <= '9';
        const bool bLower = chValue >= 'a' && chValue <= 'f';
        if (!bDigit && !bLower) return false;
    }
    return true;
}

bool ctIsSha256(const std::string &strValue) { return ctIsLowerHex(strValue, 64); }
bool ctIsTaskId(const std::string &strValue) { return ctIsLowerHex(strValue, 32); }

bool ctValidText(const std::string &strValue, std::size_t nMaxBytes, bool bAllowSlash) {
    if (strValue.empty() || strValue.size() > nMaxBytes) return false;
    for (unsigned char byValue : strValue) {
        if (byValue < 0x20 || byValue == 0x7F) return false;
        if (!bAllowSlash && byValue == '/') return false;
    }
    return true;
}

bool ctValidCode(const std::string &strValue) {
    return ctValidText(strValue, kCtMaxIdBytes, false);
}

bool ctValidEpisodeId(const std::string &strValue) {
    return ctValidText(strValue, kCtMaxEpisodeIdBytes, true);
}

// 网关与引擎使用同一 ID 形状：1–64 位 ASCII 字母/数字/-/_，且首字符为字母或数字。
bool ctValidTransferId(const std::string &strValue) {
    if (strValue.empty() || strValue.size() > kCtMaxTransferIdBytes) return false;
    const auto fnAlphaNumeric = [](char chValue) {
        return (chValue >= '0' && chValue <= '9') || (chValue >= 'A' && chValue <= 'Z') ||
               (chValue >= 'a' && chValue <= 'z');
    };
    if (!fnAlphaNumeric(strValue.front())) return false;
    for (char chValue : strValue) {
        if (!fnAlphaNumeric(chValue) && chValue != '-' && chValue != '_') return false;
    }
    return true;
}

// 首版回流只接受包内相对 JSON 描述文件；拒绝绝对路径、上跳、重复分隔与清单自身。
bool ctValidReturnFilePath(const std::string &strPath) {
    if (strPath.empty() || strPath.size() > kCtMaxPathBytes) return false;
    if (strPath.front() == '/' || strPath.find('\\') != std::string::npos) return false;
    if (strPath.size() < 5 || strPath.compare(strPath.size() - 5, 5, ".json") != 0) {
        return false;
    }
    if (strPath == "manifest.json" || strPath == "checksums.sha256") return false;
    std::size_t nStart = 0;
    while (nStart <= strPath.size()) {
        const std::size_t nSlash = strPath.find('/', nStart);
        const std::string strSegment = strPath.substr(
            nStart, nSlash == std::string::npos ? std::string::npos : nSlash - nStart);
        if (strSegment.empty() || strSegment == "." || strSegment == "..") return false;
        for (unsigned char byValue : strSegment) {
            if (byValue < 0x20 || byValue == 0x7F) return false;
        }
        if (nSlash == std::string::npos) break;
        nStart = nSlash + 1;
    }
    return true;
}

bool ctValidArtifactShape(const Json &jsArtifact) {
    if (!jsArtifact.is_object()) return false;
    if (!ctValidText(ctStringField(jsArtifact, "package_id"), kCtMaxIdBytes, false)) return false;
    uint64_t u64Version = 0;
    if (!ctJsonUnsigned(jsArtifact.value("version", Json()), u64Version) || u64Version == 0 ||
        u64Version > static_cast<uint64_t>(nMaxPackageVersion)) {
        return false;
    }
    if (!ctIsSha256(ctStringField(jsArtifact, "manifest_digest"))) return false;
    const std::string strPath = ctStringField(jsArtifact, "path");
    if (strPath.empty() || strPath.size() > 1024) return false;
    return ctIsSha256(ctStringField(jsArtifact, "sha256"));
}

bool ctSameFixedArtifact(const Json &jsLeft, const Json &jsRight) {
    if (!ctValidArtifactShape(jsLeft) || !ctValidArtifactShape(jsRight)) return false;
    return ctStringField(jsLeft, "package_id") == ctStringField(jsRight, "package_id") &&
           ctUnsignedField(jsLeft, "version") == ctUnsignedField(jsRight, "version") &&
           ctStringField(jsLeft, "path") == ctStringField(jsRight, "path") &&
           ctStringField(jsLeft, "sha256") == ctStringField(jsRight, "sha256") &&
           ctStringField(jsLeft, "manifest_digest") ==
               ctStringField(jsRight, "manifest_digest");
}

// ---- 键布局（cfMeta；单段长度前缀，互不为前缀） ----

std::string ctSeg(const std::string &strValue) { return encodeSegment(strValue); }

std::string ctPad20(uint64_t u64Value) {
    std::string strText = std::to_string(u64Value);
    if (strText.size() < 20) strText.insert(0, 20 - strText.size(), '0');
    return strText;
}

std::string ctStatePrefix(const std::string &strProject) {
    return "collection-task/state/" + ctSeg(strProject) + "/";
}
std::string ctStateKey(const std::string &strProject, const std::string &strTaskId) {
    return ctStatePrefix(strProject) + ctSeg(strTaskId);
}
std::string ctOrderPrefix(const std::string &strProject, const std::string &strTaskId) {
    return "collection-task/order/" + ctSeg(strProject) + "/" + ctSeg(strTaskId) + "/";
}
std::string ctOrderKey(const std::string &strProject, const std::string &strTaskId,
                       const std::string &strOrderId) {
    return ctOrderPrefix(strProject, strTaskId) + ctSeg(strOrderId);
}
std::string ctEpisodePrefix(const std::string &strProject, const std::string &strTaskId) {
    return "collection-task/episode/" + ctSeg(strProject) + "/" + ctSeg(strTaskId) + "/";
}
std::string ctEpisodeKey(const std::string &strProject, const std::string &strTaskId,
                         const std::string &strEpisodeId) {
    return ctEpisodePrefix(strProject, strTaskId) + ctSeg(strEpisodeId);
}
std::string ctClosurePrefix(const std::string &strProject, const std::string &strTaskId) {
    return "collection-task/closure/" + ctSeg(strProject) + "/" + ctSeg(strTaskId) + "/";
}
std::string ctClosureKey(const std::string &strProject, const std::string &strTaskId,
                         uint64_t u64Seq) {
    return ctClosurePrefix(strProject, strTaskId) + ctPad20(u64Seq);
}
// 结项时的逐 Episode 固定证据单独存放：列表/详情只读小结，避免反复结项后每次 get
// 把全部历史证据整段物化。证据本身仍不可变保存，摘要写进结项记录。
std::string ctClosureEvidenceKey(const std::string &strProject, const std::string &strTaskId,
                                 uint64_t u64Seq) {
    return "collection-task/closure-evidence/" + ctSeg(strProject) + "/" +
           ctSeg(strTaskId) + "/" + ctPad20(u64Seq);
}
// 项目级去重占用：episode 身份全局唯一；source 只在证据证明已交付时占用。
std::string ctEpisodeClaimPrefix(const std::string &strProject) {
    return "collection-task/episode-claim/" + ctSeg(strProject) + "/";
}
std::string ctEpisodeClaimKey(const std::string &strProject, const std::string &strEpisodeId) {
    return ctEpisodeClaimPrefix(strProject) + ctSeg(strEpisodeId);
}
std::string ctSourceClaimPrefix(const std::string &strProject) {
    return "collection-task/source-claim/" + ctSeg(strProject) + "/";
}
std::string ctSourceClaimKey(const std::string &strProject, const std::string &strSourceGroupId) {
    return ctSourceClaimPrefix(strProject) + ctSeg(strSourceGroupId);
}
std::string ctAuditKey(const std::string &strProject, const std::string &strOperation,
                       const std::string &strIdempotencyKey) {
    return "collection-task/audit/" + ctSeg(strProject) + "/" +
           sha256Hex(strOperation + "|" + strIdempotencyKey);
}

// ---- 离线交接与回流键布局 ----
// 出站交接按 transfer_id 固化任务/执行单业务引用与逐文件精确摘要；回流按同一
// transfer_id 固化“清单文件实际 SHA”，与 HTTP 幂等键无关。
// transfer_id 在项目+方向上全局唯一，而不是任务内局部编号：同一项目里两个任务
// 使用同一 transfer_id 必须冲突，不能各自形成互不相干的“同名交接”。
std::string ctTransferPrefix(const std::string &strProject, bool bReturn) {
    return std::string(bReturn ? "collection-task/handover-in/" : "collection-task/handover-out/") +
           ctSeg(strProject) + "/";
}
std::string ctHandoverOutKey(const std::string &strProject,
                             const std::string &strTransferId) {
    return ctTransferPrefix(strProject, false) + ctSeg(strTransferId);
}
std::string ctReturnInKey(const std::string &strProject,
                          const std::string &strTransferId) {
    return ctTransferPrefix(strProject, true) + ctSeg(strTransferId);
}
// pending_reference 回流的暂存记录与最终回执分开保存：缺失的出站交接到达后，
// 最终回执写入 handover-in，暂存记录保持不可变，供审计与首次声明重放。
std::string ctReturnPendingPrefix(const std::string &strProject,
                                  const std::string &strTaskId) {
    return "collection-task/return-pending/" + ctSeg(strProject) + "/" +
           ctSeg(strTaskId) + "/";
}
std::string ctReturnPendingKey(const std::string &strProject,
                               const std::string &strTaskId,
                               const std::string &strTransferId) {
    return ctReturnPendingPrefix(strProject, strTaskId) + ctSeg(strTransferId);
}
// transfer_id 的项目级唯一性不能因 pending 按任务分片而失效：每个 pending 声明同时
// 占用项目级 owner 键，确保 pending(A) 后 ready(B) 或 pending(B) 都会按精确 pin/归属
// 冲突处理，而不是各自形成独立暂存。
std::string ctReturnPendingOwnerKey(const std::string &strProject,
                                    const std::string &strTransferId) {
    return "collection-task/return-pending-owner/" + ctSeg(strProject) + "/" +
           ctSeg(strTransferId);
}
std::string ctReturnItemKey(const std::string &strProject, const std::string &strTaskId,
                            const std::string &strTransferId,
                            const std::string &strEpisodeId) {
    return "collection-task/handover-item/" + ctSeg(strProject) + "/" + ctSeg(strTaskId) +
           "/" + ctSeg(strTransferId) + "/" + ctSeg(strEpisodeId);
}
// 机器执行事件按项目内“生产者组件 + record_id”稳定存取；生产者自报身份只是事实，
// 不当作认证。键只含存取身份，记录正文保留原始 producer/record_id 与
// project/task/transfer/execution_order_ref 绑定：同一身份若出现在另一任务、转移或
// 执行单，必须按冲突处理，不能借新键另写并改变第二个执行单的报告投影。
std::string ctExecutionEventKey(const std::string &strProject,
                                const std::string &strComponent,
                                const std::string &strRecordId) {
    return "collection-task/execution-event/" + ctSeg(strProject) + "/" +
           sha256Hex(strComponent + "\n" + strRecordId);
}

// ---- 任务修订模型 ----
// 不可变修订正文与可更新的生命周期元数据分离：正文一旦写入不覆盖，草稿/激活/取代/
// 丢弃只改元数据与状态中的当前指针。
std::string ctRevisionBodyPrefix(const std::string &strProject,
                                 const std::string &strTaskId) {
    return "collection-task/revision-body/" + ctSeg(strProject) + "/" +
           ctSeg(strTaskId) + "/";
}
std::string ctRevisionBodyKey(const std::string &strProject, const std::string &strTaskId,
                              uint64_t u64Revision) {
    return ctRevisionBodyPrefix(strProject, strTaskId) + ctPad20(u64Revision);
}
std::string ctRevisionMetaPrefix(const std::string &strProject,
                                 const std::string &strTaskId) {
    return "collection-task/revision-meta/" + ctSeg(strProject) + "/" +
           ctSeg(strTaskId) + "/";
}
std::string ctRevisionMetaKey(const std::string &strProject, const std::string &strTaskId,
                              uint64_t u64Revision) {
    return ctRevisionMetaPrefix(strProject, strTaskId) + ctPad20(u64Revision);
}

// ---- 执行单生命周期（cv18） ----
// 取消请求/确认各自是不可变事实记录；每单的取消状态用单独小标记供登记路径快速阻断。
std::string ctCancelStateKey(const std::string &strProject, const std::string &strTaskId,
                             const std::string &strOrderId) {
    return "collection-task/cancel-state/" + ctSeg(strProject) + "/" +
           ctSeg(strTaskId) + "/" + ctSeg(strOrderId);
}
std::string ctCancelRequestKey(const std::string &strProject, const std::string &strTaskId,
                               const std::string &strOrderId,
                               const std::string &strRequestId) {
    return "collection-task/cancel-request/" + ctSeg(strProject) + "/" +
           ctSeg(strTaskId) + "/" + ctSeg(strOrderId) + "/" + ctSeg(strRequestId);
}
std::string ctCancelConfirmKey(const std::string &strProject, const std::string &strTaskId,
                               const std::string &strOrderId,
                               const std::string &strRequestId) {
    return "collection-task/cancel-confirm/" + ctSeg(strProject) + "/" +
           ctSeg(strTaskId) + "/" + ctSeg(strOrderId) + "/" + ctSeg(strRequestId);
}

// 计划反馈回执身份：固定 CT 修订 + 闭包 + 实际批次，独立于 HTTP 幂等键。
std::string ctPlanFeedbackReceiptKey(const std::string &strProject,
                                     const std::string &strTaskId,
                                     uint64_t u64TaskRevision,
                                     const std::string &strClosureId,
                                     const std::string &strBatchId) {
    return "collection-task/plan-feedback/" + ctSeg(strProject) + "/" +
           ctSeg(strTaskId) + "/" + ctPad20(u64TaskRevision) + "/" +
           ctSeg(strClosureId) + "/" + ctSeg(strBatchId);
}

std::string ctAttributionOverlayPrefix(const std::string &strProject,
                                       const std::string &strTaskId) {
    return "collection-task/attribution-overlay/" + ctSeg(strProject) + "/" +
           ctSeg(strTaskId) + "/";
}
std::string ctAttributionOverlayKey(const std::string &strProject,
                                    const std::string &strTaskId,
                                    const std::string &strEpisodeId) {
    return ctAttributionOverlayPrefix(strProject, strTaskId) + ctSeg(strEpisodeId);
}

// ---- 读取 ----

struct CtCollections {
    std::vector<Json> m_vOrders;
    std::vector<Json> m_vEpisodes;
    std::vector<Json> m_vClosures;
};

std::optional<Json> ctReadRecord(MetaState &meta, const std::string &strKey, const char *szWhat) {
    const auto optRaw = meta.getGeneric(MetaState::cfMeta(), strKey);
    if (!optRaw.has_value()) return std::nullopt;
    try {
        Json jsRecord = parseJsonStrict(*optRaw, szWhat);
        if (!jsRecord.is_object()) return std::nullopt;
        return jsRecord;
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

// 三态读取：区分“确定不存在”与“存在但不可解析/项目不符”。pending_reference
// 只允许依据确定不存在，读错误必须 fail-stop 而不是降级成暂存。
enum class CtReadStatus { kAbsent, kOk, kError };

CtReadStatus ctReadRecordStatus(MetaState &meta, const std::string &strKey,
                                const std::string &strProject,
                                const std::string &strTransferId, Json &jsOut) {
    const auto optRaw = meta.getGeneric(MetaState::cfMeta(), strKey);
    if (!optRaw.has_value()) return CtReadStatus::kAbsent;
    try {
        Json jsRecord = parseJsonStrict(*optRaw, "collection return reference");
        if (!jsRecord.is_object()) return CtReadStatus::kError;
        if (ctStringField(jsRecord, "project_id") != strProject ||
            ctStringField(jsRecord, "transfer_id") != strTransferId) {
            return CtReadStatus::kError;
        }
        jsOut = std::move(jsRecord);
        return CtReadStatus::kOk;
    } catch (const std::exception &) {
        return CtReadStatus::kError;
    }
}

std::optional<Json> ctReadState(MetaState &meta, const std::string &strProject,
                                const std::string &strTaskId) {
    if (!ctIsTaskId(strTaskId)) return std::nullopt;
    const auto optState = ctReadRecord(meta, ctStateKey(strProject, strTaskId),
                                       "collection task state");
    if (!optState.has_value()) return std::nullopt;
    if (ctStringField(*optState, "project_id") != strProject ||
        ctStringField(*optState, "collection_task_id") != strTaskId) {
        return std::nullopt;
    }
    return optState;
}

std::optional<Json> ctReadHandoverOut(MetaState &meta, const std::string &strProject,
                                      const std::string &strTransferId) {
    if (!ctValidTransferId(strTransferId)) return std::nullopt;
    const auto optRecord = ctReadRecord(
        meta, ctHandoverOutKey(strProject, strTransferId),
        "collection handover outbound transfer");
    if (!optRecord.has_value()) return std::nullopt;
    if (ctStringField(*optRecord, "project_id") != strProject ||
        ctStringField(*optRecord, "transfer_id") != strTransferId) {
        return std::nullopt;
    }
    return optRecord;
}

std::optional<Json> ctReadReturnIn(MetaState &meta, const std::string &strProject,
                                   const std::string &strTransferId) {
    if (!ctValidTransferId(strTransferId)) return std::nullopt;
    const auto optRecord = ctReadRecord(
        meta, ctReturnInKey(strProject, strTransferId),
        "collection return transfer");
    if (!optRecord.has_value()) return std::nullopt;
    if (ctStringField(*optRecord, "project_id") != strProject ||
        ctStringField(*optRecord, "transfer_id") != strTransferId) {
        return std::nullopt;
    }
    return optRecord;
}

std::optional<Json> ctReadRevisionBody(MetaState &meta, const std::string &strProject,
                                       const std::string &strTaskId,
                                       uint64_t u64Revision) {
    if (u64Revision == 0 || u64Revision > static_cast<uint64_t>(kCtMaxRevisions)) {
        return std::nullopt;
    }
    const auto optBody = ctReadRecord(meta, ctRevisionBodyKey(strProject, strTaskId, u64Revision),
                                      "collection task revision body");
    if (!optBody.has_value()) return std::nullopt;
    if (ctStringField(*optBody, "project_id") != strProject ||
        ctStringField(*optBody, "collection_task_id") != strTaskId ||
        ctUnsignedField(*optBody, "revision") != u64Revision) {
        return std::nullopt;
    }
    return optBody;
}

std::optional<Json> ctReadRevisionMeta(MetaState &meta, const std::string &strProject,
                                       const std::string &strTaskId,
                                       uint64_t u64Revision) {
    if (u64Revision == 0 || u64Revision > static_cast<uint64_t>(kCtMaxRevisions)) {
        return std::nullopt;
    }
    const auto optMeta = ctReadRecord(meta, ctRevisionMetaKey(strProject, strTaskId, u64Revision),
                                      "collection task revision meta");
    if (!optMeta.has_value()) return std::nullopt;
    if (ctStringField(*optMeta, "project_id") != strProject ||
        ctStringField(*optMeta, "collection_task_id") != strTaskId ||
        ctUnsignedField(*optMeta, "revision") != u64Revision) {
        return std::nullopt;
    }
    return optMeta;
}

bool ctTaskMigrated(const Json &jsState) {
    return ctUnsignedField(jsState, "revision_model") >= kCtRevisionModelV2 ||
           ctUnsignedField(jsState, "active_revision") > 1;
}

// cv23 完成生命周期：任务一经 pending-acceptance/cancel 即被永久标记，后续语义不同的
// 写入必须走 cv23，旧 cv17/18/22 命令不得在标记后按旧语义落盘。
bool ctTaskCompletionMarked(const Json &jsState) {
    return ctUnsignedField(jsState, "completion_lifecycle_model") >= 1;
}

bool ctTaskStatusPendingAcceptance(const Json &jsState) {
    return ctStringField(jsState, "status") == "pending_acceptance";
}

bool ctTaskStatusCancelled(const Json &jsState) {
    return ctStringField(jsState, "status") == "cancelled";
}

// 进行中或待验收都允许继续处理交付/验收事实；取消后的迟到事实只保留回执，不进入
// Episode/计数。
bool ctTaskAcceptsDeliveryFacts(const Json &jsState) {
    const std::string strStatus = ctStringField(jsState, "status");
    return strStatus == "in_progress" || strStatus == "pending_acceptance";
}

// 进行中/待验收始终允许取消确认；cv>=49 后已结束（completed/cancelled）任务也
// 允许补齐未确认执行单的持久化取消请求/确认回执，旧 <=48 命令维持历史拒绝语义。
bool ctTaskAcceptsOrderCancel(const Json &jsState, bool bStrictRecollection) {
    if (ctTaskAcceptsDeliveryFacts(jsState)) return true;
    if (!bStrictRecollection) return false;
    const std::string strStatus = ctStringField(jsState, "status");
    return strStatus == "completed" || strStatus == "cancelled";
}

bool ctLifecycleWriteBlocked(const Json &jsState) {
    return ctTaskStatusPendingAcceptance(jsState) || ctTaskStatusCancelled(jsState);
}

uint64_t ctActiveRevision(const Json &jsState) {
    const uint64_t u64Active = ctUnsignedField(jsState, "active_revision");
    return u64Active == 0 ? 1 : u64Active;
}

uint64_t ctRevisionOfRef(const Json &jsRef, uint64_t u64Default) {
    if (!jsRef.is_object()) return u64Default;
    const uint64_t u64Revision = ctUnsignedField(jsRef, "revision");
    return u64Revision == 0 ? u64Default : u64Revision;
}

uint64_t ctOrderRevision(const Json &jsOrder) {
    return ctRevisionOfRef(jsOrder.value("collection_task_ref", Json()), 1);
}

uint64_t ctEpisodeRevision(const Json &jsEpisode) {
    return ctRevisionOfRef(jsEpisode.value("collection_task_ref", Json()), 1);
}

uint64_t ctClosureRevision(const Json &jsClosure) {
    return ctRevisionOfRef(jsClosure.value("task_ref", Json()), 1);
}



bool ctScanRecords(MetaState &meta, const std::string &strPrefix, const char *szWhat,
                   std::size_t nMaxEntries, std::vector<Json> &vOut) {
    vOut.clear();
    // 单任务记录也有硬上限：只取上限+1 条，多出即视为超过容量而不是继续物化。
    const MetaState::ScanPage page = meta.scanGenericWithKeysFrom(
        MetaState::cfMeta(), strPrefix, std::string(), nMaxEntries + 1);
    if (page.m_bError || page.m_bTruncated || page.m_vEntries.size() > nMaxEntries) {
        return false;
    }
    for (const MetaState::RawEntry &entry : page.m_vEntries) {
        try {
            Json jsRecord = parseJsonStrict(entry.m_strValue, szWhat);
            if (!jsRecord.is_object()) return false;
            vOut.push_back(std::move(jsRecord));
        } catch (const std::exception &) {
            // 读不全时不得把残缺集合当成完整验收依据。
            return false;
        }
    }
    return true;
}

bool ctLoadCollections(MetaState &meta, const std::string &strProject,
                       const std::string &strTaskId, CtCollections &collections) {
    if (!ctScanRecords(meta, ctOrderPrefix(strProject, strTaskId), "collection task order",
                       kCtMaxOrders, collections.m_vOrders) ||
        !ctScanRecords(meta, ctEpisodePrefix(strProject, strTaskId),
                       "collection task episode", kCtMaxEpisodes,
                       collections.m_vEpisodes) ||
        !ctScanRecords(meta, ctClosurePrefix(strProject, strTaskId),
                       "collection task closure", kCtMaxClosures,
                       collections.m_vClosures)) {
        return false;
    }
    if (collections.m_vOrders.size() > kCtMaxOrders ||
        collections.m_vEpisodes.size() > kCtMaxEpisodes ||
        collections.m_vClosures.size() > kCtMaxClosures) {
        return false;
    }
    for (const Json &jsOrder : collections.m_vOrders) {
        if (ctStringField(jsOrder, "project_id") != strProject ||
            ctStringField(jsOrder, "collection_task_id") != strTaskId) {
            return false;
        }
    }
    for (const Json &jsEpisode : collections.m_vEpisodes) {
        if (ctStringField(jsEpisode, "project_id") != strProject ||
            ctStringField(jsEpisode, "collection_task_id") != strTaskId) {
            return false;
        }
    }
    for (const Json &jsClosure : collections.m_vClosures) {
        if (ctStringField(jsClosure, "project_id") != strProject ||
            ctStringField(jsClosure, "collection_task_id") != strTaskId) {
            return false;
        }
    }
    std::sort(collections.m_vOrders.begin(), collections.m_vOrders.end(),
              [](const Json &jsLeft, const Json &jsRight) {
                  const std::string strLeft = ctStringField(jsLeft, "created_at");
                  const std::string strRight = ctStringField(jsRight, "created_at");
                  if (strLeft != strRight) return strLeft < strRight;
                  return ctStringField(jsLeft, "execution_order_id") <
                         ctStringField(jsRight, "execution_order_id");
              });
    std::sort(collections.m_vEpisodes.begin(), collections.m_vEpisodes.end(),
              [](const Json &jsLeft, const Json &jsRight) {
                  const std::string strLeft = ctStringField(jsLeft, "created_at");
                  const std::string strRight = ctStringField(jsRight, "created_at");
                  if (strLeft != strRight) return strLeft < strRight;
                  return ctStringField(jsLeft, "episode_id") <
                         ctStringField(jsRight, "episode_id");
              });
    std::sort(collections.m_vClosures.begin(), collections.m_vClosures.end(),
              [](const Json &jsLeft, const Json &jsRight) {
                  return ctUnsignedField(jsLeft, "closure_seq") <
                         ctUnsignedField(jsRight, "closure_seq");
              });
    return true;
}

// ---- 固定引用与计数 ----

Json ctTaskRef(const Json &jsState) {
    const Json jsStored = jsState.value("ref", Json());
    if (jsStored.is_object() && ctIsTaskId(ctStringField(jsStored, "collection_task_id")) &&
        ctUnsignedField(jsStored, "revision") >= 1 &&
        ctIsSha256(ctStringField(jsStored, "sha256"))) {
        return jsStored;
    }
    return nullptr;
}

Json ctOrderRef(const Json &jsOrder) {
    const Json jsStored = jsOrder.value("ref", Json());
    if (jsStored.is_object() && ctIsTaskId(ctStringField(jsStored, "execution_order_id")) &&
        ctUnsignedField(jsStored, "revision") == 1 &&
        ctIsSha256(ctStringField(jsStored, "sha256"))) {
        return jsStored;
    }
    return nullptr;
}

std::string ctTaskRequirementsDigest(const Json &jsState) {
    Json jsRequirements = {
        {"schema_version", 1},
        {"collection_task_id", ctStringField(jsState, "collection_task_id")},
        {"project_id", ctStringField(jsState, "project_id")},
        {"revision", uint64_t{1}},
        {"task_id", ctStringField(jsState, "task_id")},
        {"scene_id", ctStringField(jsState, "scene_id")},
        {"instruction", ctStringField(jsState, "instruction")},
        {"owner_id", ctStringField(jsState, "owner_id")},
        {"target_count", ctUnsignedField(jsState, "target_count")},
        {"reason", ctStringField(jsState, "reason")}};
    // 仅当字段存在时纳入摘要；无来源的旧任务规范正文与历史 ref 完全不变。
    if (jsState.contains("source")) jsRequirements["source"] = jsState["source"];
    return sha256Hex(canonicalJson(jsRequirements));
}

Json ctBuildTaskRef(const Json &jsState) {
    return {{"collection_task_id", ctStringField(jsState, "collection_task_id")},
            {"revision", uint64_t{1}},
            {"sha256", ctTaskRequirementsDigest(jsState)}};
}

std::string ctOrderRequirementsDigest(const Json &jsOrder) {
    const Json jsTaskRef = ctTaskRef(jsOrder.value("task_state_ref", Json::object()));
    const Json jsRequirements = {
        {"schema_version", 1},
        {"project_id", ctStringField(jsOrder, "project_id")},
        {"collection_task_id", ctStringField(jsOrder, "collection_task_id")},
        {"collection_task_ref_sha256",
         jsTaskRef.is_object() ? ctStringField(jsTaskRef, "sha256") : std::string()},
        {"execution_order_id", ctStringField(jsOrder, "execution_order_id")},
        {"revision", uint64_t{1}},
        {"operator_id", ctStringField(jsOrder, "operator_id")},
        {"robot_id", ctStringField(jsOrder, "robot_id")},
        {"allocated_count", ctUnsignedField(jsOrder, "allocated_count")},
        {"planned_start_at", jsOrder.value("planned_start_at", Json(nullptr))},
        {"planned_end_at", jsOrder.value("planned_end_at", Json(nullptr))},
        {"created_at", ctStringField(jsOrder, "created_at")}};
    return sha256Hex(canonicalJson(jsRequirements));
}

Json ctBuildOrderRef(const Json &jsOrder) {
    return {{"execution_order_id", ctStringField(jsOrder, "execution_order_id")},
            {"revision", uint64_t{1}},
            {"sha256", ctOrderRequirementsDigest(jsOrder)}};
}

// 替换执行单的固定引用：在 cv17 摘要字段之外显式绑定 supersedes 的精确引用与原因，
// 旧执行单 ref 公式不变。
std::string ctOrderRequirementsDigestV2(const Json &jsOrder,
                                        const Json &jsTaskRef,
                                        const Json &jsSupersedes) {
    const Json jsRequirements = {
        {"schema_version", 2},
        {"project_id", ctStringField(jsOrder, "project_id")},
        {"collection_task_id", ctStringField(jsOrder, "collection_task_id")},
        {"execution_order_id", ctStringField(jsOrder, "execution_order_id")},
        {"revision", uint64_t{1}},
        {"collection_task_ref_revision", ctUnsignedField(jsTaskRef, "revision")},
        {"collection_task_ref_sha256", ctStringField(jsTaskRef, "sha256")},
        {"operator_id", ctStringField(jsOrder, "operator_id")},
        {"robot_id", ctStringField(jsOrder, "robot_id")},
        {"allocated_count", ctUnsignedField(jsOrder, "allocated_count")},
        {"planned_start_at", jsOrder.value("planned_start_at", Json(nullptr))},
        {"planned_end_at", jsOrder.value("planned_end_at", Json(nullptr))},
        {"change_reason", ctStringField(jsOrder, "change_reason")},
        {"supersedes_order_id",
         ctStringField(jsSupersedes, "execution_order_id")},
        {"supersedes_revision", ctUnsignedField(jsSupersedes, "revision")},
        {"supersedes_sha256", ctStringField(jsSupersedes, "sha256")},
        {"created_at", ctStringField(jsOrder, "created_at")}};
    return sha256Hex(canonicalJson(jsRequirements));
}

Json ctBuildOrderRefV2(const Json &jsOrder, const Json &jsTaskRef,
                       const Json &jsSupersedes) {
    return {{"execution_order_id", ctStringField(jsOrder, "execution_order_id")},
            {"revision", uint64_t{1}},
            {"sha256", ctOrderRequirementsDigestV2(jsOrder, jsTaskRef, jsSupersedes)}};
}

std::set<std::string> ctSupersededOrderIds(const std::vector<Json> &vOrders) {
    std::set<std::string> setSuperseded;
    for (const Json &jsOrder : vOrders) {
        const std::string strSuperseded = ctStringField(jsOrder, "supersedes_order_id");
        if (!strSuperseded.empty()) setSuperseded.insert(strSuperseded);
    }
    return setSuperseded;
}

bool ctOrderIsSuperseded(const std::vector<Json> &vOrders,
                         const std::string &strOrderId) {
    return ctSupersededOrderIds(vOrders).contains(strOrderId);
}

// 旧 cv17 任务可能已用自由文本 cancel_unconfirmed 把执行单记为 cancelled；
// 任务迁移后仍须允许用持久化 cancel-request/confirm 回执恢复，否则会形成无法
// 结项也无法补确认的死锁。只放行这一种历史组合，不把 reported_done 或已确认
// 取消除外，也不借用请求改写旧处置或声称设备已停止。
bool ctOrderCanRequestCancel(const Json &jsOrder) {
    const std::string strStatus = ctStringField(jsOrder, "status");
    const std::string strDisposition = ctStringField(jsOrder, "disposition");
    return strStatus == "open" ||
           (strStatus == "cancelled" && strDisposition == "cancel_unconfirmed");
}

// ---- 复采承诺（cv41） ----
//
// 承诺行由主动学习计划确认在同一项目下按任务 × 场景写入；采集任务只在草稿创建时
// 只读核对容量，确认时把本任务目标原子累加进承诺行。没有承诺行且来源不是提案
// 计划的旧任务完全不进入这些分支，保持 cv17/18/19/23 历史语义。

bool ctExactFixedRef(const Json &jsActual, const Json &jsExpected);

using CtRecollectionGuardFn = std::function<bool(const std::string &, const Json &)>;

// 承诺行只有仍与计划确认版正文一致、且剩余目标或同范围未处置工作尚未结清时才
// 允许继续占用/派工；记录损坏与已关闭都按冲突失败关闭。
CtOutcome ctCheckRecollectionOpen(MetaState &meta, const Json &jsRow,
                                  const CtRecollectionGuardFn &fnGuard,
                                  bool bStrictOrderScope = true) {
    bool bOpen = false;
    if (!readRecollectionCommitmentOpen(meta, jsRow, fnGuard, bOpen,
                                        bStrictOrderScope)) {
        return CtOutcome::failure("recollection_conflict",
                                  "复采承诺记录与计划不一致");
    }
    if (!bOpen) {
        return CtOutcome::failure("recollection_conflict",
                                  "复采承诺已结清或已关闭");
    }
    return CtOutcome::success(Json::object());
}

bool ctValidRecollectionMarker(const Json &jsMarker) {
    if (!jsMarker.is_object()) return false;
    const Json jsPlanRef = ctObjectField(jsMarker, "plan_ref");
    if (!jsPlanRef.is_object()) return false;
    const std::string strPlanId = ctStringField(jsPlanRef, "plan_id");
    if (strPlanId.empty() || strPlanId.size() > kCtMaxIdBytes ||
        ctUnsignedField(jsPlanRef, "revision") == 0 ||
        !ctIsSha256(ctStringField(jsPlanRef, "sha256")) ||
        !ctIsSha256(ctStringField(jsMarker, "proposal_digest"))) {
        return false;
    }
    const uint64_t u64Target = ctUnsignedField(jsMarker, "target_count");
    return u64Target > 0 && u64Target <= kCtMaxEpisodes;
}

CtOutcome ctRecollectionConflict(const std::string &strMessage,
                                 Json jsDetails = Json::object()) {
    return CtOutcome::failure("recollection_conflict", strMessage,
                              std::move(jsDetails));
}

// 执行新派工（分配执行单、替换执行单、签发交接）或重新开启前，确认任务当前仍是
// 承诺范围内仍有效的所有者。无承诺行且无任务标记时保持旧任务原样。
CtOutcome ctCheckRecollectionOwner(MetaState &meta, const std::string &strProject,
                                   const Json &jsState,
                                   const CtRecollectionGuardFn &fnGuard,
                                   bool bStrictOrderScope = true) {
    const std::string strTaskId = ctStringField(jsState, "task_id");
    const std::string strSceneId = ctStringField(jsState, "scene_id");
    Json jsRow;
    if (!readRecollectionCommitment(meta, strProject, strTaskId, strSceneId, jsRow)) {
        return ctRecollectionConflict("复采承诺记录不可读");
    }
    const bool bHasMarker = jsState.contains("recollection_allocation");
    if (jsRow.is_null()) {
        if (bHasMarker) {
            return ctRecollectionConflict("任务标记的复采承诺记录缺失");
        }
        return CtOutcome::success(Json::object());
    }
    if (!bHasMarker) {
        bool bOpen = false;
        if (!readRecollectionCommitmentOpen(meta, jsRow, fnGuard, bOpen,
                                            bStrictOrderScope) ||
            bOpen) {
            return ctRecollectionConflict("该任务范围已被复采承诺占用");
        }
        return CtOutcome::success(Json::object());
    }
    const Json jsMarker = jsState["recollection_allocation"];
    if (!ctValidRecollectionMarker(jsMarker)) {
        return ctRecollectionConflict("任务复采额度标记损坏");
    }
    const Json jsMarkerPlanRef = ctObjectField(jsMarker, "plan_ref");
    if (!ctExactFixedRef(jsMarkerPlanRef, ctObjectField(jsRow, "plan_ref")) ||
        ctStringField(jsMarker, "proposal_digest") !=
            ctStringField(jsRow, "proposal_digest")) {
        return ctRecollectionConflict("任务复采额度与当前承诺不一致");
    }
    if (ctUnsignedField(jsMarker, "target_count") >
        ctUnsignedField(jsRow, "allocated_count")) {
        return ctRecollectionConflict("任务复采额度未计入当前承诺");
    }
    const CollectionPlanSource source = resolveCollectionPlanSource(
        meta, strProject, jsMarkerPlanRef, strTaskId, strSceneId);
    if (!source.m_bOk || !source.m_bCurrentConfirmed ||
        !ctExactFixedRef(source.m_jsPlanRef, jsMarkerPlanRef)) {
        return ctRecollectionConflict("复采承诺所属计划已失效或已被取代",
                                      {{"plan_id", ctStringField(jsMarkerPlanRef,
                                                                 "plan_id")},
                                       {"revision", ctUnsignedField(jsMarkerPlanRef,
                                                                    "revision")}});
    }
    return ctCheckRecollectionOpen(meta, jsRow, fnGuard, bStrictOrderScope);
}

// 建草稿时只读核对：来源必须与开放承诺的精确计划引用一致，指令逐字相同，
// 目标不超过承诺剩余额度；不写承诺行，因此允许多份并发草稿。
CtOutcome ctCheckRecollectionQuota(MetaState &meta, const std::string &strProject,
                                    const CollectionPlanSource &source,
                                    const Json &jsState, Json &jsRow,
                                    const CtRecollectionGuardFn &fnGuard,
                                    bool bStrictOrderScope = true) {
    const std::string strTaskId = ctStringField(jsState, "task_id");
    const std::string strSceneId = ctStringField(jsState, "scene_id");
    const std::string strInstruction = ctStringField(jsState, "instruction");
    const uint64_t u64Target = ctUnsignedField(jsState, "target_count");
    if (!readRecollectionCommitment(meta, strProject, strTaskId, strSceneId, jsRow)) {
        return ctRecollectionConflict("复采承诺记录不可读");
    }
    if (!source.m_bProposalBound) {
        if (!jsRow.is_null()) {
            bool bOpen = false;
            if (!readRecollectionCommitmentOpen(meta, jsRow, fnGuard, bOpen,
                                                bStrictOrderScope) ||
                bOpen) {
                return ctRecollectionConflict("该任务范围已被复采承诺占用");
            }
        }
        jsRow = nullptr;
        return CtOutcome::success(Json::object());
    }
    if (!source.m_bCurrentConfirmed || jsRow.is_null() ||
        !ctExactFixedRef(source.m_jsPlanRef, ctObjectField(jsRow, "plan_ref"))) {
        return ctRecollectionConflict("任务来源与当前复采承诺计划不一致");
    }
    if (strInstruction != ctStringField(jsRow, "instruction")) {
        return ctRecollectionConflict("采集指令与已占用承诺不一致");
    }
    CtOutcome open = ctCheckRecollectionOpen(meta, jsRow, fnGuard, bStrictOrderScope);
    if (!open.m_bOk) return open;
    const uint64_t u64Allocated = ctUnsignedField(jsRow, "allocated_count");
    const uint64_t u64CommittedTarget = ctUnsignedField(jsRow, "target_count");
    const uint64_t u64Remaining = u64CommittedTarget - u64Allocated;
    if (u64Target > u64Remaining) {
        return CtOutcome::failure(
            "recollection_quota_exceeded", "累计采集目标超过承诺额度",
            {{"target_count", u64CommittedTarget},
             {"allocated_count", u64Allocated},
             {"remaining_target", u64Remaining},
             {"requested_target", u64Target}});
    }
    return CtOutcome::success(Json::object());
}

// 已占用复采额度任务的修订正文只能改 owner/reason 等非额度字段；任务、场景、
// 指令与目标在提交前和激活时都必须与当前状态及不可变标记逐字一致。
CtOutcome ctValidateAllocatedRevisionFields(const Json &jsState,
                                            const Json &jsActiveBody,
                                            const Json &jsBody) {
    if (!jsState.contains("recollection_allocation")) {
        return CtOutcome::success(Json::object());
    }
    const Json jsMarker = jsState["recollection_allocation"];
    if (!ctValidRecollectionMarker(jsMarker)) {
        return ctRecollectionConflict("任务复采额度标记损坏");
    }
    if (ctStringField(jsBody, "task_id") != ctStringField(jsActiveBody, "task_id") ||
        ctStringField(jsBody, "scene_id") !=
            ctStringField(jsActiveBody, "scene_id") ||
        ctStringField(jsBody, "instruction") !=
            ctStringField(jsActiveBody, "instruction") ||
        ctUnsignedField(jsBody, "target_count") !=
            ctUnsignedField(jsActiveBody, "target_count") ||
        ctUnsignedField(jsBody, "target_count") !=
            ctUnsignedField(jsMarker, "target_count")) {
        return ctRecollectionConflict(
            "已占用复采额度的任务不能改变任务、场景、指令或目标");
    }
    if (jsBody.value("source", Json()) != jsActiveBody.value("source", Json())) {
        return ctRecollectionConflict("已占用复采额度的任务不能切换计划来源");
    }
    return CtOutcome::success(Json::object());
}

// ---- 任务来源（cv19） ----

CtOutcome ctResolveTaskSource(MetaState &meta, const std::string &strProject,
                              const Json &jsInput, const std::string &strTaskId,
                              const std::string &strSceneId, Json &jsSourceOut,
                              CollectionPlanSource &source) {
    jsSourceOut = Json();
    if (!jsInput.contains("source")) return CtOutcome::success(Json::object());
    const Json &jsSource = jsInput["source"];
    if (!jsSource.is_object()) {
        return CtOutcome::failure("invalid_request", "source 必须是对象");
    }
    for (auto iterField = jsSource.begin(); iterField != jsSource.end(); ++iterField) {
        if (iterField.key() != "kind" && iterField.key() != "plan_ref") {
            return CtOutcome::failure("invalid_request", "source 包含未知字段",
                                      {{"field", iterField.key()}});
        }
    }
    if (ctStringField(jsSource, "kind") != "active_learning") {
        return CtOutcome::failure("invalid_request", "source.kind 必须是 active_learning");
    }
    source = resolveCollectionPlanSource(meta, strProject, jsSource.value("plan_ref", Json()),
                                         strTaskId, strSceneId);
    if (!source.m_bOk) {
        return CtOutcome::failure(source.m_strCode, source.m_strMessage,
                                  source.m_jsDetails);
    }
    // 新建采集任务只接受当前生效的已确认计划修订；历史已确认修订可在已有任务中
    // 继续作为冻结来源被确认/激活，但不用于新任务。
    if (!source.m_bCurrentConfirmed) {
        return CtOutcome::failure(
            "revision_not_confirmed", "计划修订不是当前已确认版本",
            {{"plan_id", source.m_strPlanId},
             {"revision", source.m_u64Revision},
             {"revision_status", source.m_strRevisionStatus}});
    }
    jsSourceOut = {
        {"kind", "active_learning"},
        {"plan_ref", source.m_jsPlanRef},
        {"group",
         {{"task_id", source.m_strTaskId},
          {"scene_id", source.m_strSceneId},
          {"recollection_target",
           ctUnsignedField(source.m_jsGroup, "recollection_target")}}}};
    return CtOutcome::success(Json::object());
}

// ---- 任务修订正文 ----

std::string ctRevisionRequirementsDigestV2(const Json &jsBody) {
    Json jsRequirements = {
        {"schema_version", 2},
        {"collection_task_id", ctStringField(jsBody, "collection_task_id")},
        {"project_id", ctStringField(jsBody, "project_id")},
        {"revision", ctUnsignedField(jsBody, "revision")},
        {"task_id", ctStringField(jsBody, "task_id")},
        {"scene_id", ctStringField(jsBody, "scene_id")},
        {"instruction", ctStringField(jsBody, "instruction")},
        {"owner_id", ctStringField(jsBody, "owner_id")},
        {"target_count", ctUnsignedField(jsBody, "target_count")},
        {"reason", ctStringField(jsBody, "reason")}};
    if (jsBody.contains("source")) jsRequirements["source"] = jsBody["source"];
    return sha256Hex(canonicalJson(jsRequirements));
}

Json ctBuildRevisionRefV2(const Json &jsBody) {
    return {{"collection_task_id", ctStringField(jsBody, "collection_task_id")},
            {"revision", ctUnsignedField(jsBody, "revision")},
            {"sha256", ctRevisionRequirementsDigestV2(jsBody)}};
}

// 从当前状态或上一修订建立不可变修订正文。r1 仍使用 cv17 的精确定义摘要；r2+ 使用
// 带 revision 的 v2 摘要，避免与历史 r1 ref 混淆。
Json ctBuildRevisionBody(const Json &jsBase, uint64_t u64Revision,
                         const std::string &strChangeReason,
                         const std::string &strCreatedAt, const std::string &strActor,
                         bool bR1Exact) {
    Json jsBody = {{"schema_version", kCtRevisionModelV2},
                   {"kind", "task_revision"},
                   {"project_id", ctStringField(jsBase, "project_id")},
                   {"collection_task_id", ctStringField(jsBase, "collection_task_id")},
                   {"revision", u64Revision},
                   {"task_id", ctStringField(jsBase, "task_id")},
                   {"scene_id", ctStringField(jsBase, "scene_id")},
                   {"instruction", ctStringField(jsBase, "instruction")},
                   {"owner_id", ctStringField(jsBase, "owner_id")},
                   {"target_count", ctUnsignedField(jsBase, "target_count")},
                   {"reason", ctStringField(jsBase, "reason")},
                   {"task_created_at",
                    jsBase.contains("task_created_at")
                        ? jsBase.value("task_created_at", Json(nullptr))
                        : jsBase.value("created_at", Json(nullptr))},
                   {"confirmed_at", jsBase.value("confirmed_at", Json(nullptr))},
                   {"change_reason", strChangeReason},
                   {"created_at", strCreatedAt},
                   {"created_by", strActor}};
    if (jsBase.contains("source")) jsBody["source"] = jsBase["source"];
    jsBody["ref"] = (bR1Exact && u64Revision == 1) ? ctBuildTaskRef(jsBase)
                                                   : ctBuildRevisionRefV2(jsBody);
    return jsBody;
}

Json ctBuildRevisionMeta(const std::string &strProject, const std::string &strTaskId,
                         uint64_t u64Revision, const std::string &strStatus,
                         const std::string &strChangeReason, const std::string &strCreatedAt,
                         const std::string &strActor) {
    return {{"schema_version", kCtRevisionModelV2},
            {"kind", "task_revision_meta"},
            {"project_id", strProject},
            {"collection_task_id", strTaskId},
            {"revision", u64Revision},
            {"status", strStatus},
            {"change_reason", strChangeReason},
            {"created_at", strCreatedAt},
            {"created_by", strActor}};
}

// 旧返回/旧交接使用签发时的固定任务引用；这里用对应修订正文构造任务视图，避免拿
// 当前修订的要求去改写旧证据，也避免把旧交付计入当前目标。
Json ctBuildTaskViewForReturn(const Json &jsState, const Json &jsTaskRef,
                              const Json &jsRevisionBody) {
    Json jsView = jsState;
    jsView["ref"] = jsTaskRef;
    if (jsRevisionBody.is_object() && !jsRevisionBody.empty()) {
        for (const char *szField : {"project_id", "collection_task_id", "task_id", "scene_id",
                                    "instruction", "owner_id", "target_count", "reason"}) {
            jsView[szField] = jsRevisionBody.value(szField, Json(nullptr));
        }
        jsView["created_at"] = jsRevisionBody.value("task_created_at",
                                                    jsState.value("created_at", Json(nullptr)));
        jsView["confirmed_at"] = jsRevisionBody.value("confirmed_at",
                                                       jsState.value("confirmed_at", Json(nullptr)));
    }
    return jsView;
}

Json ctLabelReturnResponse(Json jsResponse) {
    if (!jsResponse.is_object()) return jsResponse;
    if (!jsResponse.contains("task_revision")) {
        jsResponse["task_revision"] =
            ctRevisionOfRef(jsResponse.value("collection_task_ref", Json()), 1);
        jsResponse["revision_label"] = "legacy_default_r1";
    }
    return jsResponse;
}

// ---- 出站交接：冻结要求文件、清单与校验和 ----

std::string ctChecksumLine(const std::string &strSha256, const std::string &strPath) {
    return strSha256 + "  " + strPath + "\n";
}

// 任务要求文件：只放确认时冻结的业务要求与固定任务引用。`ref.sha256` 是业务引用
// 摘要，和下面的文件 SHA-256 是不同口径，不能互相替代。
Json ctBuildTaskFile(const Json &jsState, const Json &jsTaskRef) {
    Json jsOut = {{"schema_version", 1},
            {"project_id", ctStringField(jsState, "project_id")},
            {"collection_task_id", ctStringField(jsState, "collection_task_id")},
            // 顶层 revision 必须来自精确任务引用；r2 时不能继续写 1。r1 推导结果
            // 仍为 1，保持 cv17/r1 文件字节不变。
            {"revision", ctUnsignedField(jsTaskRef, "revision", 1)},
            {"ref", jsTaskRef},
            {"task_id", ctStringField(jsState, "task_id")},
            {"scene_id", ctStringField(jsState, "scene_id")},
            {"instruction", ctStringField(jsState, "instruction")},
            {"owner_id", ctStringField(jsState, "owner_id")},
            {"target_count", ctUnsignedField(jsState, "target_count")},
            {"reason", ctStringField(jsState, "reason")},
            {"created_at", ctStringField(jsState, "created_at")},
            {"confirmed_at", jsState.value("confirmed_at", Json(nullptr))}};
    if (jsState.contains("source")) jsOut["source"] = jsState["source"];
    return jsOut;
}

// 执行单文件：同时冻结任务固定引用与执行单自身固定引用、真实人员/设备与计划。
Json ctBuildOrderFile(const Json &jsOrder, const Json &jsTaskRef, const Json &jsOrderRef) {
    Json jsOut = {{"schema_version", 1},
                  {"project_id", ctStringField(jsOrder, "project_id")},
                  {"collection_task_id", ctStringField(jsOrder, "collection_task_id")},
                  {"execution_order_id", ctStringField(jsOrder, "execution_order_id")},
                  // 顶层 revision 是执行单自身固定引用的 revision，不是任务修订号。
                  {"revision", ctUnsignedField(jsOrderRef, "revision", 1)},
                  {"ref", jsOrderRef},
                  {"collection_task_ref", jsTaskRef},
                  {"operator_id", ctStringField(jsOrder, "operator_id")},
                  {"robot_id", ctStringField(jsOrder, "robot_id")},
                  {"allocated_count", ctUnsignedField(jsOrder, "allocated_count")},
                  {"planned_start_at", jsOrder.value("planned_start_at", Json(nullptr))},
                  {"planned_end_at", jsOrder.value("planned_end_at", Json(nullptr))},
                  {"status", ctStringField(jsOrder, "status")},
                  {"created_at", ctStringField(jsOrder, "created_at")}};
    // 替换执行单在交接文件中显式保留 supersedes 精确引用与原因。
    if (jsOrder.contains("supersedes")) jsOut["supersedes"] = jsOrder["supersedes"];
    if (jsOrder.contains("supersedes_order_id")) {
        jsOut["supersedes_order_id"] = jsOrder["supersedes_order_id"];
    }
    if (jsOrder.contains("change_reason")) jsOut["change_reason"] = jsOrder["change_reason"];
    return jsOut;
}

struct CtOutboundEnvelope {
    bool m_bOk = false;
    std::string m_strCode;
    std::string m_strMessage;
    std::string m_strManifestSha;
    Json m_jsManifest = Json::object();
    Json m_jsFiles = Json::object();
    Json m_jsResponse = Json::object();
};

CtOutboundEnvelope ctBuildOutboundEnvelope(const Json &jsState, const Json &jsOrder,
                                           const std::string &strTransferId,
                                           const std::string &strCreatedAt) {
    CtOutboundEnvelope envelope;
    const Json jsTaskRef = ctTaskRef(jsState);
    const Json jsOrderRef = ctOrderRef(jsOrder);
    if (!jsTaskRef.is_object() || !jsOrderRef.is_object()) {
        envelope.m_strCode = "invalid_state";
        envelope.m_strMessage = "任务或执行单尚未冻结固定引用";
        return envelope;
    }
    const std::string strTaskText = canonicalJson(ctBuildTaskFile(jsState, jsTaskRef));
    const std::string strOrderText = canonicalJson(ctBuildOrderFile(jsOrder, jsTaskRef, jsOrderRef));

    Json jsManifestFiles = Json::array();
    jsManifestFiles.push_back({{"path", "tasks/task.json"},
                               {"size_bytes", static_cast<uint64_t>(strTaskText.size())},
                               {"sha256", sha256Hex(strTaskText)}});
    jsManifestFiles.push_back({{"path", "orders/order.json"},
                               {"size_bytes", static_cast<uint64_t>(strOrderText.size())},
                               {"sha256", sha256Hex(strOrderText)}});

    Json jsManifest = {{"schema_version", 1},
                       {"direction", "outbound"},
                       {"transfer_id", strTransferId},
                       {"created_at", strCreatedAt},
                       {"collection_task_ref", jsTaskRef},
                       {"execution_order_ref", jsOrderRef},
                       {"files", jsManifestFiles},
                       {"episodes", Json::array()}};
    const std::string strManifestText = canonicalJson(jsManifest);
    const std::string strManifestSha = sha256Hex(strManifestText);
    // checksums 覆盖清单与全部业务文件，排除自身；按路径排序输出，便于人工核对。
    std::vector<std::pair<std::string, std::string>> vChecksumLines = {
        {"manifest.json", strManifestSha},
        {"orders/order.json", sha256Hex(strOrderText)},
        {"tasks/task.json", sha256Hex(strTaskText)}};
    std::sort(vChecksumLines.begin(), vChecksumLines.end());
    std::string strChecksums;
    for (const auto &[strPath, strSha] : vChecksumLines) {
        strChecksums += ctChecksumLine(strSha, strPath);
    }

    envelope.m_bOk = true;
    envelope.m_strManifestSha = strManifestSha;
    envelope.m_jsManifest = jsManifest;
    envelope.m_jsFiles = {{"tasks/task.json", strTaskText},
                          {"orders/order.json", strOrderText},
                          {"manifest.json", strManifestText},
                          {"checksums.sha256", strChecksums}};
    envelope.m_jsResponse = {{"transfer_id", strTransferId},
                             {"status", "issued"},
                             {"collection_task_id",
                              ctStringField(jsState, "collection_task_id")},
                             {"execution_order_id",
                              ctStringField(jsOrder, "execution_order_id")},
                             {"created_at", strCreatedAt},
                             {"manifest_sha256", strManifestSha},
                             {"manifest", jsManifest},
                             {"files", envelope.m_jsFiles}};
    return envelope;
}

// ---- 回流清单校验 ----

struct CtReturnFileRef {
    std::string m_strPath;
    uint64_t m_u64Size = 0;
    std::string m_strSha256;
};

struct CtReturnEpisodeRef {
    std::string m_strEpisodeId;
    std::string m_strPath;
    std::string m_strSha256;
};

bool ctExactFixedRef(const Json &jsActual, const Json &jsExpected) {
    return jsActual.is_object() && jsExpected.is_object() && jsActual == jsExpected;
}
// pending_reference 的五字段不可变 pin：重试必须逐字相同，HTTP 幂等键可以不同。
Json ctReturnPendingPin(const std::string &strTransferId,
                        const std::string &strOutboundTransferId,
                        const Json &jsArtifact,
                        const Json &jsTaskRef, const Json &jsOrderRef) {
    // artifact 是完整五字段固定引用（package_id/version/manifest_digest/path/
    // sha256）：同一清单字节在不同已发布包中也不能互相提升或重放。
    return {{"transfer_id", strTransferId},
            {"outbound_transfer_id", strOutboundTransferId},
            {"artifact", jsArtifact},
            {"manifest_sha256", ctStringField(jsArtifact, "sha256")},
            {"collection_task_ref", jsTaskRef},
            {"execution_order_ref", jsOrderRef}};
}

bool ctSameReturnPin(const Json &jsLeft, const Json &jsRight) {
    return jsLeft.is_object() && jsRight.is_object() && jsLeft == jsRight;
}

Json ctPendingReturnResponse(const Json &jsPending) {
    return {{"transfer_id", ctStringField(jsPending, "transfer_id")},
            {"status", "pending_reference"},
            {"collection_task_id", ctStringField(jsPending, "collection_task_id")},
            {"outbound_transfer_id",
             ctStringField(jsPending, "outbound_transfer_id")},
            {"pin", jsPending.value("pin", Json::object())},
            {"manifest_sha256", ctStringField(jsPending, "manifest_sha256")},
            {"artifact", jsPending.value("artifact", Json::object())},
            {"missing_dependency",
             jsPending.value("missing_dependency", Json::object())},
            {"counts", jsPending.value("counts", Json::object())},
            {"received_at", ctStringField(jsPending, "received_at")},
            {"affects_counts", false}};
}


// 校验结果只包含结构、边界与固定引用；字节读取和 Episode 语义由 Leader 完成。
CtOutcome ctValidateReturnManifest(const Json &jsManifest, const Json &jsState,
                                   const Json &jsOrder, const Json &jsOutbound,
                                   bool bOutboundPresent, Json &jsNormalized,
                                   bool bAllowCancelRequestId,
                                   bool bAllowOrderReportSummary) {
    if (!jsManifest.is_object()) {
        return CtOutcome::failure("manifest_invalid", "回流清单必须是 JSON 对象");
    }
    uint64_t u64Schema = 0;
    if (!ctJsonUnsigned(jsManifest.value("schema_version", Json()), u64Schema) ||
        u64Schema != 1) {
        return CtOutcome::failure("manifest_invalid", "回流清单 schema_version 必须是 1");
    }
    if (ctStringField(jsManifest, "direction") != "return") {
        return CtOutcome::failure("manifest_invalid", "回流清单 direction 必须是 return");
    }
    const std::string strTransferId = ctStringField(jsManifest, "transfer_id");
    if (!ctValidTransferId(strTransferId)) {
        return CtOutcome::failure("manifest_invalid", "回流清单 transfer_id 无效");
    }
    const std::string strCreatedAt = ctStringField(jsManifest, "created_at");
    if (!parseRfc3339(strCreatedAt).has_value()) {
        return CtOutcome::failure("manifest_invalid", "回流清单 created_at 不是 RFC3339");
    }
    const std::string strOutboundTransferId =
        ctStringField(jsManifest, "outbound_transfer_id");
    if (!ctValidTransferId(strOutboundTransferId)) {
        return CtOutcome::failure("manifest_invalid", "outbound_transfer_id 无效");
    }
    const Json jsTaskRef = ctTaskRef(jsState);
    const Json jsOrderRef = ctOrderRef(jsOrder);
    if (!jsTaskRef.is_object() || !jsOrderRef.is_object()) {
        return CtOutcome::failure("invalid_state", "任务或执行单缺少固定引用");
    }
    const Json jsManifestTaskRef = jsManifest.value("collection_task_ref", Json());
    const Json jsManifestOrderRef = jsManifest.value("execution_order_ref", Json());
    if (!ctExactFixedRef(jsManifestTaskRef, jsTaskRef) ||
        !ctExactFixedRef(jsManifestOrderRef, jsOrderRef)) {
        return CtOutcome::failure(
            "reference_mismatch", "回流清单的任务/执行单固定引用与目标不符");
    }
    // pending_reference：出站交接被服务端确认为不存在时仍校验清单自身与任务/执行单
    // 的精确固定引用；此时不能比较出站封套字段，但也不能跳过任务/执行单 pin。
    if (bOutboundPresent &&
        (!jsOutbound.is_object() ||
         ctStringField(jsOutbound, "transfer_id") != strOutboundTransferId ||
         ctStringField(jsOutbound, "collection_task_id") !=
             ctStringField(jsState, "collection_task_id") ||
         ctStringField(jsOutbound, "execution_order_id") !=
             ctStringField(jsOrder, "execution_order_id") ||
         !ctExactFixedRef(jsOutbound.value("collection_task_ref", Json()), jsTaskRef) ||
         !ctExactFixedRef(jsOutbound.value("execution_order_ref", Json()), jsOrderRef))) {
        return CtOutcome::failure(
            "reference_mismatch", "回流清单未绑定本任务/执行单的已签发交接");
    }

    // files：只接受有界 JSON 描述文件；清单/校验和自身不得列入，同路径只能出现一次。
    const Json jsFiles = jsManifest.value("files", Json());
    if (!jsFiles.is_array() || jsFiles.size() > kCtMaxReturnFiles) {
        return CtOutcome::failure("manifest_invalid", "files 必须是有界数组");
    }
    std::set<std::string> setPaths;
    std::map<std::string, CtReturnFileRef> mapFiles;
    Json jsNormalizedFiles = Json::array();
    for (const Json &jsEntry : jsFiles) {
        if (!jsEntry.is_object()) {
            return CtOutcome::failure("manifest_invalid", "files 条目必须是对象");
        }
        CtReturnFileRef file;
        file.m_strPath = ctStringField(jsEntry, "path");
        file.m_strSha256 = ctStringField(jsEntry, "sha256");
        uint64_t u64Size = 0;
        if (!ctValidReturnFilePath(file.m_strPath) || !ctIsSha256(file.m_strSha256) ||
            !ctJsonUnsigned(jsEntry.value("size_bytes", Json()), u64Size) || u64Size == 0 ||
            u64Size > static_cast<uint64_t>(kActiveLearningEvidenceMaxArtifactBytes)) {
            return CtOutcome::failure("manifest_invalid", "files 条目字段无效");
        }
        file.m_u64Size = u64Size;
        if (!setPaths.insert(file.m_strPath).second) {
            return CtOutcome::failure("manifest_invalid", "files 路径重复");
        }
        mapFiles[file.m_strPath] = file;
        jsNormalizedFiles.push_back({{"path", file.m_strPath},
                                     {"size_bytes", file.m_u64Size},
                                     {"sha256", file.m_strSha256}});
    }

    // episodes：每集必须指向 files 中已声明的同一路径/SHA；首版上限 16 集。
    const Json jsEpisodes = jsManifest.value("episodes", Json());
    if (!jsEpisodes.is_array() || jsEpisodes.size() > kCtMaxReturnEpisodes) {
        return CtOutcome::failure("capacity_exceeded",
                                  "一次回流最多声明 16 个 Episode");
    }
    std::set<std::string> setEpisodeIds;
    Json jsNormalizedEpisodes = Json::array();
    for (const Json &jsEntry : jsEpisodes) {
        if (!jsEntry.is_object()) {
            return CtOutcome::failure("manifest_invalid", "episodes 条目必须是对象");
        }
        CtReturnEpisodeRef episode;
        episode.m_strEpisodeId = ctStringField(jsEntry, "episode_id");
        episode.m_strPath = ctStringField(jsEntry, "path");
        episode.m_strSha256 = ctStringField(jsEntry, "sha256");
        if (!ctValidEpisodeId(episode.m_strEpisodeId) ||
            !ctIsSha256(episode.m_strSha256) ||
            !ctValidReturnFilePath(episode.m_strPath)) {
            return CtOutcome::failure("manifest_invalid", "episodes 条目字段无效");
        }
        if (!setEpisodeIds.insert(episode.m_strEpisodeId).second) {
            return CtOutcome::failure("manifest_invalid", "episode_id 重复");
        }
        const auto iterFile = mapFiles.find(episode.m_strPath);
        if (iterFile == mapFiles.end() ||
            iterFile->second.m_strSha256 != episode.m_strSha256) {
            return CtOutcome::failure(
                "reference_mismatch", "Episode 文件未在 files 中以同一 SHA 声明");
        }
        jsNormalizedEpisodes.push_back({{"episode_id", episode.m_strEpisodeId},
                                        {"path", episode.m_strPath},
                                        {"sha256", episode.m_strSha256}});
    }

    // execution_events：结构、边界与稳定事件类型在此校验；引用一致性在逐条接收时判定。
    const Json jsEvents = jsManifest.value("execution_events", Json());
    if (!jsEvents.is_array() || jsEvents.size() > kCtMaxExecutionEvents) {
        return CtOutcome::failure("manifest_invalid",
                                  "execution_events 必须是有界数组");
    }
    Json jsNormalizedEvents = Json::array();
    for (const Json &jsEntry : jsEvents) {
        if (!jsEntry.is_object()) {
            return CtOutcome::failure("manifest_invalid", "execution_events 条目必须是对象");
        }
        const auto fnStringField = [&](const char *szField) {
            const auto iterField = jsEntry.find(szField);
            return iterField != jsEntry.end() && iterField->is_string()
                ? iterField->get<std::string>()
                : std::string();
        };
        const std::string strRecordId = fnStringField("record_id");
        const Json jsProducer = ctObjectField(jsEntry, "producer");
        const std::string strComponent = ctStringField(jsProducer, "component");
        const std::string strVersion = ctStringField(jsProducer, "version");
        uint64_t u64Seq = 0;
        const std::string strType = fnStringField("event_type");
        const std::string strOccurredAt = fnStringField("occurred_at");
        const std::string strOperatorId = fnStringField("operator_id");
        const std::string strRobotId = fnStringField("robot_id");
        const Json jsEventOrderRef = jsEntry.value("execution_order_ref", Json());
        if (!ctValidText(strRecordId, kCtMaxEventRecordIdBytes, true) ||
            !ctValidText(strComponent, kCtMaxProducerComponentBytes, true) ||
            !ctValidText(strVersion, kCtMaxProducerVersionBytes, true) ||
            !ctJsonUnsigned(jsEntry.value("event_seq", Json()), u64Seq) ||
            !ctExecutionEventTypes().contains(strType) ||
            !parseRfc3339(strOccurredAt).has_value() ||
            !jsEntry.contains("operator_id") || !jsEntry["operator_id"].is_string() ||
            !jsEntry.contains("robot_id") || !jsEntry["robot_id"].is_string() ||
            strOperatorId.size() > 128 || strRobotId.size() > 128 ||
            !jsEventOrderRef.is_object()) {
            return CtOutcome::failure("manifest_invalid", "execution_events 条目字段无效");
        }
        for (unsigned char byValue : strOperatorId + strRobotId) {
            if (byValue < 0x20 || byValue == 0x7F) {
                return CtOutcome::failure("manifest_invalid",
                                          "execution_events 字段含控制字符");
            }
        }
        Json jsNormalizedEvent = {
            {"record_id", strRecordId},
            {"producer", {{"component", strComponent}, {"version", strVersion}}},
            {"event_seq", u64Seq},
            {"event_type", strType},
            {"occurred_at", formatRfc3339(*parseRfc3339(strOccurredAt))},
            {"operator_id", strOperatorId},
            {"robot_id", strRobotId},
            {"execution_order_ref", jsEventOrderRef}};
        if (jsEntry.contains("cancel_request_id")) {
            // 只有 cv18 回流命令中的 cancel_received 事件可以携带该字段；旧事件
            // 缺少它仍是普通报道事实，永不能满足 cancel-confirm。
            const Json &jsRequestId = jsEntry["cancel_request_id"];
            if (!bAllowCancelRequestId || strType != "cancel_received" ||
                !jsRequestId.is_string() ||
                !ctValidTransferId(jsRequestId.get<std::string>())) {
                return CtOutcome::failure(
                    "manifest_invalid",
                    "cancel_request_id 只允许出现在 v2 cancel_received 事件");
            }
            jsNormalizedEvent["cancel_request_id"] = jsRequestId;
        }
        const bool bHasReportSummary =
            jsEntry.contains("reported_attempt_count") ||
            jsEntry.contains("reported_saved_count") ||
            jsEntry.contains("coverage") || jsEntry.contains("attempt_ids") ||
            jsEntry.contains("supersedes_report_id");
        if (bHasReportSummary) {
            if (!bAllowOrderReportSummary || strType != "reported_done") {
                return CtOutcome::failure(
                    "manifest_invalid",
                    "reported_done 汇总只允许出现在 cv22 回流命令中");
            }
            CollectionOrderReportSummary summary;
            std::string strReportCode;
            std::string strReportMessage;
            if (!parseCollectionOrderReportSummary(jsEntry, strRecordId, summary,
                                                  strReportCode, strReportMessage)) {
                return CtOutcome::failure("manifest_invalid", strReportMessage);
            }
            jsNormalizedEvent["reported_attempt_count"] =
                summary.m_u64ReportedAttemptCount;
            jsNormalizedEvent["reported_saved_count"] =
                summary.m_u64ReportedSavedCount;
            jsNormalizedEvent["coverage"] = summary.m_strCoverage;
            if (!summary.m_jsAttemptIds.empty()) {
                jsNormalizedEvent["attempt_ids"] = summary.m_jsAttemptIds;
            }
            if (!summary.m_strSupersedesReportId.empty()) {
                jsNormalizedEvent["supersedes_report_id"] =
                    summary.m_strSupersedesReportId;
            }
        }
        jsNormalizedEvents.push_back(std::move(jsNormalizedEvent));
    }

    jsNormalized = {{"schema_version", 1},
                    {"direction", "return"},
                    {"transfer_id", strTransferId},
                    {"created_at", formatRfc3339(*parseRfc3339(strCreatedAt))},
                    {"outbound_transfer_id", strOutboundTransferId},
                    {"collection_task_ref", jsTaskRef},
                    {"execution_order_ref", jsOrderRef},
                    {"files", jsNormalizedFiles},
                    {"episodes", jsNormalizedEpisodes},
                    {"execution_events", jsNormalizedEvents}};
    return CtOutcome::success(Json::object());
}

using CtArtifactReader =
    std::function<EngineResult(const Json &, std::string &)>;

// 用引擎内的包版本元数据核对回流包闭包：
//   - 固定引用必须是 manifest.json；
//   - 已发布条目集合必须恰好等于 manifest.files + manifest.json + checksums.sha256；
//   - checksums.sha256 必须覆盖 manifest.json 与全部声明文件，且不含自身；
//   - 每个声明文件的已发布条目摘要/大小必须与 manifest.files 一致。
// 字节级读取仍由 readActiveLearningArtifact 的严格守卫完成。
CtOutcome ctVerifyReturnPackage(MetaState &meta, const std::string &strProject,
                                const Json &jsArtifact, const Json &jsManifest,
                                const std::string &strManifestSha,
                                const CtArtifactReader &fnReadArtifact) {
    const std::string strPackageId = ctStringField(jsArtifact, "package_id");
    const std::string strManifestDigest = ctStringField(jsArtifact, "manifest_digest");
    uint64_t u64Version = 0;
    if (!ctJsonUnsigned(jsArtifact.value("version", Json()), u64Version) ||
        u64Version == 0 || u64Version > static_cast<uint64_t>(nMaxPackageVersion)) {
        return CtOutcome::failure("manifest_invalid", "回流包版本无效");
    }
    const auto optPackage = readPackageMetaStrict(meta, strPackageId);
    if (!optPackage.has_value()) {
        return CtOutcome::failure("not_found", "数据包不存在");
    }
    if (packageFromJson(*optPackage).m_strProjectId != strProject) {
        return CtOutcome::failure("not_found", "数据包不存在");
    }
    const auto optRaw = meta.getPackageVersion(strPackageId, u64Version);
    if (!optRaw.has_value()) {
        return CtOutcome::failure("not_found", "版本不存在");
    }
    const VersionStore version = versionFromJson(*optRaw);
    if (version.m_strPackageId != strPackageId || version.m_u64Version != u64Version ||
        version.m_strManifestDigest != strManifestDigest ||
        version.m_strState != "PUBLISHED") {
        return CtOutcome::failure("invalid_state", "回流包版本未发布或摘要不符");
    }
    if (!version.m_optManifest.has_value() || !version.m_optManifest->is_object()) {
        return CtOutcome::failure("manifest_invalid", "已发布版本缺少可用 Manifest");
    }
    const auto iterEntries = version.m_optManifest->find("entries");
    if (iterEntries == version.m_optManifest->end() || !iterEntries->is_array()) {
        return CtOutcome::failure("manifest_invalid", "已发布版本缺少条目");
    }
    const Json &jsEntries = *iterEntries;
    if (jsEntries.size() > kCtMaxReturnFiles + 2) {
        return CtOutcome::failure("manifest_invalid", "已发布版本条目超过回流上限");
    }
    std::map<std::string, Json> mapPublished;
    for (const Json &jsEntry : jsEntries) {
        if (!jsEntry.is_object()) {
            return CtOutcome::failure("manifest_invalid", "已发布版本条目无效");
        }
        const std::string strPath = ctStringField(jsEntry, "path");
        if (strPath.empty() || !mapPublished.emplace(strPath, jsEntry).second) {
            return CtOutcome::failure("manifest_invalid", "已发布版本条目路径重复或为空");
        }
    }
    // 已发布条目集合包含清单与校验和自身；checksums 覆盖集合只含清单和业务文件。
    std::set<std::string> setPublished = {"manifest.json", "checksums.sha256"};
    std::set<std::string> setChecksummed = {"manifest.json"};
    std::map<std::string, std::string> mapFileSha;
    for (const Json &jsFile : jsManifest.value("files", Json::array())) {
        const std::string strPath = ctStringField(jsFile, "path");
        setPublished.insert(strPath);
        setChecksummed.insert(strPath);
        mapFileSha[strPath] = ctStringField(jsFile, "sha256");
    }
    if (mapPublished.size() != setPublished.size()) {
        return CtOutcome::failure(
            "manifest_invalid", "已发布条目集合与回流清单声明不一致",
            {{"expected_count", static_cast<uint64_t>(setPublished.size())},
             {"published_count", static_cast<uint64_t>(mapPublished.size())}});
    }
    for (const std::string &strPath : setPublished) {
        if (!mapPublished.contains(strPath)) {
            return CtOutcome::failure(
                "manifest_invalid", "回流清单声明了未发布的文件",
                {{"path", strPath}});
        }
    }
    // 已发布条目自带的摘要/大小必须与清单一致；缺失时由严格读取器按对象元数据核对。
    for (const Json &jsFile : jsManifest.value("files", Json::array())) {
        const std::string strPath = ctStringField(jsFile, "path");
        const Json &jsEntry = mapPublished.at(strPath);
        const auto iterSha = jsEntry.find("sha256");
        if (iterSha != jsEntry.end() &&
            (!iterSha->is_string() ||
             iterSha->get<std::string>() != ctStringField(jsFile, "sha256"))) {
            return CtOutcome::failure("checksum_mismatch",
                                      "已发布条目摘要与回流清单不一致",
                                      {{"path", strPath}});
        }
        const auto iterSize = jsEntry.find("size_bytes");
        uint64_t u64EntrySize = 0;
        if (iterSize != jsEntry.end() &&
            (!ctJsonUnsigned(*iterSize, u64EntrySize) ||
             u64EntrySize != ctUnsignedField(jsFile, "size_bytes"))) {
            return CtOutcome::failure("checksum_mismatch",
                                      "已发布条目大小与回流清单不一致",
                                      {{"path", strPath}});
        }
    }

    // checksums.sha256 使用已提交对象元数据定位，再由严格读取器核对实际字节。
    const Json &jsChecksumEntry = mapPublished.at("checksums.sha256");
    const std::string strChecksumBlob = ctStringField(jsChecksumEntry, "blob_id");
    if (strChecksumBlob.empty()) {
        return CtOutcome::failure("manifest_invalid", "缺少 checksums.sha256 条目对象");
    }
    const auto optChecksumObject = meta.getObject(strChecksumBlob);
    if (!optChecksumObject.has_value() ||
        optChecksumObject->m_strTenant != strProject ||
        optChecksumObject->m_eState != ObjectState::kCommitted) {
        return CtOutcome::failure("manifest_invalid", "checksums.sha256 不可见");
    }
    const auto iterChecksumSha = jsChecksumEntry.find("sha256");
    if (iterChecksumSha != jsChecksumEntry.end() &&
        (!iterChecksumSha->is_string() ||
         iterChecksumSha->get<std::string>() != optChecksumObject->m_strSha256)) {
        return CtOutcome::failure("checksum_mismatch",
                                  "checksums.sha256 条目摘要与对象不一致");
    }
    const Json jsChecksumRef = {
        {"package_id", strPackageId},
        {"version", u64Version},
        {"manifest_digest", strManifestDigest},
        {"path", "checksums.sha256"},
        {"sha256", optChecksumObject->m_strSha256}};
    std::string strChecksumBytes;
    EngineResult resChecksum = fnReadArtifact(jsChecksumRef, strChecksumBytes);
    if (resChecksum.m_nStatus != 200) {
        const Json jsError = resChecksum.m_jsBody.value("error", Json::object());
        return CtOutcome::failure(
            jsError.value("code", std::string("checksum_mismatch")),
            jsError.value("message", std::string("checksums.sha256 不可读取")));
    }
    const auto fnValidChecksumPath = [](const std::string &strPath) {
        if (strPath.empty() || strPath.size() > kCtMaxPathBytes ||
            strPath.front() == '/' || strPath.find('\\') != std::string::npos ||
            strPath == "checksums.sha256") {
            return false;
        }
        for (unsigned char byValue : strPath) {
            if (byValue < 0x20 || byValue == 0x7F) return false;
        }
        return strPath.find("..") == std::string::npos;
    };
    std::map<std::string, std::string> mapChecksums;
    std::size_t nLineStart = 0;
    std::size_t nLines = 0;
    while (nLineStart < strChecksumBytes.size()) {
        std::size_t nLineEnd = strChecksumBytes.find('\n', nLineStart);
        if (nLineEnd == std::string::npos) nLineEnd = strChecksumBytes.size();
        std::string strLine = strChecksumBytes.substr(nLineStart, nLineEnd - nLineStart);
        nLineStart = nLineEnd == strChecksumBytes.size() ? strChecksumBytes.size()
                                                         : nLineEnd + 1;
        if (!strLine.empty() && strLine.back() == '\r') strLine.pop_back();
        if (strLine.empty()) continue;
        if (++nLines > kCtMaxReturnFiles + 2 || strLine.size() < 66) {
            return CtOutcome::failure("manifest_invalid", "checksums.sha256 行数或格式无效");
        }
        const std::string strSha = strLine.substr(0, 64);
        if (!ctIsSha256(strSha)) {
            return CtOutcome::failure("manifest_invalid", "checksums.sha256 摘要无效");
        }
        std::size_t nPathStart = 64;
        while (nPathStart < strLine.size() && strLine[nPathStart] == ' ') ++nPathStart;
        if (nPathStart == 64 || nPathStart >= strLine.size()) {
            return CtOutcome::failure("manifest_invalid", "checksums.sha256 行缺少路径");
        }
        std::string strPath = strLine.substr(nPathStart);
        if (!strPath.empty() && strPath.front() == '*') strPath.erase(0, 1);
        if (!fnValidChecksumPath(strPath) ||
            !mapChecksums.emplace(strPath, strSha).second) {
            return CtOutcome::failure("manifest_invalid",
                                      "checksums.sha256 路径无效或重复",
                                      {{"path", strPath}});
        }
    }
    if (mapChecksums.size() != setChecksummed.size()) {
        return CtOutcome::failure("checksum_mismatch",
                                  "checksums.sha256 覆盖集合与清单不一致");
    }
    for (const std::string &strPath : setChecksummed) {
        const auto iterChecksum = mapChecksums.find(strPath);
        if (iterChecksum == mapChecksums.end()) {
            return CtOutcome::failure("checksum_mismatch",
                                      "checksums.sha256 缺少声明文件",
                                      {{"path", strPath}});
        }
        const std::string strExpectedSha =
            strPath == "manifest.json" ? strManifestSha : mapFileSha.at(strPath);
        if (iterChecksum->second != strExpectedSha) {
            return CtOutcome::failure("checksum_mismatch",
                                      "checksums.sha256 摘要与清单不一致",
                                      {{"path", strPath}});
        }
    }
    return CtOutcome::success(Json::object());
}

// 计数口径（§4.2）：未交付不进入合格/拒绝/排除；未保存单列。
// u64Revision>0 时只统计该修订绑定的执行单/Episode，目标数取 u64TargetOverride
// （修订正文的 target_count），实现“目标严格绑定所选修订”。u64Revision==0 保留
// cv17 原始无过滤口径。
Json ctComputeCounts(const Json &jsState, const std::vector<Json> &vOrders,
                     const std::vector<Json> &vEpisodes, uint64_t u64Revision = 0,
                     uint64_t u64TargetOverride = 0) {
    uint64_t u64Target = u64TargetOverride != 0
        ? u64TargetOverride
        : ctUnsignedField(jsState, "target_count");
    uint64_t u64Quota = 0;
    uint64_t u64Registered = 0;
    // 外部声明与平台计数分列：只有当前（未被替换）执行单的签名报告参与汇总；
    // 任何订单缺报告时，任务级 reported_attempt_count 保持 null，coverage=partial，
    // 不能把已登记的尝试数冒充现场总数。
    bool bHasEligibleOrder = false;
    bool bAllOrdersReported = true;
    bool bAnyReportedOrder = false;
    bool bReportCoveragePartial = false;
    bool bReportCoverageUnknown = false;
    uint64_t u64ReportedAttempts = 0;
    uint64_t u64ReportedSaved = 0;
    const std::set<std::string> setSuperseded = ctSupersededOrderIds(vOrders);
    for (const Json &jsOrder : vOrders) {
        if (u64Revision > 0 && ctOrderRevision(jsOrder) != u64Revision) continue;
        // 被替换的旧执行单保留历史事实与已产生证据，但不再计入当前分配额度。
        if (setSuperseded.contains(ctStringField(jsOrder, "execution_order_id"))) continue;
        bHasEligibleOrder = true;
        u64Quota += ctUnsignedField(jsOrder, "allocated_count");
        const auto iterReportId = jsOrder.find("report_record_id");
        if (iterReportId == jsOrder.end() || !iterReportId->is_string()) {
            bAllOrdersReported = false;
            continue;
        }
        bAnyReportedOrder = true;
        u64ReportedAttempts += ctUnsignedField(jsOrder, "reported_attempt_count");
        u64ReportedSaved += ctUnsignedField(jsOrder, "reported_saved_count");
        const std::string strOrderCoverage = ctStringField(jsOrder, "coverage");
        if (strOrderCoverage == "partial") {
            bReportCoveragePartial = true;
        } else if (strOrderCoverage == "unknown") {
            bReportCoverageUnknown = true;
        }
    }
    uint64_t u64Saved = 0;
    uint64_t u64NotSaved = 0;
    uint64_t u64Delivered = 0;
    uint64_t u64DeliveryPending = 0;
    uint64_t u64Qualified = 0;
    uint64_t u64Pending = 0;
    uint64_t u64Rejected = 0;
    uint64_t u64Excluded = 0;
    for (const Json &jsEpisode : vEpisodes) {
        if (u64Revision > 0 && ctEpisodeRevision(jsEpisode) != u64Revision) continue;
        ++u64Registered;
        const std::string strRecording = ctStringField(jsEpisode, "recording_status");
        const bool bDelivered = ctBoolField(jsEpisode, "delivered");
        if (strRecording == "saved") {
            ++u64Saved;
            if (!bDelivered) ++u64DeliveryPending;
        } else if (strRecording == "not_saved") {
            ++u64NotSaved;
        }
        if (!bDelivered) continue;
        ++u64Delivered;
        // 当前无法重新核验的历史行不继续作为最新合格/拒绝依据：保留历史交付与原始
        // 观察字段，但本次计数降为待处理，直到重新核验成功。
        if (ctStringField(jsEpisode, "observation_status") == "unavailable") {
            ++u64Pending;
            continue;
        }
        const std::string strQualification = ctStringField(jsEpisode, "qualification");
        if (strQualification == "qualified") {
            ++u64Qualified;
        } else if (strQualification == "rejected") {
            ++u64Rejected;
        } else if (strQualification == "excluded") {
            ++u64Excluded;
        } else {
            ++u64Pending;
        }
    }
    Json jsReportedAttempts = Json(nullptr);
    Json jsReportedSaved = Json(nullptr);
    std::string strReportedCoverage = "unknown";
    if (bAnyReportedOrder) {
        if (bAllOrdersReported && bHasEligibleOrder) {
            jsReportedAttempts = u64ReportedAttempts;
            jsReportedSaved = u64ReportedSaved;
            strReportedCoverage = bReportCoverageUnknown
                ? "unknown"
                : (bReportCoveragePartial ? "partial" : "complete");
        } else {
            strReportedCoverage = "partial";
        }
    }
    return {{"target_count", u64Target},
            {"assigned_quota", u64Quota},
            {"reported_attempt_count", jsReportedAttempts},
            {"reported_saved_count", jsReportedSaved},
            {"coverage", strReportedCoverage},
            {"registered_attempt_count", u64Registered},
            {"saved_count", u64Saved},
            {"not_saved_count", u64NotSaved},
            {"delivered_count", u64Delivered},
            {"delivery_pending_count", u64DeliveryPending},
            {"qualified_count", u64Qualified},
            {"pending_count", u64Pending},
            {"rejected_count", u64Rejected},
            {"excluded_count", u64Excluded},
            {"shortfall", u64Target > u64Qualified ? u64Target - u64Qualified : 0},
            {"surplus", u64Qualified > u64Target ? u64Qualified - u64Target : 0}};
}

bool ctLoadAttributionOverlays(MetaState &meta, const std::string &strProject,
                               const std::string &strTaskId,
                               std::vector<Json> &vOverlays) {
    vOverlays.clear();
    if (!ctScanRecords(meta, ctAttributionOverlayPrefix(strProject, strTaskId),
                       "collection attribution overlay", kCtMaxAttributionOverlays,
                       vOverlays)) {
        return false;
    }
    for (const Json &jsOverlay : vOverlays) {
        if (ctStringField(jsOverlay, "project_id") != strProject ||
            ctStringField(jsOverlay, "collection_task_id") != strTaskId ||
            ctStringField(jsOverlay, "episode_id").empty()) {
            return false;
        }
    }
    return true;
}

// 是否存在当前生效修订的 resolved 归属覆盖行。读取失败按“存在”处理，宁可让
// refresh/close 走 cv21 fail-stop，也不能让旧 cv17/18 命令绕过复核提交。
bool ctHasActiveResolvedOverlay(MetaState &meta, const std::string &strProject,
                                const std::string &strTaskId,
                                const Json &jsTaskRef) {
    if (!jsTaskRef.is_object()) return false;
    std::vector<Json> vOverlays;
    if (!ctLoadAttributionOverlays(meta, strProject, strTaskId, vOverlays)) {
        return true;
    }
    for (const Json &jsOverlay : vOverlays) {
        if (ctStringField(jsOverlay, "status") == "resolved" &&
            ctExactFixedRef(jsOverlay.value("credit_task_ref", Json()), jsTaskRef)) {
            return true;
        }
    }
    return false;
}

// 归属覆盖行与当前修订 Episode 必须来自同一个去重集合；计数和 Episode 列表
// 由该集合一次派生，保证 registered_attempt_count == len(episodes) 与分区恒等式。
Json ctAttributionOverlayRawEpisode(const Json &jsOverlay, const Json &jsTaskRef,
                                    bool bCurrent) {
    const Json jsActual = ctObjectField(jsOverlay, "actual");
    return {{"schema_version", 1},
            {"project_id", ctStringField(jsOverlay, "project_id")},
            {"collection_task_id", ctStringField(jsOverlay, "collection_task_id")},
            {"episode_id", ctStringField(jsActual, "episode_id")},
            {"execution_order_id",
             ctStringField(jsOverlay.value("resolved_order_ref", Json()),
                           "execution_order_id")},
            {"collection_batch_id", ctStringField(jsActual, "collection_batch_id")},
            {"recording_status", "saved"},
            {"task_id", ctStringField(jsActual, "task_id")},
            {"scene_id", ctStringField(jsActual, "scene_id")},
            {"instruction", ctStringField(jsActual, "instruction")},
            {"operator_id", ctStringField(jsActual, "operator_id")},
            {"robot_id", ctStringField(jsActual, "robot_id")},
            {"started_at", jsActual.value("started_at", Json(nullptr))},
            {"source_group_id", jsActual.value("source_group_id", Json(nullptr))},
            {"collection_task_ref", jsTaskRef},
            {"execution_order_ref",
             jsOverlay.value("resolved_order_ref", Json(nullptr))},
            {"delivered", true},
            {"qualification", bCurrent ? "qualified" : "pending"},
            {"reason_codes",
             bCurrent ? Json::array({"attribution_correction"})
                      : Json::array({"attribution_evidence_unavailable"})},
            {"artifact", jsActual.value("artifact", Json(nullptr))},
            {"observed_at", jsOverlay.value("decided_at", Json(nullptr))},
            {"observation_status", bCurrent ? "verified" : "unavailable"},
            {"attribution_overlay", true},
            {"credit_record_id", ctStringField(jsOverlay, "record_id")}};
}

bool ctValidAttributionRecordId(const std::string &strValue);
bool ctGuardsComplete(const Json &jsGuards);

struct CtOverlayRecheck {
    bool m_bPresent = false;
    bool m_bVerified = false;
    bool m_bGuardsCurrent = false;
    std::string m_strStatus;
    std::string m_strCode;
    std::string m_strRecordId;
    std::string m_strContentSha256;
    std::string m_strEpisodeId;
    std::string m_strSourceGroupId;
    Json m_jsCreditTaskRef = Json(nullptr);
    Json m_jsResolvedTaskRef = Json(nullptr);
    Json m_jsResolvedOrderRef = Json(nullptr);
    Json m_jsArtifact = Json(nullptr);
    Json m_jsRecord = Json::object();
    Json m_jsGuards = Json::object();
    std::string m_strCheckedAt;
};

using CtOverlayRecheckMap = std::map<std::string, CtOverlayRecheck>;

// 用 Leader 重新 prepare 的 record/guards 构造 overlay 行；未验证时保持 pending/
// unavailable，绝不把旧的“已合格”状态当成当前合格。
Json ctAttributionOverlayRawEpisodeRechecked(const Json &jsOverlay,
                                             const CtOverlayRecheck &recheck,
                                             const Json &jsTaskRef) {
    const Json jsActual = ctObjectField(jsOverlay, "actual");
    const Json jsOrderRef = jsOverlay.value("resolved_order_ref", Json(nullptr));
    Json jsEpisode = {
        {"schema_version", 1},
        {"project_id", ctStringField(jsOverlay, "project_id")},
        {"collection_task_id", ctStringField(jsOverlay, "collection_task_id")},
        {"episode_id", ctStringField(jsActual, "episode_id")},
        {"execution_order_id", ctStringField(jsOrderRef, "execution_order_id")},
        {"collection_batch_id", ctStringField(jsActual, "collection_batch_id")},
        {"recording_status", "saved"},
        {"task_id", ctStringField(jsActual, "task_id")},
        {"scene_id", ctStringField(jsActual, "scene_id")},
        {"instruction", ctStringField(jsActual, "instruction")},
        {"operator_id", ctStringField(jsActual, "operator_id")},
        {"robot_id", ctStringField(jsActual, "robot_id")},
        {"started_at", jsActual.value("started_at", Json(nullptr))},
        {"source_group_id", jsActual.value("source_group_id", Json(nullptr))},
        {"collection_task_ref", jsTaskRef},
        {"execution_order_ref", jsOrderRef},
        {"delivered", true},
        {"qualification", "pending"},
        {"reason_codes", Json::array({"attribution_evidence_unavailable"})},
        {"artifact", jsActual.value("artifact", Json(nullptr))},
        {"observed_at", recheck.m_strCheckedAt.empty()
                            ? jsOverlay.value("decided_at", Json(nullptr))
                            : Json(recheck.m_strCheckedAt)},
        {"observation_status", "unavailable"},
        {"attribution_overlay", true},
        {"credit_record_id", ctStringField(jsOverlay, "record_id")}};
    if (!recheck.m_bVerified || !recheck.m_bGuardsCurrent) {
        if (!recheck.m_strCode.empty()) {
            jsEpisode["reason_codes"] = Json::array({recheck.m_strCode});
        }
        return jsEpisode;
    }
    const Json &jsRecord = recheck.m_jsRecord;
    jsEpisode["recording_status"] =
        ctStringField(jsRecord, "recording_status");
    jsEpisode["delivered"] = ctBoolField(jsRecord, "delivered");
    jsEpisode["qualification"] = ctStringField(jsRecord, "qualification");
    jsEpisode["reason_codes"] =
        jsRecord.value("reason_codes", Json::array());
    jsEpisode["artifact"] = jsRecord.value("artifact", jsEpisode["artifact"]);
    jsEpisode["collection_batch_id"] =
        ctStringField(jsRecord, "collection_batch_id");
    jsEpisode["task_id"] = ctStringField(jsRecord, "task_id");
    jsEpisode["scene_id"] = ctStringField(jsRecord, "scene_id");
    jsEpisode["instruction"] = ctStringField(jsRecord, "instruction");
    jsEpisode["operator_id"] = ctStringField(jsRecord, "operator_id");
    jsEpisode["robot_id"] = ctStringField(jsRecord, "robot_id");
    jsEpisode["started_at"] = jsRecord.value("started_at", Json(nullptr));
    jsEpisode["source_group_id"] =
        jsRecord.value("source_group_id", jsEpisode["source_group_id"]);
    jsEpisode["observed_at"] = recheck.m_strCheckedAt.empty()
        ? jsOverlay.value("decided_at", Json(nullptr))
        : Json(recheck.m_strCheckedAt);
    jsEpisode["observation_status"] = "verified";
    return jsEpisode;
}

std::vector<Json> ctEffectiveEpisodesForRevision(
    MetaState &meta, const Json &jsState, const CtCollections &collections,
    uint64_t u64Revision, const Json &jsTaskRef, const std::vector<Json> &vOverlays,
    const std::function<bool(const std::string &, const Json &)> &fnGuard,
    bool &bAnyOverlayInvalid,
    const CtOverlayRecheckMap *pRechecks = nullptr) {
    (void)meta;
    bAnyOverlayInvalid = false;
    std::vector<Json> vEffective;
    std::set<std::string> setEpisodeIds;
    std::set<std::string> setSources;
    for (const Json &jsEpisode : collections.m_vEpisodes) {
        if (ctEpisodeRevision(jsEpisode) != u64Revision) continue;
        vEffective.push_back(jsEpisode);
        const std::string strEpisodeId = ctStringField(jsEpisode, "episode_id");
        const std::string strSource = ctStringField(jsEpisode, "source_group_id");
        if (!strEpisodeId.empty()) setEpisodeIds.insert(strEpisodeId);
        if (!strSource.empty()) setSources.insert(strSource);
    }
    const std::string strProject = ctStringField(jsState, "project_id");
    for (const Json &jsOverlay : vOverlays) {
        if (ctStringField(jsOverlay, "status") != "resolved" ||
            !ctExactFixedRef(jsOverlay.value("credit_task_ref", Json()), jsTaskRef)) {
            continue;
        }
        const Json jsActual = ctObjectField(jsOverlay, "actual");
        const std::string strEpisodeId = ctStringField(jsActual, "episode_id");
        const std::string strSource = ctStringField(jsActual, "source_group_id");
        if (strEpisodeId.empty() || !ctIsSha256(strSource) ||
            setEpisodeIds.contains(strEpisodeId) || setSources.contains(strSource)) {
            continue;
        }
        setEpisodeIds.insert(strEpisodeId);
        setSources.insert(strSource);
        const auto iterRecheck =
            pRechecks == nullptr
                ? CtOverlayRecheckMap::const_iterator{}
                : pRechecks->find(ctStringField(jsOverlay, "record_id"));
        if (pRechecks != nullptr && iterRecheck != pRechecks->end()) {
            if (!iterRecheck->second.m_bVerified ||
                !iterRecheck->second.m_bGuardsCurrent) {
                bAnyOverlayInvalid = true;
            }
            vEffective.push_back(ctAttributionOverlayRawEpisodeRechecked(
                jsOverlay, iterRecheck->second, jsTaskRef));
            continue;
        }
        if (pRechecks != nullptr) {
            // 调用方要求逐个复核，但没有该 overlay 的复核结果：不得沿用旧合格。
            bAnyOverlayInvalid = true;
            CtOverlayRecheck missing;
            missing.m_strCode = "attribution_recheck_missing";
            missing.m_strCheckedAt = ctStringField(jsOverlay, "decided_at");
            vEffective.push_back(
                ctAttributionOverlayRawEpisodeRechecked(jsOverlay, missing, jsTaskRef));
            continue;
        }
        const Json jsGuards = ctObjectField(jsOverlay, "guards");
        const bool bCurrent =
            jsGuards.is_object() && ctBoolField(jsGuards, "complete") && fnGuard &&
            fnGuard(strProject, jsGuards);
        if (!bCurrent) bAnyOverlayInvalid = true;
        vEffective.push_back(ctAttributionOverlayRawEpisode(jsOverlay, jsTaskRef, bCurrent));
    }
    return vEffective;
}

Json ctOverlayRecheckDigestPayload(const Json &jsRecheck) {
    Json js = jsRecheck;
    js.erase("digest");
    return js;
}

Json ctOverlayRecheckToJson(const CtOverlayRecheck &recheck) {
    Json js = {
        {"record_id", recheck.m_strRecordId},
        {"content_sha256", recheck.m_strContentSha256},
        {"episode_id", recheck.m_strEpisodeId},
        {"source_group_id", recheck.m_strSourceGroupId},
        {"credit_task_ref", recheck.m_jsCreditTaskRef},
        {"resolved_task_ref", recheck.m_jsResolvedTaskRef},
        {"resolved_order_ref", recheck.m_jsResolvedOrderRef},
        {"artifact", recheck.m_jsArtifact},
        {"status", recheck.m_strStatus},
        {"code", recheck.m_strCode},
        {"checked_at", recheck.m_strCheckedAt}};
    if (recheck.m_bVerified) {
        js["record"] = recheck.m_jsRecord;
        js["guards"] = recheck.m_jsGuards;
    }
    js["digest"] = sha256Hex(canonicalJson(ctOverlayRecheckDigestPayload(js)));
    return js;
}

CtOverlayRecheck ctOverlayRecheckUnavailable(const Json &jsOverlay,
                                             const std::string &strCode,
                                             const std::string &strCheckedAt) {
    CtOverlayRecheck recheck;
    recheck.m_bPresent = true;
    recheck.m_strStatus = "unavailable";
    recheck.m_strCode = strCode;
    recheck.m_strCheckedAt = strCheckedAt;
    recheck.m_strRecordId = ctStringField(jsOverlay, "record_id");
    recheck.m_strContentSha256 = ctStringField(jsOverlay, "content_sha256");
    const Json jsActual = ctObjectField(jsOverlay, "actual");
    recheck.m_strEpisodeId = ctStringField(jsActual, "episode_id");
    recheck.m_strSourceGroupId = ctStringField(jsActual, "source_group_id");
    recheck.m_jsCreditTaskRef = jsOverlay.value("credit_task_ref", Json(nullptr));
    recheck.m_jsResolvedTaskRef = jsOverlay.value("resolved_task_ref", Json(nullptr));
    recheck.m_jsResolvedOrderRef = jsOverlay.value("resolved_order_ref", Json(nullptr));
    recheck.m_jsArtifact = jsActual.value("artifact", Json(nullptr));
    return recheck;
}

CtOverlayRecheck ctOverlayRecheckFromPrepared(
    const Json &jsOverlay, const Json &jsPreparedBody, const std::string &strProject,
    const std::string &strCheckedAt,
    const std::function<bool(const std::string &, const Json &)> &fnGuard) {
    CtOverlayRecheck recheck = ctOverlayRecheckUnavailable(
        jsOverlay, "reference_mismatch", strCheckedAt);
    recheck.m_strStatus = "invalid";
    const Json jsRecord = ctObjectField(jsPreparedBody, "record");
    const Json jsGuards = ctObjectField(jsPreparedBody, "guards");
    if (jsRecord.empty() || !ctGuardsComplete(jsGuards) ||
        !ctSameFixedArtifact(ctObjectField(jsRecord, "artifact"), recheck.m_jsArtifact) ||
        ctStringField(jsRecord, "episode_id") != recheck.m_strEpisodeId ||
        ctStringField(jsRecord, "source_group_id") != recheck.m_strSourceGroupId ||
        !ctExactFixedRef(jsRecord.value("collection_task_ref", Json()),
                         recheck.m_jsResolvedTaskRef) ||
        !ctExactFixedRef(jsRecord.value("execution_order_ref", Json()),
                         recheck.m_jsResolvedOrderRef)) {
        return recheck;
    }
    recheck.m_bVerified = true;
    recheck.m_strStatus = "verified";
    recheck.m_strCode.clear();
    recheck.m_jsRecord = jsRecord;
    recheck.m_jsGuards = jsGuards;
    recheck.m_bGuardsCurrent = fnGuard && fnGuard(strProject, jsGuards);
    return recheck;
}

CtOutcome ctParseOverlayRechecks(const Json &jsRechecks, CtOverlayRecheckMap &mapOut) {
    mapOut.clear();
    if (jsRechecks.is_null()) return CtOutcome::success(Json::object());
    if (!jsRechecks.is_array()) {
        return CtOutcome::failure("invalid_request",
                                  "attribution_overlay_rechecks 必须是数组");
    }
    if (jsRechecks.size() > kCtMaxAttributionOverlays) {
        return CtOutcome::failure("capacity_exceeded",
                                  "归属复核记录数量超过上限");
    }
    for (const Json &jsEntry : jsRechecks) {
        if (!jsEntry.is_object()) {
            return CtOutcome::failure("invalid_request", "归属复核条目必须是对象");
        }
        const std::string strDigest = ctStringField(jsEntry, "digest");
        if (strDigest.empty() ||
            strDigest != sha256Hex(canonicalJson(ctOverlayRecheckDigestPayload(jsEntry)))) {
            return CtOutcome::failure("reference_mismatch",
                                      "归属复核摘要不一致");
        }
        CtOverlayRecheck recheck;
        recheck.m_bPresent = true;
        recheck.m_strRecordId = ctStringField(jsEntry, "record_id");
        recheck.m_strContentSha256 = ctStringField(jsEntry, "content_sha256");
        recheck.m_strEpisodeId = ctStringField(jsEntry, "episode_id");
        recheck.m_strSourceGroupId = ctStringField(jsEntry, "source_group_id");
        recheck.m_jsCreditTaskRef = jsEntry.value("credit_task_ref", Json(nullptr));
        recheck.m_jsResolvedTaskRef = jsEntry.value("resolved_task_ref", Json(nullptr));
        recheck.m_jsResolvedOrderRef = jsEntry.value("resolved_order_ref", Json(nullptr));
        recheck.m_jsArtifact = jsEntry.value("artifact", Json(nullptr));
        recheck.m_strStatus = ctStringField(jsEntry, "status");
        recheck.m_strCode = ctStringField(jsEntry, "code");
        recheck.m_strCheckedAt = ctStringField(jsEntry, "checked_at");
        if (!ctValidAttributionRecordId(recheck.m_strRecordId) ||
            !ctIsSha256(recheck.m_strContentSha256) ||
            !parseRfc3339(recheck.m_strCheckedAt).has_value()) {
            return CtOutcome::failure("invalid_request",
                                      "归属复核条目身份字段无效");
        }
        if (recheck.m_strStatus == "verified") {
            recheck.m_jsRecord = ctObjectField(jsEntry, "record");
            recheck.m_jsGuards = ctObjectField(jsEntry, "guards");
            if (recheck.m_jsRecord.empty() || !ctGuardsComplete(recheck.m_jsGuards) ||
                !ctSameFixedArtifact(ctObjectField(recheck.m_jsRecord, "artifact"),
                                     recheck.m_jsArtifact) ||
                ctStringField(recheck.m_jsRecord, "episode_id") !=
                    recheck.m_strEpisodeId ||
                ctStringField(recheck.m_jsRecord, "source_group_id") !=
                    recheck.m_strSourceGroupId ||
                !ctExactFixedRef(recheck.m_jsRecord.value("collection_task_ref", Json()),
                                 recheck.m_jsResolvedTaskRef) ||
                !ctExactFixedRef(recheck.m_jsRecord.value("execution_order_ref", Json()),
                                 recheck.m_jsResolvedOrderRef)) {
                return CtOutcome::failure("reference_mismatch",
                                          "归属复核记录与固定引用不一致");
            }
            recheck.m_bVerified = true;
            recheck.m_bGuardsCurrent = true;
        } else if (recheck.m_strStatus == "unavailable" ||
                   recheck.m_strStatus == "invalid") {
            if (!recheck.m_jsRecord.empty() || !recheck.m_jsGuards.empty()) {
                return CtOutcome::failure("invalid_request",
                                          "未验证复核不得携带 record/guards");
            }
        } else {
            return CtOutcome::failure("invalid_request",
                                      "归属复核 status 必须是 verified/unavailable/invalid");
        }
        if (!mapOut.emplace(recheck.m_strRecordId, std::move(recheck)).second) {
            return CtOutcome::failure("invalid_request", "归属复核 record_id 重复");
        }
    }
    return CtOutcome::success(Json::object());
}

CtOutcome ctValidateOverlayRechecksAgainstOverlays(
    CtOverlayRecheckMap &mapRechecks, const std::vector<Json> &vOverlays,
    const Json &jsTaskRef, const std::string &strProject,
    const std::function<bool(const std::string &, const Json &)> &fnGuard,
    bool bStrict) {
    std::set<std::string> setSeen;
    for (const Json &jsOverlay : vOverlays) {
        if (ctStringField(jsOverlay, "status") != "resolved" ||
            !ctExactFixedRef(jsOverlay.value("credit_task_ref", Json()), jsTaskRef)) {
            continue;
        }
        const std::string strRecordId = ctStringField(jsOverlay, "record_id");
        const Json jsActual = ctObjectField(jsOverlay, "actual");
        auto iter = mapRechecks.find(strRecordId);
        if (iter == mapRechecks.end()) {
            if (bStrict) {
                return CtOutcome::failure(
                    "evidence_unavailable",
                    "结项前必须重新核验全部归属覆盖行",
                    {{"record_id", strRecordId}});
            }
            CtOverlayRecheck missing =
                ctOverlayRecheckUnavailable(jsOverlay, "attribution_recheck_missing",
                                            ctStringField(jsOverlay, "decided_at"));
            missing.m_strCheckedAt = ctStringField(jsOverlay, "decided_at");
            mapRechecks.emplace(strRecordId, std::move(missing));
            continue;
        }
        CtOverlayRecheck &recheck = iter->second;
        setSeen.insert(strRecordId);
        if (recheck.m_strContentSha256 !=
                ctStringField(jsOverlay, "content_sha256") ||
            recheck.m_strEpisodeId != ctStringField(jsActual, "episode_id") ||
            recheck.m_strSourceGroupId !=
                ctStringField(jsActual, "source_group_id") ||
            !ctExactFixedRef(recheck.m_jsCreditTaskRef,
                             jsOverlay.value("credit_task_ref", Json())) ||
            !ctExactFixedRef(recheck.m_jsResolvedTaskRef,
                             jsOverlay.value("resolved_task_ref", Json())) ||
            !ctExactFixedRef(recheck.m_jsResolvedOrderRef,
                             jsOverlay.value("resolved_order_ref", Json())) ||
            !ctSameFixedArtifact(recheck.m_jsArtifact,
                                 jsActual.value("artifact", Json()))) {
            return CtOutcome::failure(
                "reference_mismatch", "归属复核与持久化覆盖行不一致",
                {{"record_id", strRecordId}});
        }
        if (recheck.m_bVerified && fnGuard &&
            !fnGuard(strProject, recheck.m_jsGuards)) {
            recheck.m_bVerified = false;
            recheck.m_bGuardsCurrent = false;
            recheck.m_strCode = "evidence_changed";
            if (bStrict) {
                return CtOutcome::failure(
                    "evidence_changed", "归属覆盖行复核守卫已变化",
                    {{"record_id", strRecordId}});
            }
        }
        if (bStrict && !recheck.m_bVerified) {
            return CtOutcome::failure(
                "evidence_unavailable", "归属覆盖行复核未通过，不能结项",
                {{"record_id", strRecordId}, {"code", recheck.m_strCode}});
        }
    }
    for (const auto &[strRecordId, recheck] : mapRechecks) {
        if (!setSeen.contains(strRecordId)) {
            return CtOutcome::failure(
                "reference_mismatch", "归属复核记录不属于当前生效覆盖行",
                {{"record_id", strRecordId}});
        }
    }
    return CtOutcome::success(Json::object());
}

Json ctEpisodeForDetail(const Json &jsEpisode) {
    Json jsOut = {{"episode_id", ctStringField(jsEpisode, "episode_id")},
                  {"execution_order_id", ctStringField(jsEpisode, "execution_order_id")},
                  {"recording_status", ctStringField(jsEpisode, "recording_status")},
                  {"delivered", ctBoolField(jsEpisode, "delivered")},
                  {"qualification", ctStringField(jsEpisode, "qualification")},
                  {"reason_codes", jsEpisode.value("reason_codes", Json::array())},
                  {"artifact", jsEpisode.value("artifact", Json(nullptr))},
                  {"collection_batch_id", ctStringField(jsEpisode, "collection_batch_id")},
                  {"task_id", ctStringField(jsEpisode, "task_id")},
                  {"scene_id", ctStringField(jsEpisode, "scene_id")},
                  {"instruction", ctStringField(jsEpisode, "instruction")},
                  {"operator_id", ctStringField(jsEpisode, "operator_id")},
                  {"robot_id", ctStringField(jsEpisode, "robot_id")},
                  {"started_at", jsEpisode.value("started_at", Json(nullptr))},
                  {"source_group_id", jsEpisode.value("source_group_id", Json(nullptr))},
                  {"observed_at", jsEpisode.value("observed_at", Json(nullptr))},
                  {"observation_status", ctStringField(jsEpisode, "observation_status")}};
    if (jsEpisode.contains("last_observation_attempt_at")) {
        jsOut["last_observation_attempt_at"] =
            jsEpisode.value("last_observation_attempt_at", Json(nullptr));
    }
    if (jsEpisode.contains("observation_error")) {
        jsOut["observation_error"] = jsEpisode.value("observation_error", Json(nullptr));
    }
    // 只给 r2+ 增加修订标签，保持 cv17/r1 Episode/结项证据的既有形状与摘要口径。
    if (ctEpisodeRevision(jsEpisode) > 1) {
        jsOut["task_revision"] = ctEpisodeRevision(jsEpisode);
    }
    return jsOut;
}

Json ctOrderForDetail(const Json &jsOrder) {
    Json jsOut = {{"execution_order_id", ctStringField(jsOrder, "execution_order_id")},
                  {"ref", ctOrderRef(jsOrder)},
                  {"operator_id", ctStringField(jsOrder, "operator_id")},
                  {"robot_id", ctStringField(jsOrder, "robot_id")},
                  {"allocated_count", ctUnsignedField(jsOrder, "allocated_count")},
                  {"planned_start_at", jsOrder.value("planned_start_at", Json(nullptr))},
                  {"planned_end_at", jsOrder.value("planned_end_at", Json(nullptr))},
                  {"status", ctStringField(jsOrder, "status")},
                  {"disposition", jsOrder.value("disposition", Json(nullptr))},
                  {"disposition_reason", jsOrder.value("disposition_reason", Json(nullptr))},
                  {"disposed_at", jsOrder.value("disposed_at", Json(nullptr))},
                  {"created_at", ctStringField(jsOrder, "created_at")},
                  {"reported_attempt_count",
                   jsOrder.value("reported_attempt_count", Json(nullptr))},
                  {"reported_saved_count",
                   jsOrder.value("reported_saved_count", Json(nullptr))},
                  {"coverage", jsOrder.value("coverage", Json("unknown"))},
                  {"reported_at", jsOrder.value("reported_at", Json(nullptr))},
                  {"report_record_id",
                   jsOrder.value("report_record_id", Json(nullptr))},
                  {"report_event_seq",
                   jsOrder.value("report_event_seq", Json(nullptr))},
                  {"report_supersedes_report_id",
                   jsOrder.value("report_supersedes_report_id", Json(nullptr))},
                  {"report_attempt_ids",
                   jsOrder.value("report_attempt_ids", Json(nullptr))},
                  {"report_producer",
                   jsOrder.value("report_producer", Json(nullptr))},
                  {"report_transfer_id",
                   jsOrder.value("report_transfer_id", Json(nullptr))},
                  {"report_only", jsOrder.value("report_only", false)}};
    if (ctOrderRevision(jsOrder) > 1) {
        jsOut["task_revision"] = ctOrderRevision(jsOrder);
    }
    if (jsOrder.contains("collection_task_ref")) {
        jsOut["collection_task_ref"] = jsOrder["collection_task_ref"];
    }
    return jsOut;
}

Json ctBuildDetail(const Json &jsState, const CtCollections &collections,
                   uint64_t u64ViewRevision = 0,
                   const Json &jsRevisionBody = Json::object(),
                   const std::string &strRevisionStatus = std::string(),
                   std::optional<Json> optConfirmedAt = std::nullopt) {
    const bool bScoped = u64ViewRevision > 0;
    const Json &jsReq = (bScoped && jsRevisionBody.is_object() && !jsRevisionBody.empty())
        ? jsRevisionBody
        : jsState;
    const Json jsRef = bScoped
        ? jsReq.value("ref", ctTaskRef(jsState))
        : ctTaskRef(jsState);
    const uint64_t u64Target = bScoped ? ctUnsignedField(jsReq, "target_count")
                                       : ctUnsignedField(jsState, "target_count");

    Json jsOrders = Json::array();
    const std::set<std::string> setSupersededOrders =
        ctSupersededOrderIds(collections.m_vOrders);
    std::map<std::string, uint64_t> mapObservedAttempts;
    for (const Json &jsEpisode : collections.m_vEpisodes) {
        if (bScoped && ctEpisodeRevision(jsEpisode) != u64ViewRevision) continue;
        ++mapObservedAttempts[ctStringField(jsEpisode, "execution_order_id")];
    }
    for (const Json &jsOrder : collections.m_vOrders) {
        if (bScoped && ctOrderRevision(jsOrder) != u64ViewRevision) continue;
        Json jsOrderOut = ctOrderForDetail(jsOrder);
        if (setSupersededOrders.contains(
                ctStringField(jsOrder, "execution_order_id"))) {
            jsOrderOut["superseded"] = true;
        }
        // 只读投影：已观察尝试数、分配剩余与人类报告总数缺失时的 unknown 覆盖；
        // 不改变任何复制计数或资格结论。
        const std::string strOrderId = ctStringField(jsOrder, "execution_order_id");
        const uint64_t u64Observed =
            mapObservedAttempts.contains(strOrderId) ? mapObservedAttempts[strOrderId] : 0;
        const uint64_t u64Allocated = ctUnsignedField(jsOrder, "allocated_count");
        jsOrderOut["observed_attempt_count"] = u64Observed;
        jsOrderOut["remaining_allocated_count"] =
            u64Allocated > u64Observed ? u64Allocated - u64Observed : 0;
        jsOrderOut["reported_attempt_count"] =
            jsOrder.value("reported_attempt_count", Json(nullptr));
        jsOrderOut["reported_saved_count"] =
            jsOrder.value("reported_saved_count", Json(nullptr));
        jsOrderOut["coverage"] = jsOrder.value("coverage", Json("unknown"));
        jsOrderOut["reported_at"] =
            jsOrder.value("reported_at", Json(nullptr));
        jsOrderOut["report_record_id"] =
            jsOrder.value("report_record_id", Json(nullptr));
        jsOrderOut["report_event_seq"] =
            jsOrder.value("report_event_seq", Json(nullptr));
        jsOrderOut["report_supersedes_report_id"] =
            jsOrder.value("report_supersedes_report_id", Json(nullptr));
        jsOrderOut["report_attempt_ids"] =
            jsOrder.value("report_attempt_ids", Json(nullptr));
        jsOrderOut["report_producer"] =
            jsOrder.value("report_producer", Json(nullptr));
        jsOrderOut["report_transfer_id"] =
            jsOrder.value("report_transfer_id", Json(nullptr));
        jsOrderOut["report_only"] = jsOrder.value("report_only", false);
        jsOrders.push_back(std::move(jsOrderOut));
    }
    Json jsEpisodes = Json::array();
    for (const Json &jsEpisode : collections.m_vEpisodes) {
        if (bScoped && ctEpisodeRevision(jsEpisode) != u64ViewRevision) continue;
        jsEpisodes.push_back(ctEpisodeForDetail(jsEpisode));
    }
    Json jsClosures = Json::array();
    for (const Json &jsClosure : collections.m_vClosures) {
        if (bScoped && ctClosureRevision(jsClosure) != u64ViewRevision) continue;
        jsClosures.push_back(jsClosure);
    }
    const Json jsCounts = bScoped
        ? ctComputeCounts(jsState, collections.m_vOrders, collections.m_vEpisodes,
                          u64ViewRevision, u64Target)
        : ctComputeCounts(jsState, collections.m_vOrders, collections.m_vEpisodes);
    bool bTargetMet = false;
    if (bScoped) {
        bTargetMet = u64ViewRevision == ctActiveRevision(jsState)
            ? ctUnsignedField(jsState, "target_met") != 0
            : ctUnsignedField(jsCounts, "qualified_count") >= u64Target;
    } else {
        bTargetMet = ctUnsignedField(jsState, "target_met") != 0;
    }

    const bool bShowCurrentObservation = !bScoped ||
        u64ViewRevision == ctActiveRevision(jsState);
    Json jsOut = {{"collection_task_id", ctStringField(jsState, "collection_task_id")},
                  {"revision", bScoped ? u64ViewRevision : uint64_t{1}},
                  {"ref", jsRef},
                  {"state_version", ctUnsignedField(jsState, "state_version")},
                  {"status", ctStringField(jsState, "status")},
                  {"task_id", ctStringField(jsReq, "task_id")},
                  {"scene_id", ctStringField(jsReq, "scene_id")},
                  {"instruction", ctStringField(jsReq, "instruction")},
                  {"owner_id", ctStringField(jsReq, "owner_id")},
                  {"target_count", u64Target},
                  {"reason", ctStringField(jsReq, "reason")},
                  {"created_at", ctStringField(jsState, "created_at")},
                  {"updated_at", ctStringField(jsState, "updated_at")},
                  {"confirmed_at", optConfirmedAt.has_value()
                       ? *optConfirmedAt
                       : jsState.value("confirmed_at", Json(nullptr))},
                  {"orders", jsOrders},
                  {"episodes", jsEpisodes},
                  {"counts", jsCounts},
                  {"target_met", bTargetMet},
                  {"observed_at", bShowCurrentObservation
                       ? jsState.value("last_full_observed_at", Json(nullptr))
                       : Json(nullptr)},
                  {"observation_complete", bShowCurrentObservation &&
                       jsState.contains("observation_complete")
                       ? jsState.value("observation_complete", Json(nullptr))
                       : Json(nullptr)},
                  {"observation_status", bShowCurrentObservation &&
                       jsState.contains("observation_status")
                       ? jsState.value("observation_status", Json(nullptr))
                       : Json(nullptr)},
                  {"closures", jsClosures}};
    if (jsState.contains("equipment_status_asserted")) {
        jsOut["equipment_status_asserted"] =
            jsState["equipment_status_asserted"];
    }
    if (jsState.contains("cancel_counts")) {
        jsOut["cancel_counts"] = jsState["cancel_counts"];
        jsOut["cancel_observed_at"] =
            jsState.value("cancel_observed_at", Json(nullptr));
    }
    if (jsReq.contains("source")) jsOut["source"] = jsReq["source"];
    if (bScoped) {
        jsOut["active_revision"] = ctActiveRevision(jsState);
        jsOut["revision_status"] = strRevisionStatus;
        jsOut["revision_created_at"] = jsReq.value("created_at", Json(nullptr));
    }
    // 复采额度标记是任务级不可变事实；只在当前生效修订视图暴露，避免历史修订
    // 视图把后来的额度误认为该修订自己的目标。
    if (jsState.contains("recollection_allocation") &&
        (!bScoped || u64ViewRevision == ctActiveRevision(jsState))) {
        jsOut["recollection_allocation"] = jsState["recollection_allocation"];
    }
    // 结算记录是任务级终态事实；只在当前生效修订视图暴露，取消/缺额结项后客户端
    // 可直接核对 released_count 与 mode，不必从审计记录反推。
    if (jsState.contains("recollection_settlement") &&
        (!bScoped || u64ViewRevision == ctActiveRevision(jsState))) {
        jsOut["recollection_settlement"] = jsState["recollection_settlement"];
    }
    return jsOut;
}

// ---- 证据观察归一化与复核 ----

struct CtObservationResult {
    bool m_bOk = false;
    std::string m_strCode;
    std::string m_strMessage;
    Json m_jsObservation = Json::object();
};

bool ctSameCanonicalRef(const Json &jsActual, const Json &jsExpected, const char *szIdField) {
    if (!jsActual.is_object() || !jsExpected.is_object()) return false;
    if (ctStringField(jsActual, szIdField) != ctStringField(jsExpected, szIdField)) return false;
    if (ctUnsignedField(jsActual, "revision") !=
        ctUnsignedField(jsExpected, "revision")) {
        return false;
    }
    return ctStringField(jsActual, "sha256") == ctStringField(jsExpected, "sha256");
}

// Leader 与 apply 共用的确定性归一化：只采信证据单元已核验的固定记录，并再次比对
// 任务/执行单固定引用、真实指令、实际人员/设备、任务/场景与开始时间。
CtObservationResult ctNormalizeObservation(const Json &jsState, const Json &jsOrder,
                                           const Json &jsRequestArtifact,
                                           const Json &jsPrepared, const std::string &strObservedAt) {
    const Json jsRecord = ctObjectField(jsPrepared, "record");
    const Json jsGuards = ctObjectField(jsPrepared, "guards");
    if (jsRecord.empty() || jsGuards.empty()) {
        return {false, "evidence_unavailable", "证据准备结果缺少 record/guards", Json::object()};
    }
    const std::string strEpisodeId = ctStringField(jsRecord, "episode_id");
    if (!ctValidEpisodeId(strEpisodeId)) {
        return {false, "invalid_evidence", "Episode 缺少稳定身份", Json::object()};
    }
    const std::string strRecording = ctStringField(jsRecord, "recording_status");
    if (strRecording != "saved" && strRecording != "not_saved") {
        return {false, "invalid_evidence", "recording_status 必须是 saved/not_saved",
                Json::object()};
    }
    if (!jsRecord.contains("delivered") || !jsRecord["delivered"].is_boolean()) {
        return {false, "invalid_evidence", "证据缺少 delivered 布尔结论", Json::object()};
    }
    const bool bDelivered = jsRecord["delivered"].get<bool>();
    if (strRecording == "not_saved" && bDelivered) {
        return {false, "invalid_evidence", "未保存尝试不能声称已交付", Json::object()};
    }
    const std::string strQualification = ctStringField(jsRecord, "qualification");
    if (strQualification != "qualified" && strQualification != "pending" &&
        strQualification != "rejected" && strQualification != "excluded") {
        return {false, "invalid_evidence", "qualification 取值无效", Json::object()};
    }
    if (!bDelivered && strQualification == "qualified") {
        return {false, "invalid_evidence", "未交付尝试不能自填合格", Json::object()};
    }
    const Json jsReasonCodes = jsRecord.value("reason_codes", Json::array());
    if (!jsReasonCodes.is_array() || jsReasonCodes.size() > kCtMaxReasonCodes) {
        return {false, "invalid_evidence", "reason_codes 必须是数组且不超过上限",
                Json::object()};
    }
    for (const Json &jsCode : jsReasonCodes) {
        if (!jsCode.is_string() || jsCode.get<std::string>().size() > kCtMaxIdBytes) {
            return {false, "invalid_evidence", "reason_codes 条目无效", Json::object()};
        }
    }

    const std::string strTaskId = ctStringField(jsRecord, "task_id");
    const std::string strSceneId = ctStringField(jsRecord, "scene_id");
    const std::string strInstruction = ctStringField(jsRecord, "instruction");
    const std::string strOperator = ctStringField(jsRecord, "operator_id");
    const std::string strRobot = ctStringField(jsRecord, "robot_id");
    if (strTaskId != ctStringField(jsState, "task_id") ||
        strSceneId != ctStringField(jsState, "scene_id") ||
        strInstruction != ctStringField(jsState, "instruction")) {
        return {false, "reference_mismatch", "Episode 的 task_id/scene_id/instruction 与任务不符",
                Json::object()};
    }
    if (strOperator != ctStringField(jsOrder, "operator_id") ||
        strRobot != ctStringField(jsOrder, "robot_id")) {
        return {false, "reference_mismatch", "Episode 的实际操作员/机器人与执行单不符",
                Json::object()};
    }
    const Json jsTaskRef = ctTaskRef(jsState);
    const Json jsOrderRef = ctOrderRef(jsOrder);
    if (!jsTaskRef.is_object() ||
        !ctSameCanonicalRef(jsRecord.value("collection_task_ref", Json()),
                            jsTaskRef, "collection_task_id")) {
        return {false, "reference_mismatch", "Episode 的采集任务固定引用与目标不符",
                Json::object()};
    }
    if (!jsOrderRef.is_object() ||
        !ctSameCanonicalRef(jsRecord.value("execution_order_ref", Json()),
                            jsOrderRef, "execution_order_id")) {
        return {false, "reference_mismatch", "Episode 的执行单固定引用与目标不符",
                Json::object()};
    }

    const std::string strStartedAt = ctStringField(jsRecord, "started_at");
    const auto optStarted = parseRfc3339(strStartedAt);
    const auto optConfirmed = parseRfc3339(ctStringField(jsState, "confirmed_at"));
    const auto optOrderCreated = parseRfc3339(ctStringField(jsOrder, "created_at"));
    if (!optStarted.has_value() || !optConfirmed.has_value() ||
        !optOrderCreated.has_value()) {
        return {false, "invalid_evidence", "started_at/confirmed_at/created_at 不是有效 RFC3339",
                Json::object()};
    }
    if (*optStarted < *optConfirmed || *optStarted < *optOrderCreated) {
        return {false, "invalid_evidence", "Episode 开始时间早于任务确认或执行单创建",
                Json::object()};
    }

    const std::string strSourceGroupId = ctStringField(jsRecord, "source_group_id");
    if (!strSourceGroupId.empty() && !ctIsSha256(strSourceGroupId)) {
        return {false, "invalid_evidence", "source_group_id 必须是 64 位小写十六进制",
                Json::object()};
    }
    if (bDelivered && !ctIsSha256(strSourceGroupId)) {
        return {false, "invalid_evidence", "已交付 Episode 缺少可核验的原始同源摘要",
                Json::object()};
    }

    Json jsArtifact = ctObjectField(jsRecord, "artifact");
    if (ctValidArtifactShape(jsArtifact) && ctValidArtifactShape(jsRequestArtifact)) {
        if (ctStringField(jsArtifact, "package_id") !=
                ctStringField(jsRequestArtifact, "package_id") ||
            ctUnsignedField(jsArtifact, "version") !=
                ctUnsignedField(jsRequestArtifact, "version") ||
            ctStringField(jsArtifact, "path") !=
                ctStringField(jsRequestArtifact, "path") ||
            ctStringField(jsArtifact, "sha256") !=
                ctStringField(jsRequestArtifact, "sha256")) {
            return {false, "reference_mismatch", "证据 artifact 与请求固定引用不一致",
                    Json::object()};
        }
    } else if (ctValidArtifactShape(jsRequestArtifact)) {
        jsArtifact = jsRequestArtifact;
    } else {
        return {false, "invalid_evidence", "证据 artifact 固定引用不完整", Json::object()};
    }

    Json jsObservation = {
        {"episode_id", strEpisodeId},
        {"execution_order_id", ctStringField(jsOrder, "execution_order_id")},
        {"collection_batch_id", ctStringField(jsRecord, "collection_batch_id")},
        {"recording_status", strRecording},
        {"task_id", strTaskId},
        {"scene_id", strSceneId},
        {"instruction", strInstruction},
        {"operator_id", strOperator},
        {"robot_id", strRobot},
        {"started_at", formatRfc3339(*optStarted)},
        {"collection_task_ref", jsTaskRef},
        {"execution_order_ref", jsOrderRef},
        {"source_group_id", strSourceGroupId.empty() ? Json(nullptr) : Json(strSourceGroupId)},
        {"delivered", bDelivered},
        {"qualification", strQualification},
        {"reason_codes", jsReasonCodes},
        {"artifact", jsArtifact},
        {"guards", jsGuards},
        {"observed_at", strObservedAt},
        {"last_observation_attempt_at", strObservedAt},
        {"observation_status", "verified"}};
    return {true, std::string(), std::string(), std::move(jsObservation)};
}

bool ctGuardsComplete(const Json &jsGuards) {
    return jsGuards.is_object() && ctBoolField(jsGuards, "complete");
}

// 同一尝试的稳定事实（不含可随证据到齐更新的交付/合格结论与 artifact）。
bool ctStableFactsMatch(const Json &jsObservation, const Json &jsStored,
                        std::string &strReason) {
    const auto fnField = [&](const char *szField, bool bAllowMissingBoth) {
        const Json jsNew = jsObservation.value(szField, Json(nullptr));
        const Json jsOld = jsStored.value(szField, Json(nullptr));
        if (bAllowMissingBoth && jsNew.is_null() && jsOld.is_null()) return true;
        return jsNew == jsOld;
    };
    if (ctStringField(jsObservation, "execution_order_id") !=
        ctStringField(jsStored, "execution_order_id")) {
        strReason = "execution_order_id";
        return false;
    }
    if (ctStringField(jsObservation, "task_id") != ctStringField(jsStored, "task_id") ||
        ctStringField(jsObservation, "scene_id") != ctStringField(jsStored, "scene_id") ||
        ctStringField(jsObservation, "instruction") !=
            ctStringField(jsStored, "instruction") ||
        ctStringField(jsObservation, "operator_id") !=
            ctStringField(jsStored, "operator_id") ||
        ctStringField(jsObservation, "robot_id") != ctStringField(jsStored, "robot_id") ||
        ctStringField(jsObservation, "collection_batch_id") !=
            ctStringField(jsStored, "collection_batch_id") ||
        ctStringField(jsObservation, "recording_status") !=
            ctStringField(jsStored, "recording_status")) {
        strReason = "stable_identity";
        return false;
    }
    if (ctStringField(jsObservation, "started_at") !=
        ctStringField(jsStored, "started_at")) {
        strReason = "started_at";
        return false;
    }
    const std::string strNewSource = ctStringField(jsObservation, "source_group_id");
    const std::string strOldSource = ctStringField(jsStored, "source_group_id");
    if (!strOldSource.empty() && strNewSource != strOldSource) {
        strReason = "source_group_id";
        return false;
    }
    (void)fnField;
    return true;
}

// ---- apply 上下文 ----

using CtGuardFn = std::function<bool(const std::string &, const Json &)>;

struct CtContext {
    MetaState &m_meta;
    const std::string &m_strProject;
    const std::string &m_strActor;
    const std::string &m_strOperation;
    const std::string &m_strScopedKey;
    const std::string &m_strCreatedAt;
    int64_t m_i64Now = 0;
    CtGuardFn m_fnGuard;
    // cv18 修订作用域：仅在 v2 apply 中置位。v1 保持 0/false，计数与详情完全沿用
    // cv17 口径，避免历史摘要/响应漂移。
    bool m_bV2 = false;
    // true 当命令经 cv18 collection_task_v2 提交，即使任务尚未迁移修订模型。
    bool m_bV2Command = false;
    bool m_bPlanCommand = false;
    // true 当命令经 cv22 collection_task_order_report_v1 提交：回流
    // reported_done 可携带 collector 声明的 attempt/saved/coverage 汇总。
    bool m_bOrderReportV1 = false;
    // true 当命令经 cv23 collection_task_completion_v1 提交：允许 pending_reference
    // 暂存、原子提升，并执行完成生命周期语义。
    bool m_bCompletionV1 = false;
    // true 当命令经 cv42 collection_task_recollection_settlement_v1 提交：
    // close 允许显式缺额结项，cancel 走复采额度结算；旧 cv17/18/23 语义不变。
    bool m_bRecollectionSettlement = false;
    // true 当命令版本 >= cv49（kRecollectionStrictCloseCommandVersion）：启用严格复采
    // 结项校验、completed/cancelled 取消恢复与严格范围锁定；<=48 保留历史语义。
    bool m_bStrictRecollectionClose = false;
    uint64_t m_u64ActiveRevision = 1;
    Json m_jsActiveRevisionBody = Json::object();
};

CtCollections ctFilterCollectionsForRevision(const CtCollections &collections,
                                              uint64_t u64Revision) {
    CtCollections filtered;
    for (const Json &jsOrder : collections.m_vOrders) {
        if (ctOrderRevision(jsOrder) == u64Revision) filtered.m_vOrders.push_back(jsOrder);
    }
    for (const Json &jsEpisode : collections.m_vEpisodes) {
        if (ctEpisodeRevision(jsEpisode) == u64Revision) {
            filtered.m_vEpisodes.push_back(jsEpisode);
        }
    }
    for (const Json &jsClosure : collections.m_vClosures) {
        if (ctClosureRevision(jsClosure) == u64Revision) {
            filtered.m_vClosures.push_back(jsClosure);
        }
    }
    return filtered;
}

Json ctComputeCountsForContext(const CtContext &ctx, const Json &jsState,
                               const CtCollections &collections,
                               const CtOverlayRecheckMap *pRechecks = nullptr) {
    const uint64_t u64Revision = ctx.m_bV2 ? ctx.m_u64ActiveRevision
                                           : ctActiveRevision(jsState);
    const Json jsTaskRef = ctx.m_bV2
        ? ctx.m_jsActiveRevisionBody.value("ref", Json())
        : ctTaskRef(jsState);
    std::vector<Json> vOverlays;
    const bool bOverlaysLoaded = ctLoadAttributionOverlays(
        ctx.m_meta, ctx.m_strProject,
        ctStringField(jsState, "collection_task_id"), vOverlays);
    if (!bOverlaysLoaded || vOverlays.empty()) {
        if (!ctx.m_bV2) {
            return ctComputeCounts(jsState, collections.m_vOrders,
                                   collections.m_vEpisodes);
        }
        const uint64_t u64Target =
            ctUnsignedField(ctx.m_jsActiveRevisionBody, "target_count", 0);
        return ctComputeCounts(jsState, collections.m_vOrders,
                               collections.m_vEpisodes, u64Revision, u64Target);
    }
    bool bAnyOverlayInvalid = false;
    const std::vector<Json> vEffective = ctEffectiveEpisodesForRevision(
        ctx.m_meta, jsState, collections, u64Revision, jsTaskRef, vOverlays,
        ctx.m_fnGuard, bAnyOverlayInvalid, pRechecks);
    std::vector<Json> vOrders;
    for (const Json &jsOrder : collections.m_vOrders) {
        if (ctOrderRevision(jsOrder) == u64Revision) vOrders.push_back(jsOrder);
    }
    const uint64_t u64Target = ctx.m_bV2
        ? ctUnsignedField(ctx.m_jsActiveRevisionBody, "target_count", 0)
        : ctUnsignedField(jsState, "target_count");
    return ctComputeCounts(jsState, vOrders, vEffective, u64Revision, u64Target);
}

void ctUpdateStateCountsForAttribution(CtContext &ctx, Json &jsState,
                                       const CtCollections &collections,
                                       const Json &jsNewOverlay) {
    std::vector<Json> vOverlays;
    if (!ctLoadAttributionOverlays(ctx.m_meta, ctx.m_strProject,
                                   ctStringField(jsState, "collection_task_id"),
                                   vOverlays)) {
        return;
    }
    const std::string strEpisodeId = ctStringField(jsNewOverlay, "episode_id");
    bool bReplaced = false;
    for (Json &jsOverlay : vOverlays) {
        if (ctStringField(jsOverlay, "episode_id") == strEpisodeId) {
            jsOverlay = jsNewOverlay;
            bReplaced = true;
            break;
        }
    }
    if (!bReplaced) vOverlays.push_back(jsNewOverlay);
    const uint64_t u64Revision = ctx.m_bV2 ? ctx.m_u64ActiveRevision
                                           : ctActiveRevision(jsState);
    const Json jsTaskRef = ctx.m_bV2
        ? ctx.m_jsActiveRevisionBody.value("ref", Json())
        : ctTaskRef(jsState);
    bool bAnyInvalid = false;
    const std::vector<Json> vEffective = ctEffectiveEpisodesForRevision(
        ctx.m_meta, jsState, collections, u64Revision, jsTaskRef, vOverlays,
        ctx.m_fnGuard, bAnyInvalid);
    std::vector<Json> vOrders;
    for (const Json &jsOrder : collections.m_vOrders) {
        if (ctOrderRevision(jsOrder) == u64Revision) vOrders.push_back(jsOrder);
    }
    const uint64_t u64Target = ctx.m_bV2
        ? ctUnsignedField(ctx.m_jsActiveRevisionBody, "target_count", 0)
        : ctUnsignedField(jsState, "target_count");
    const Json jsCounts =
        ctComputeCounts(jsState, vOrders, vEffective, u64Revision, u64Target);
    jsState["qualified_count"] = ctUnsignedField(jsCounts, "qualified_count");
    jsState["target_met"] =
        ctUnsignedField(jsCounts, "qualified_count") >=
        ctUnsignedField(jsCounts, "target_count")
            ? uint64_t{1}
            : uint64_t{0};
}

// 逐 Episode 归属投影（当前读模型，仅当前生效修订）：只读持久化 Episode 与
// overlay，不信任调用方。attribution_current 是最近一次持久化决定；
// attribution_effective 表示该决定在当前修订下是否仍计入（resolved 但守卫失效 ->
// pending；no_credit/hold -> false）。
Json ctEpisodeWithAttributionProjection(
    const Json &jsRawEpisode, const Json *pOverlay, const Json &jsTaskRef,
    const std::string &strProject, const CtGuardFn &fnGuard,
    const CtOverlayRecheckMap *pRechecks = nullptr) {
    Json jsOut = ctEpisodeForDetail(jsRawEpisode);
    Json jsOriginalTaskRef = jsRawEpisode.value("collection_task_ref", Json(nullptr));
    Json jsOriginalOrderRef = jsRawEpisode.value("execution_order_ref", Json(nullptr));
    if (pOverlay != nullptr && ctBoolField(jsRawEpisode, "attribution_overlay")) {
        // 覆盖行的原始执行事实来自 resolved 固定引用，而不是 credit 目标。
        jsOriginalTaskRef = pOverlay->value("resolved_task_ref", Json(nullptr));
        jsOriginalOrderRef = pOverlay->value("resolved_order_ref", Json(nullptr));
    }
    jsOut["collection_task_ref"] =
        jsOriginalTaskRef.is_object() ? jsOriginalTaskRef : Json(nullptr);
    jsOut["execution_order_ref"] =
        jsOriginalOrderRef.is_object() ? jsOriginalOrderRef : Json(nullptr);
    const CtOverlayRecheck *pRecheck = nullptr;
    if (pRechecks != nullptr && pOverlay != nullptr) {
        const auto iter =
            pRechecks->find(ctStringField(*pOverlay, "record_id"));
        if (iter != pRechecks->end()) pRecheck = &iter->second;
    }
    Json jsCurrent = nullptr;
    Json jsEffective = {{"credited", false},
                        {"status", "not_attributed"},
                        {"reason_codes", Json::array()},
                        {"credit_task_ref", nullptr}};
    if (pOverlay != nullptr) {
        const std::string strStatus = ctStringField(*pOverlay, "status");
        std::string strDecision = ctStringField(*pOverlay, "decision");
        if (strDecision.empty()) {
            strDecision = strStatus == "resolved"
                ? "resolve"
                : (strStatus == "no_credit" ? "no_credit" : "hold");
        }
        const Json jsCreditRef = pOverlay->value("credit_task_ref", Json(nullptr));
        bool bAffectsCounts = false;
        if (pOverlay->contains("affects_counts")) {
            bAffectsCounts = ctBoolField(*pOverlay, "affects_counts");
        } else {
            bAffectsCounts = strStatus == "resolved";
        }
        jsCurrent = {
            {"record_id", ctStringField(*pOverlay, "record_id")},
            {"status", strStatus},
            {"decision", strDecision},
            {"credit_task_ref", jsCreditRef.is_object() ? jsCreditRef : Json(nullptr)},
            {"affects_counts", bAffectsCounts}};
        if (strStatus == "resolved") {
            if (pRecheck != nullptr) {
                const Json &jsRecord = pRecheck->m_jsRecord;
                const bool bCredited =
                    pRecheck->m_bVerified && pRecheck->m_bGuardsCurrent &&
                    ctExactFixedRef(jsCreditRef, jsTaskRef) &&
                    ctStringField(jsRecord, "recording_status") == "saved" &&
                    ctBoolField(jsRecord, "delivered") &&
                    ctStringField(jsRecord, "qualification") == "qualified";
                std::string strEffectiveStatus = "pending";
                Json jsReasons = Json::array({pRecheck->m_strCode.empty()
                                                  ? "attribution_evidence_unavailable"
                                                  : pRecheck->m_strCode});
                if (bCredited) {
                    strEffectiveStatus = "qualified";
                    jsReasons = Json::array({"attribution_correction"});
                } else if (pRecheck->m_bVerified) {
                    strEffectiveStatus = ctStringField(jsRecord, "qualification");
                    if (strEffectiveStatus.empty()) strEffectiveStatus = "pending";
                    jsReasons = jsRecord.value("reason_codes", Json::array());
                }
                jsEffective = {
                    {"credited", bCredited},
                    {"status", strEffectiveStatus},
                    {"reason_codes", std::move(jsReasons)},
                    {"credit_task_ref", bCredited ? jsCreditRef : Json(nullptr)}};
            } else {
                const Json jsGuards = ctObjectField(*pOverlay, "guards");
                const bool bCredited =
                    ctExactFixedRef(jsCreditRef, jsTaskRef) &&
                    ctGuardsComplete(jsGuards) && fnGuard &&
                    fnGuard(strProject, jsGuards);
                jsEffective = {
                    {"credited", bCredited},
                    {"status", bCredited ? "qualified" : "pending"},
                    {"reason_codes",
                     bCredited ? Json::array({"attribution_correction"})
                               : Json::array({"attribution_evidence_unavailable"})},
                    {"credit_task_ref", bCredited ? jsCreditRef : Json(nullptr)}};
            }
        } else if (strStatus == "no_credit") {
            jsEffective = {{"credited", false},
                           {"status", "no_credit"},
                           {"reason_codes", Json::array({"no_credit"})},
                           {"credit_task_ref", nullptr}};
        } else if (strStatus == "hold") {
            jsEffective = {{"credited", false},
                           {"status", "hold"},
                           {"reason_codes", Json::array({"hold"})},
                           {"credit_task_ref", nullptr}};
        } else {
            jsEffective = {{"credited", false},
                           {"status", "pending"},
                           {"reason_codes", Json::array({"attribution_overlay_invalid"})},
                           {"credit_task_ref", nullptr}};
        }
    }
    jsOut["attribution_current"] = jsCurrent;
    jsOut["attribution_effective"] = jsEffective;
    return jsOut;
}

CtOverlayRecheckMap ctBuildOverlayRechecksFromPrepare(
    const std::string &strProject, const Json &jsTaskRef,
    const std::vector<Json> &vOverlays,
    const std::function<EngineResult(const std::string &, const std::string &,
                                     const Json &)> &fnPrepare,
    const CtGuardFn &fnGuard, const std::string &strCheckedAt) {
    CtOverlayRecheckMap mapRechecks;
    for (const Json &jsOverlay : vOverlays) {
        if (ctStringField(jsOverlay, "status") != "resolved" ||
            !ctExactFixedRef(jsOverlay.value("credit_task_ref", Json()), jsTaskRef)) {
            continue;
        }
        const Json jsActual = ctObjectField(jsOverlay, "actual");
        CtOverlayRecheck recheck;
        try {
            EngineResult prepared = fnPrepare(
                strProject, "collection_episode",
                jsActual.value("artifact", Json::object()));
            if (prepared.m_nStatus == 200) {
                recheck = ctOverlayRecheckFromPrepared(
                    jsOverlay, prepared.m_jsBody, strProject, strCheckedAt, fnGuard);
            } else {
                const Json jsError = prepared.m_jsBody.value("error", Json::object());
                recheck = ctOverlayRecheckUnavailable(
                    jsOverlay,
                    jsError.value("code", std::string("evidence_unavailable")),
                    strCheckedAt);
            }
        } catch (const std::exception &) {
            recheck = ctOverlayRecheckUnavailable(
                jsOverlay, "evidence_unavailable", strCheckedAt);
        }
        mapRechecks[recheck.m_strRecordId] = std::move(recheck);
    }
    return mapRechecks;
}

Json ctBuildDetailWithOverlays(
    MetaState &meta, const Json &jsState, const CtCollections &collections,
    uint64_t u64ViewRevision, const Json &jsRevisionBody,
    const std::string &strRevisionStatus, std::optional<Json> optConfirmedAt,
    const std::function<bool(const std::string &, const Json &)> &fnGuard,
    const CtOverlayRecheckMap *pRechecks = nullptr,
    const std::function<EngineResult(const std::string &, const std::string &,
                                     const Json &)> &fnPrepare = {},
    const std::string &strRecheckAt = std::string()) {
    Json jsDetail = u64ViewRevision > 0
        ? ctBuildDetail(jsState, collections, u64ViewRevision, jsRevisionBody,
                        strRevisionStatus, std::move(optConfirmedAt))
        : ctBuildDetail(jsState, collections);
    const uint64_t u64EffectiveRevision = u64ViewRevision > 0
        ? u64ViewRevision
        : ctActiveRevision(jsState);
    const Json jsTaskRef = u64ViewRevision > 0
        ? jsRevisionBody.value("ref", ctTaskRef(jsState))
        : ctTaskRef(jsState);
    // 归属投影只属于当前生效修订的当前读模型；历史/闭包视图保持原样，避免把
    // 当前决定回写到已关闭证据。
    if (u64EffectiveRevision != ctActiveRevision(jsState)) {
        return jsDetail;
    }
    std::vector<Json> vOverlays;
    if (!ctLoadAttributionOverlays(meta, ctStringField(jsState, "project_id"),
                                   ctStringField(jsState, "collection_task_id"),
                                   vOverlays)) {
        return jsDetail;
    }
    std::map<std::string, const Json *> mapOverlays;
    for (const Json &jsOverlay : vOverlays) {
        mapOverlays[ctStringField(jsOverlay, "episode_id")] = &jsOverlay;
    }
    const auto fnOverlayFor = [&](const std::string &strEpisodeId) -> const Json * {
        const auto iter = mapOverlays.find(strEpisodeId);
        return iter == mapOverlays.end() ? nullptr : iter->second;
    };
    CtOverlayRecheckMap mapLocalRechecks;
    const CtOverlayRecheckMap *pUseRechecks = pRechecks;
    if (pUseRechecks == nullptr && fnPrepare && !vOverlays.empty()) {
        mapLocalRechecks = ctBuildOverlayRechecksFromPrepare(
            ctStringField(jsState, "project_id"), jsTaskRef, vOverlays, fnPrepare,
            fnGuard,
            strRecheckAt.empty() ? nowRfc3339() : strRecheckAt);
        pUseRechecks = &mapLocalRechecks;
    }
    if (vOverlays.empty()) {
        // 无覆盖行也必须给出明确的“未归属”投影，避免 UI 自行推断。
        std::map<std::string, const Json *> mapRaw;
        for (const Json &jsEpisode : collections.m_vEpisodes) {
            if (ctEpisodeRevision(jsEpisode) == u64EffectiveRevision) {
                mapRaw[ctStringField(jsEpisode, "episode_id")] = &jsEpisode;
            }
        }
        for (Json &jsRow : jsDetail["episodes"]) {
            const std::string strEpisodeId = ctStringField(jsRow, "episode_id");
            const auto iter = mapRaw.find(strEpisodeId);
            const Json &jsRaw = iter == mapRaw.end() ? jsRow : *iter->second;
            jsRow = ctEpisodeWithAttributionProjection(
                jsRaw, fnOverlayFor(strEpisodeId), jsTaskRef,
                ctStringField(jsState, "project_id"), fnGuard, pUseRechecks);
        }
        return jsDetail;
    }
    bool bAnyOverlayInvalid = false;
    const std::vector<Json> vEffective = ctEffectiveEpisodesForRevision(
        meta, jsState, collections, u64EffectiveRevision, jsTaskRef, vOverlays,
        fnGuard, bAnyOverlayInvalid, pUseRechecks);
    std::vector<Json> vOrders;
    for (const Json &jsOrder : collections.m_vOrders) {
        if (ctOrderRevision(jsOrder) == u64EffectiveRevision) {
            vOrders.push_back(jsOrder);
        }
    }
    const uint64_t u64Target = ctUnsignedField(jsDetail, "target_count");
    Json jsCounts = ctComputeCounts(jsState, vOrders, vEffective,
                                    u64EffectiveRevision, u64Target);
    jsDetail["episodes"] = Json::array();
    for (const Json &jsEpisode : vEffective) {
        jsDetail["episodes"].push_back(ctEpisodeWithAttributionProjection(
            jsEpisode, fnOverlayFor(ctStringField(jsEpisode, "episode_id")),
            jsTaskRef, ctStringField(jsState, "project_id"), fnGuard, pUseRechecks));
    }
    jsDetail["counts"] = jsCounts;
    jsDetail["target_met"] = ctUnsignedField(jsCounts, "qualified_count") >=
                             ctUnsignedField(jsCounts, "target_count");
    return jsDetail;
}

Json ctBuildDetailForContext(const CtContext &ctx, const Json &jsState,
                             const CtCollections &collections) {
    const uint64_t u64Revision = ctx.m_bV2 ? ctx.m_u64ActiveRevision
                                           : ctActiveRevision(jsState);
    return ctBuildDetailWithOverlays(
        ctx.m_meta, jsState, collections, ctx.m_bV2 ? u64Revision : 0,
        ctx.m_bV2 ? ctx.m_jsActiveRevisionBody : Json::object(),
        ctx.m_bV2 ? "active" : std::string(),
        ctx.m_bV2 ? std::optional<Json>(jsState.value("confirmed_at", Json(nullptr)))
                  : std::nullopt,
        ctx.m_fnGuard);
}

// 在首次修订写入前把当前 r1 要求固化：正文使用状态里已有的精确 r1 ref，绝不重算
// 历史摘要；随后写入 v2 迁移闸门。调用方负责 state_version 递增。
Json ctEnsureRevisionArchive(CtContext &ctx, Json &jsState,
                             std::vector<MetaState::RawWrite> &vWrites) {
    const std::string strTaskId = ctStringField(jsState, "collection_task_id");
    if (ctTaskMigrated(jsState)) {
        const uint64_t u64Active = ctActiveRevision(jsState);
        const auto optBody = ctReadRevisionBody(ctx.m_meta, ctx.m_strProject, strTaskId,
                                                u64Active);
        if (optBody.has_value()) return *optBody;
        return Json::object();
    }
    const Json jsStoredRef = ctTaskRef(jsState);
    if (!jsStoredRef.is_object()) return Json::object();
    Json jsBody = ctBuildRevisionBody(jsState, 1, "initial",
                                      ctStringField(jsState, "created_at"),
                                      ctStringField(jsState, "owner_id"), true);
    jsBody["ref"] = jsStoredRef;
    if (!ctReadRevisionBody(ctx.m_meta, ctx.m_strProject, strTaskId, 1).has_value()) {
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(), ctRevisionBodyKey(ctx.m_strProject, strTaskId, 1),
            dumpJson(jsBody)));
    }
    if (!ctReadRevisionMeta(ctx.m_meta, ctx.m_strProject, strTaskId, 1).has_value()) {
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(), ctRevisionMetaKey(ctx.m_strProject, strTaskId, 1),
            dumpJson(ctBuildRevisionMeta(ctx.m_strProject, strTaskId, 1, "active",
                                         "initial", ctStringField(jsState, "created_at"),
                                         ctStringField(jsState, "owner_id")))));
    }
    jsState["revision_model"] = kCtRevisionModelV2;
    if (ctUnsignedField(jsState, "active_revision") == 0) jsState["active_revision"] = 1;
    if (ctUnsignedField(jsState, "revision_seq") < 1) jsState["revision_seq"] = 1;
    return jsBody;
}

// 读取某个固定任务引用对应的修订正文。未迁移任务的 r1 可直接由状态合成；迁移后
// r1 正文应已归档，缺失时 fail-closed，不能拿当前 r2 要求去解释旧证据。
Json ctRevisionBodyForRef(MetaState &meta, const Json &jsState, const Json &jsTaskRef) {
    if (!jsTaskRef.is_object()) return Json::object();
    const uint64_t u64Revision = ctRevisionOfRef(jsTaskRef, 1);
    const std::string strTaskId = ctStringField(jsState, "collection_task_id");
    const std::string strProject = ctStringField(jsState, "project_id");
    const auto optBody = ctReadRevisionBody(meta, strProject, strTaskId, u64Revision);
    if (optBody.has_value()) return *optBody;
    if (u64Revision != 1 || ctTaskMigrated(jsState)) return Json::object();
    Json jsBody = ctBuildRevisionBody(jsState, 1, "initial",
                                      ctStringField(jsState, "created_at"),
                                      ctStringField(jsState, "owner_id"), true);
    jsBody["ref"] = jsTaskRef;
    return jsBody;
}

Json ctRevisionBodyForView(MetaState &meta, const Json &jsState, uint64_t u64Revision) {
    const std::string strTaskId = ctStringField(jsState, "collection_task_id");
    const std::string strProject = ctStringField(jsState, "project_id");
    const auto optBody = ctReadRevisionBody(meta, strProject, strTaskId, u64Revision);
    if (optBody.has_value()) return *optBody;
    if (u64Revision != 1 || ctTaskMigrated(jsState)) return Json::object();
    Json jsBody = ctBuildRevisionBody(jsState, 1, "initial",
                                      ctStringField(jsState, "created_at"),
                                      ctStringField(jsState, "owner_id"), true);
    jsBody["ref"] = ctTaskRef(jsState);
    return jsBody;
}

std::string ctRevisionLifecycleStatus(MetaState &meta, const Json &jsState,
                                      uint64_t u64Revision) {
    const auto optMeta = ctReadRevisionMeta(meta, ctStringField(jsState, "project_id"),
                                            ctStringField(jsState, "collection_task_id"),
                                            u64Revision);
    if (optMeta.has_value()) return ctStringField(*optMeta, "status");
    if (u64Revision == 1) {
        return u64Revision == ctActiveRevision(jsState) ? "active" : "superseded";
    }
    return "unknown";
}

// 修订生效时间：当前修订用状态里的 confirmed_at（激活时更新为 activated_at）；
// 历史修订用其 activated_at；草稿/丢弃没有生效确认时间。r1 正文的 confirmed_at
// 保持原始值，因此历史 r1 细节/旧交接不会被新激活时间改写。
Json ctEffectiveConfirmedAt(MetaState &meta, const Json &jsState,
                            const Json &jsRevisionBody, uint64_t u64Revision,
                            const std::string &strRevisionStatus) {
    if (strRevisionStatus == "draft" || strRevisionStatus == "discarded") {
        return Json(nullptr);
    }
    if (u64Revision == ctActiveRevision(jsState) && !strRevisionStatus.empty() &&
        strRevisionStatus != "superseded") {
        const Json jsStateConfirmed = jsState.value("confirmed_at", Json(nullptr));
        if (!jsStateConfirmed.is_null()) return jsStateConfirmed;
    }
    const auto optMeta = ctReadRevisionMeta(meta, ctStringField(jsState, "project_id"),
                                            ctStringField(jsState, "collection_task_id"),
                                            u64Revision);
    if (optMeta.has_value() && optMeta->contains("activated_at") &&
        !(*optMeta)["activated_at"].is_null()) {
        return (*optMeta)["activated_at"];
    }
    if (jsRevisionBody.is_object() && jsRevisionBody.contains("confirmed_at")) {
        return jsRevisionBody["confirmed_at"];
    }
    return jsState.value("confirmed_at", Json(nullptr));
}

std::optional<Json> ctReadCancelState(MetaState &meta, const std::string &strProject,
                                      const std::string &strTaskId,
                                      const std::string &strOrderId) {
    const auto optState = ctReadRecord(meta, ctCancelStateKey(strProject, strTaskId, strOrderId),
                                       "collection cancel state");
    if (!optState.has_value()) return std::nullopt;
    if (ctStringField(*optState, "project_id") != strProject ||
        ctStringField(*optState, "collection_task_id") != strTaskId ||
        ctStringField(*optState, "execution_order_id") != strOrderId) {
        return std::nullopt;
    }
    return optState;
}

std::optional<Json> ctReadCancelRequest(MetaState &meta, const std::string &strProject,
                                        const std::string &strTaskId,
                                        const std::string &strOrderId,
                                        const std::string &strRequestId) {
    const auto optRequest = ctReadRecord(
        meta, ctCancelRequestKey(strProject, strTaskId, strOrderId, strRequestId),
        "collection cancel request");
    if (!optRequest.has_value()) return std::nullopt;
    if (ctStringField(*optRequest, "project_id") != strProject ||
        ctStringField(*optRequest, "collection_task_id") != strTaskId ||
        ctStringField(*optRequest, "execution_order_id") != strOrderId ||
        ctStringField(*optRequest, "request_id") != strRequestId) {
        return std::nullopt;
    }
    return optRequest;
}

std::optional<Json> ctReadCancelConfirm(MetaState &meta, const std::string &strProject,
                                        const std::string &strTaskId,
                                        const std::string &strOrderId,
                                        const std::string &strRequestId) {
    const auto optConfirm = ctReadRecord(
        meta, ctCancelConfirmKey(strProject, strTaskId, strOrderId, strRequestId),
        "collection cancel confirmation");
    if (!optConfirm.has_value()) return std::nullopt;
    if (ctStringField(*optConfirm, "project_id") != strProject ||
        ctStringField(*optConfirm, "collection_task_id") != strTaskId ||
        ctStringField(*optConfirm, "execution_order_id") != strOrderId ||
        ctStringField(*optConfirm, "request_id") != strRequestId) {
        return std::nullopt;
    }
    return optConfirm;
}

const Json *ctFindClosure(const CtCollections &collections,
                          const std::string &strClosureId) {
    for (const Json &jsClosure : collections.m_vClosures) {
        if (ctStringField(jsClosure, "closure_id") == strClosureId) return &jsClosure;
    }
    return nullptr;
}

Json ctSourceForClosure(MetaState &meta, const Json &jsState, const Json &jsClosure) {
    const Json jsTaskRef = jsClosure.value("task_ref", Json());
    const Json jsBody = ctRevisionBodyForRef(meta, jsState, jsTaskRef);
    if (jsBody.empty()) return Json();
    return jsBody.value("source", Json());
}

CtOutcome ctValidatePlanFeedbackRecord(const Json &jsSource, const Json &jsClosure,
                                       const Json &jsClosureEpisodes,
                                       const CtCollections &collections,
                                       const std::string &strBatchId,
                                       const Json &jsRecord) {
    if (!jsSource.is_object() || !jsSource.value("plan_ref", Json()).is_object()) {
        return CtOutcome::failure("source_missing", "采集任务缺少冻结计划来源");
    }
    const Json jsPlanRef = jsSource.value("plan_ref", Json());
    const Json jsGroup = ctObjectField(jsSource, "group");
    if (!ctExactFixedRef(jsRecord.value("collection_task_ref", Json()),
                         jsClosure.value("task_ref", Json()))) {
        return CtOutcome::failure("reference_mismatch",
                                  "反馈记录的 collection_task_ref 与闭包固定版本不一致");
    }
    if (ctStringField(jsRecord, "plan_id") != ctStringField(jsPlanRef, "plan_id") ||
        ctUnsignedField(jsRecord, "plan_revision") !=
            ctUnsignedField(jsPlanRef, "revision")) {
        return CtOutcome::failure("reference_mismatch",
                                  "反馈记录的 plan_id/revision 与冻结来源不一致");
    }
    if (ctStringField(jsRecord, "task_id") != ctStringField(jsGroup, "task_id") ||
        ctStringField(jsRecord, "scene_id") != ctStringField(jsGroup, "scene_id") ||
        ctStringField(jsRecord, "collection_batch_id") != strBatchId) {
        return CtOutcome::failure("reference_mismatch",
                                  "反馈记录的任务/场景/批次与闭包来源不一致");
    }
    std::map<std::string, Json> mapQualified;
    std::set<std::string> setOrderRefs;
    for (const Json &jsEpisode : jsClosureEpisodes) {
        if (!jsEpisode.is_object()) continue;
        if (ctStringField(jsEpisode, "qualification") != "qualified" ||
            !ctBoolField(jsEpisode, "delivered") ||
            ctStringField(jsEpisode, "collection_batch_id") != strBatchId ||
            !ctIsSha256(ctStringField(jsEpisode, "source_group_id")) ||
            !ctValidArtifactShape(jsEpisode.value("artifact", Json()))) {
            continue;
        }
        const std::string strEpisodeId = ctStringField(jsEpisode, "episode_id");
        if (strEpisodeId.empty() || !mapQualified.emplace(strEpisodeId, jsEpisode).second) {
            return CtOutcome::failure("invalid_evidence",
                                      "闭包合格 Episode 身份重复或缺失");
        }
        const std::string strOrderId =
            ctStringField(jsEpisode, "execution_order_id");
        const Json *pOrder = nullptr;
        for (const Json &jsOrder : collections.m_vOrders) {
            if (ctStringField(jsOrder, "execution_order_id") == strOrderId) {
                pOrder = &jsOrder;
                break;
            }
        }
        if (pOrder == nullptr || !ctOrderRef(*pOrder).is_object()) {
            return CtOutcome::failure("reference_mismatch",
                                      "闭包 Episode 的执行单固定引用缺失",
                                      {{"episode_id", strEpisodeId}});
        }
        setOrderRefs.insert(canonicalJson(ctOrderRef(*pOrder)));
    }
    if (mapQualified.empty()) {
        return CtOutcome::failure("invalid_evidence",
                                  "该批次没有可反馈的合格 Episode");
    }
    const Json jsEpisodes = jsRecord.value("episodes", Json());
    if (!jsEpisodes.is_array() || jsEpisodes.size() != mapQualified.size()) {
        return CtOutcome::failure("invalid_evidence",
                                  "反馈记录未完整覆盖闭包合格批次成员");
    }
    std::set<std::string> setSeen;
    for (const Json &jsEpisode : jsEpisodes) {
        if (!jsEpisode.is_object()) {
            return CtOutcome::failure("invalid_evidence", "反馈 Episode 形状非法");
        }
        const std::string strEpisodeId = ctStringField(jsEpisode, "episode_id");
        const auto iterQualified = mapQualified.find(strEpisodeId);
        if (iterQualified == mapQualified.end() ||
            !setSeen.insert(strEpisodeId).second) {
            return CtOutcome::failure("invalid_evidence",
                                      "反馈 Episode 不属于该闭包合格批次",
                                      {{"episode_id", strEpisodeId}});
        }
        const Json &jsClosureEpisode = iterQualified->second;
        if (!ctSameFixedArtifact(jsEpisode.value("episode_evidence_ref", Json()),
                                 jsClosureEpisode.value("artifact", Json()))) {
            return CtOutcome::failure(
                "reference_mismatch", "反馈 Episode 证据引用与闭包固定 artifact 不一致",
                {{"episode_id", strEpisodeId}});
        }
        const Json jsQualified = ctObjectField(jsEpisode, "qualified_evidence");
        if (jsQualified.empty() ||
            ctStringField(jsQualified, "episode_id") != strEpisodeId ||
            ctStringField(jsQualified, "source_group_id") !=
                ctStringField(jsClosureEpisode, "source_group_id") ||
            ctStringField(jsQualified, "collection_batch_id") != strBatchId ||
            ctStringField(jsQualified, "task_id") !=
                ctStringField(jsGroup, "task_id") ||
            ctStringField(jsQualified, "scene_id") !=
                ctStringField(jsGroup, "scene_id") ||
            ctStringField(jsQualified, "started_at") !=
                ctStringField(jsClosureEpisode, "started_at")) {
            return CtOutcome::failure(
                "invalid_evidence", "反馈 Episode 合格身份与闭包不一致",
                {{"episode_id", strEpisodeId}});
        }
    }
    std::set<std::string> setRecordOrderRefs;
    const Json jsOrderRefs = jsRecord.value("execution_order_refs", Json());
    if (!jsOrderRefs.is_array()) {
        return CtOutcome::failure("invalid_evidence",
                                  "反馈记录缺少 execution_order_refs");
    }
    for (const Json &jsRef : jsOrderRefs) {
        if (!jsRef.is_object() || !ctIsSha256(ctStringField(jsRef, "sha256"))) {
            return CtOutcome::failure("invalid_evidence",
                                      "反馈执行单引用形状非法");
        }
        setRecordOrderRefs.insert(canonicalJson(jsRef));
    }
    if (setRecordOrderRefs != setOrderRefs) {
        return CtOutcome::failure("reference_mismatch",
                                  "反馈执行单引用与闭包合格成员不一致");
    }
    return CtOutcome::success(Json::object());
}

bool ctOrderHasCancelRequest(MetaState &meta, const std::string &strProject,
                             const std::string &strTaskId, const std::string &strOrderId,
                             Json *pStateOut = nullptr) {
    const auto optState = ctReadCancelState(meta, strProject, strTaskId, strOrderId);
    if (!optState.has_value()) return false;
    if (pStateOut != nullptr) *pStateOut = *optState;
    const std::string strStatus = ctStringField(*optState, "status");
    return strStatus == "requested" || strStatus == "confirmed";
}

void ctAppendAudit(std::vector<MetaState::RawWrite> &vWrites, const CtContext &ctx,
                   const std::string &strTaskId, const Json &jsDetails,
                   const std::string &strAuditSuffix = std::string()) {
    Json jsAudit = {{"project_id", ctx.m_strProject},
                    {"actor_id", ctx.m_strActor},
                    {"operation", ctx.m_strOperation},
                    {"action", ctx.m_strOperation},
                    {"target", strTaskId},
                    {"created_at", ctx.m_strCreatedAt},
                    {"now_ms", ctx.m_i64Now}};
    std::size_t nAdded = 0;
    if (jsDetails.is_object()) {
        for (auto iterDetail = jsDetails.begin();
             iterDetail != jsDetails.end() && nAdded < kCtMaxAuditDetails; ++iterDetail) {
            jsAudit[iterDetail.key()] = iterDetail.value();
            ++nAdded;
        }
    }
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(),
        ctAuditKey(ctx.m_strProject, ctx.m_strOperation,
                   ctx.m_strScopedKey + strAuditSuffix),
        dumpJson(jsAudit)));
}

bool ctExpectedVersion(const Json &jsInput, const Json &jsState, CtOutcome &outcome) {
    uint64_t u64Expected = 0;
    if (!ctJsonUnsigned(jsInput.value("expected_state_version", Json()), u64Expected) ||
        u64Expected == 0) {
        outcome = CtOutcome::failure("invalid_request", "expected_state_version 必填");
        return false;
    }
    const uint64_t u64Current = ctUnsignedField(jsState, "state_version");
    if (u64Expected != u64Current) {
        outcome = CtOutcome::failure("version_conflict", "任务状态版本已变化，请重新读取",
                                     {{"current_state_version", u64Current}});
        return false;
    }
    return true;
}

std::string ctDeriveId(const std::string &strProject, const std::string &strKind,
                       const std::string &strIdempotencyKey) {
    return sha256Hex(strProject + "|collection-task|" + strKind + "|" + strIdempotencyKey)
        .substr(0, 32);
}

// ---- 写处理（apply 与 Leader 预检共用） ----

CtOutcome ctHandleCreate(CtContext &ctx, const Json &jsInput,
                         std::vector<MetaState::RawWrite> &vWrites) {
    const std::string strTaskId = ctStringField(jsInput, "task_id");
    const std::string strSceneId = ctStringField(jsInput, "scene_id");
    const std::string strInstruction = ctStringField(jsInput, "instruction");
    const std::string strOwnerId = ctStringField(jsInput, "owner_id");
    const std::string strReason = ctStringField(jsInput, "reason");
    uint64_t u64Target = 0;
    if (!ctValidCode(strTaskId) || !ctValidCode(strSceneId) || !ctValidCode(strOwnerId) ||
        !ctValidText(strInstruction, kCtMaxInstructionBytes, true) ||
        !ctValidText(strReason, kCtMaxReasonBytes, true) ||
        !ctJsonUnsigned(jsInput.value("target_count", Json()), u64Target) ||
        u64Target == 0 || u64Target > kCtMaxCount) {
        return CtOutcome::failure("invalid_request", "采集任务字段无效");
    }
    // 每个任务最多登记 kCtMaxEpisodes 条尝试：目标超过该上限时任务永远无法达标。
    // 这里显式拒绝并给出上限，而不是接受一个不可完成的配额。
    if (u64Target > kCtMaxEpisodes) {
        return CtOutcome::failure(
            "invalid_request", "target_count 超过单任务尝试上限",
            {{"max_target_count", static_cast<uint64_t>(kCtMaxEpisodes)}});
    }
    std::string strCollectionTaskId = ctStringField(jsInput, "collection_task_id");
    if (strCollectionTaskId.empty()) {
        strCollectionTaskId = ctDeriveId(ctx.m_strProject, "create", ctx.m_strScopedKey);
    }
    if (!ctIsTaskId(strCollectionTaskId)) {
        return CtOutcome::failure("invalid_request", "collection_task_id 无效");
    }
    if (ctReadState(ctx.m_meta, ctx.m_strProject, strCollectionTaskId).has_value()) {
        return CtOutcome::failure("task_conflict", "采集任务身份已存在",
                                  {{"collection_task_id", strCollectionTaskId}});
    }
    Json jsSource;
    CollectionPlanSource source;
    if (jsInput.contains("source")) {
        if (!ctx.m_bPlanCommand) {
            return CtOutcome::failure(
                "invalid_request", "带 source 的创建必须使用 collection_task_plan_v1");
        }
        CtOutcome sourceOutcome = ctResolveTaskSource(
            ctx.m_meta, ctx.m_strProject, jsInput, strTaskId, strSceneId, jsSource, source);
        if (!sourceOutcome.m_bOk) return sourceOutcome;
    }
    Json jsCommitment;
    CtOutcome recollection = ctCheckRecollectionQuota(
        ctx.m_meta, ctx.m_strProject, source, jsInput, jsCommitment, ctx.m_fnGuard,
        ctx.m_bStrictRecollectionClose);
    if (!recollection.m_bOk) return recollection;
    Json jsState = {{"schema_version", 1},
                    {"project_id", ctx.m_strProject},
                    {"collection_task_id", strCollectionTaskId},
                    {"revision", uint64_t{1}},
                    {"state_version", uint64_t{1}},
                    {"status", "draft"},
                    {"task_id", strTaskId},
                    {"scene_id", strSceneId},
                    {"instruction", strInstruction},
                    {"owner_id", strOwnerId},
                    {"target_count", u64Target},
                    {"reason", strReason},
                    {"ref", Json(nullptr)},
                    {"confirmed_at", Json(nullptr)},
                    {"created_at", ctx.m_strCreatedAt},
                    {"updated_at", ctx.m_strCreatedAt},
                    {"order_seq", uint64_t{0}},
                    {"attempt_count", uint64_t{0}},
                    {"closure_seq", uint64_t{0}},
                    {"last_full_observed_at", Json(nullptr)},
                    {"observation_complete", Json(nullptr)},
                    {"observation_status", Json(nullptr)},
                    {"qualified_count", uint64_t{0}},
                    {"target_met", uint64_t{0}}};
    if (!jsSource.is_null()) jsState["source"] = jsSource;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctStateKey(ctx.m_strProject, strCollectionTaskId),
        dumpJson(jsState)));
    ctAppendAudit(vWrites, ctx, strCollectionTaskId,
                  {{"revision", uint64_t{1}}, {"target_count", u64Target}});
    return CtOutcome::success(ctBuildDetail(jsState, CtCollections{}));
}

CtOutcome ctLoadStateForWrite(const CtContext &ctx, const Json &jsInput, Json &jsState,
                              CtCollections &collections) {
    const std::string strTaskId = ctStringField(jsInput, "collection_task_id");
    const auto optState = ctReadState(ctx.m_meta, ctx.m_strProject, strTaskId);
    if (!optState.has_value()) {
        return CtOutcome::failure("not_found", "采集任务不存在",
                                  {{"collection_task_id", strTaskId}});
    }
    jsState = *optState;
    CtOutcome outcome;
    if (!ctExpectedVersion(jsInput, jsState, outcome)) return outcome;
    if (!ctLoadCollections(ctx.m_meta, ctx.m_strProject, strTaskId, collections)) {
        return CtOutcome::failure("database_unavailable", "采集任务记录读取不完整");
    }
    return CtOutcome::success(Json::object());
}

CtOutcome ctHandleConfirm(CtContext &ctx, const Json &jsInput,
                          std::vector<MetaState::RawWrite> &vWrites) {
    Json jsState;
    CtCollections collections;
    CtOutcome loaded = ctLoadStateForWrite(ctx, jsInput, jsState, collections);
    if (!loaded.m_bOk) return loaded;
    if (ctStringField(jsState, "status") != "draft") {
        return CtOutcome::failure("invalid_state", "只有草稿任务可以确认",
                                  {{"status", ctStringField(jsState, "status")}});
    }
    CollectionPlanSource source;
    if (jsState.contains("source")) {
        // 确认时重新冻结来源：计划修订必须仍是已确认、同项目、分组存在且目标为正。
        const Json jsSource = jsState["source"];
        source = resolveCollectionPlanSource(
            ctx.m_meta, ctx.m_strProject, jsSource.value("plan_ref", Json()),
            ctStringField(jsState, "task_id"), ctStringField(jsState, "scene_id"));
        if (!source.m_bOk) {
            return CtOutcome::failure(source.m_strCode, source.m_strMessage,
                                      source.m_jsDetails);
        }
        if (!ctExactFixedRef(jsSource.value("plan_ref", Json()), source.m_jsPlanRef)) {
            return CtOutcome::failure("reference_mismatch",
                                      "冻结计划引用与当前已确认正文不一致");
        }
    }
    Json jsCommitment;
    CtOutcome recollection = ctCheckRecollectionQuota(
        ctx.m_meta, ctx.m_strProject, source, jsState, jsCommitment, ctx.m_fnGuard,
        ctx.m_bStrictRecollectionClose);
    if (!recollection.m_bOk) return recollection;
    if (!jsCommitment.is_null()) {
        const uint64_t u64Target = ctUnsignedField(jsState, "target_count");
        jsCommitment["allocated_count"] = ctUnsignedField(jsCommitment, "allocated_count") + u64Target;
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(),
            recollectionCommitmentKey(ctx.m_strProject, ctStringField(jsState, "task_id"),
                                     ctStringField(jsState, "scene_id")),
            dumpJson(jsCommitment)));
        jsState["recollection_allocation"] = {{"plan_ref", jsCommitment["plan_ref"]},
                                               {"proposal_digest", jsCommitment["proposal_digest"]},
                                               {"target_count", u64Target}};
    }
    jsState["ref"] = ctBuildTaskRef(jsState);
    jsState["status"] = "confirmed";
    jsState["confirmed_at"] = ctx.m_strCreatedAt;
    jsState["updated_at"] = ctx.m_strCreatedAt;
    jsState["state_version"] = ctUnsignedField(jsState, "state_version") + 1;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(),
        ctStateKey(ctx.m_strProject, ctStringField(jsState, "collection_task_id")),
        dumpJson(jsState)));
    ctAppendAudit(vWrites, ctx, ctStringField(jsState, "collection_task_id"),
                  {{"ref", jsState["ref"]},
                   {"state_version", ctUnsignedField(jsState, "state_version")}});
    return CtOutcome::success(ctBuildDetailForContext(ctx, jsState, collections));
}

CtOutcome ctHandleAssign(CtContext &ctx, const Json &jsInput,
                         std::vector<MetaState::RawWrite> &vWrites) {
    Json jsState;
    CtCollections collections;
    CtOutcome loaded = ctLoadStateForWrite(ctx, jsInput, jsState, collections);
    if (!loaded.m_bOk) return loaded;
    const std::string strStatus = ctStringField(jsState, "status");
    if (strStatus != "confirmed" && strStatus != "in_progress") {
        return CtOutcome::failure("invalid_state", "任务确认后才能分配执行单",
                                  {{"status", strStatus}});
    }
    CtOutcome recollection = ctCheckRecollectionOwner(
        ctx.m_meta, ctx.m_strProject, jsState, ctx.m_fnGuard,
        ctx.m_bStrictRecollectionClose);
    if (!recollection.m_bOk) return recollection;
    if (collections.m_vOrders.size() >= kCtMaxOrders) {
        return CtOutcome::failure("capacity_exceeded", "执行单数量超过上限");
    }
    const std::string strOperator = ctStringField(jsInput, "operator_id");
    const std::string strRobot = ctStringField(jsInput, "robot_id");
    uint64_t u64Allocated = 0;
    if (!ctValidCode(strOperator) || !ctValidCode(strRobot) ||
        !ctJsonUnsigned(jsInput.value("allocated_count", Json()), u64Allocated) ||
        u64Allocated == 0 || u64Allocated > kCtMaxCount) {
        return CtOutcome::failure("invalid_request", "执行单字段无效");
    }
    const std::string strTaskId = ctStringField(jsState, "collection_task_id");
    const std::string strOrderIdRaw = ctStringField(jsInput, "execution_order_id");
    const std::string strOrderId = strOrderIdRaw.empty()
        ? ctDeriveId(ctx.m_strProject, "order|" + strTaskId, ctx.m_strScopedKey)
        : strOrderIdRaw;
    if (!ctIsTaskId(strOrderId)) {
        return CtOutcome::failure("invalid_request", "execution_order_id 无效");
    }
    for (const Json &jsOrder : collections.m_vOrders) {
        if (ctStringField(jsOrder, "execution_order_id") == strOrderId) {
            return CtOutcome::failure("task_conflict", "执行单身份已存在",
                                      {{"execution_order_id", strOrderId}});
        }
    }
    Json jsPlannedStart = Json(nullptr);
    Json jsPlannedEnd = Json(nullptr);
    const auto fnPlanned = [&](const char *szField, Json &jsOut) {
        const Json jsValue = jsInput.value(szField, Json(nullptr));
        if (jsValue.is_null()) return true;
        const auto optTime = jsValue.is_string()
            ? parseRfc3339(jsValue.get<std::string>())
            : std::nullopt;
        if (!optTime.has_value()) return false;
        jsOut = formatRfc3339(*optTime);
        return true;
    };
    if (!fnPlanned("planned_start_at", jsPlannedStart) ||
        !fnPlanned("planned_end_at", jsPlannedEnd)) {
        return CtOutcome::failure("invalid_request", "计划时间必须是带时区的 RFC 3339");
    }
    if (!jsPlannedStart.is_null() && !jsPlannedEnd.is_null()) {
        const auto optStart = parseRfc3339(jsPlannedStart.get<std::string>());
        const auto optEnd = parseRfc3339(jsPlannedEnd.get<std::string>());
        if (!optStart.has_value() || !optEnd.has_value() || *optEnd < *optStart) {
            return CtOutcome::failure("invalid_request", "计划结束时间早于开始时间");
        }
    }
    Json jsOrderTaskRef = ctTaskRef(jsState);
    if (ctx.m_bV2) {
        jsOrderTaskRef = ctx.m_jsActiveRevisionBody.value("ref", Json());
        if (!jsOrderTaskRef.is_object()) {
            return CtOutcome::failure("invalid_state", "当前修订缺少固定引用");
        }
    }
    Json jsOrder = {{"schema_version", 1},
                    {"project_id", ctx.m_strProject},
                    {"collection_task_id", strTaskId},
                    {"execution_order_id", strOrderId},
                    {"revision", uint64_t{1}},
                    {"task_state_ref",
                     ctx.m_bV2 ? Json{{"ref", jsOrderTaskRef}} : jsState},
                    {"operator_id", strOperator},
                    {"robot_id", strRobot},
                    {"allocated_count", u64Allocated},
                    {"planned_start_at", jsPlannedStart},
                    {"planned_end_at", jsPlannedEnd},
                    {"status", "open"},
                    {"disposition", Json(nullptr)},
                    {"disposition_reason", Json(nullptr)},
                    {"disposed_at", Json(nullptr)},
                    {"disposed_by", Json(nullptr)},
                    {"created_at", ctx.m_strCreatedAt}};
    jsOrder["ref"] = ctBuildOrderRef(jsOrder);
    jsOrder.erase("task_state_ref");
    if (ctx.m_bV2) {
        // v2 执行单显式绑定任务修订引用；计数/详情按该引用过滤。v1 记录保持原形状。
        jsOrder["collection_task_ref"] = jsOrderTaskRef;
    }
    collections.m_vOrders.push_back(jsOrder);
    if (strStatus == "confirmed") {
        jsState["status"] = "in_progress";
    }
    jsState["order_seq"] = ctUnsignedField(jsState, "order_seq") + 1;
    jsState["updated_at"] = ctx.m_strCreatedAt;
    jsState["state_version"] = ctUnsignedField(jsState, "state_version") + 1;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctOrderKey(ctx.m_strProject, strTaskId, strOrderId),
        dumpJson(jsOrder)));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctStateKey(ctx.m_strProject, strTaskId), dumpJson(jsState)));
    ctAppendAudit(vWrites, ctx, strTaskId,
                  {{"execution_order_id", strOrderId},
                   {"operator_id", strOperator},
                   {"robot_id", strRobot},
                   {"allocated_count", u64Allocated},
                   {"planned_start_at", jsPlannedStart},
                   {"planned_end_at", jsPlannedEnd},
                   {"state_version", ctUnsignedField(jsState, "state_version")}});
    return CtOutcome::success(ctBuildDetailForContext(ctx, jsState, collections));
}

struct CtEpisodeApplyResult {
    bool m_bOk = false;
    bool m_bNew = false;
    bool m_bAlready = false;
    std::string m_strCode;
    std::string m_strMessage;
    Json m_jsDetails = Json::object();

    static CtEpisodeApplyResult success(bool bNew, bool bAlready) {
        CtEpisodeApplyResult result;
        result.m_bOk = true;
        result.m_bNew = bNew;
        result.m_bAlready = bAlready;
        return result;
    }
    static CtEpisodeApplyResult failure(const std::string &strCode,
                                        const std::string &strMessage,
                                        Json jsDetails = Json::object()) {
        CtEpisodeApplyResult result;
        result.m_strCode = strCode;
        result.m_strMessage = strMessage;
        result.m_jsDetails = std::move(jsDetails);
        return result;
    }
};

// 单集登记/复核的统一实现。manual 模式保留原有“同一尝试可随证据到齐重新固定入口”
// 的 repin 语义；return 模式只认固定身份与内容完全一致（already_received，不推进状态），
// 内容不同一律冲突，绝不覆盖人工登记或历史结果。
CtEpisodeApplyResult ctApplyEpisodeRecord(CtContext &ctx, Json &jsState,
                                          CtCollections &collections, const Json &jsOrder,
                                          const Json &jsObservation, bool bReturnStrict,
                                          std::map<std::string, std::string> &mapBatchSource,
                                          std::vector<MetaState::RawWrite> &vWrites,
                                          const std::string &strAuditSuffix) {
    const std::string strTaskId = ctStringField(jsState, "collection_task_id");
    const std::string strOrderId = ctStringField(jsOrder, "execution_order_id");
    const std::string strEpisodeId = ctStringField(jsObservation, "episode_id");
    Json *pExisting = nullptr;
    for (Json &jsEpisode : collections.m_vEpisodes) {
        if (ctStringField(jsEpisode, "episode_id") == strEpisodeId) {
            pExisting = &jsEpisode;
            break;
        }
    }
    if (pExisting != nullptr && bReturnStrict) {
        std::string strReason;
        if (ctStableFactsMatch(jsObservation, *pExisting, strReason) &&
            ctSameFixedArtifact(jsObservation.value("artifact", Json::object()),
                                pExisting->value("artifact", Json::object())) &&
            ctExactFixedRef(jsObservation.value("collection_task_ref", Json()),
                            pExisting->value("collection_task_ref", Json())) &&
            ctExactFixedRef(jsObservation.value("execution_order_ref", Json()),
                            pExisting->value("execution_order_ref", Json())) &&
            ctStringField(jsObservation, "source_group_id") ==
                ctStringField(*pExisting, "source_group_id")) {
            return CtEpisodeApplyResult::success(false, true);
        }
        return CtEpisodeApplyResult::failure(
            "episode_conflict", "同名 Episode 已登记为不同固定内容，不能覆盖",
            {{"episode_id", strEpisodeId}});
    }
    const bool bNewAttempt = pExisting == nullptr;
    const auto fnClaimSource = [&](bool bDelivered, const std::string &strSourceGroupId,
                                   const std::string &strClaimEpisodeId) -> CtEpisodeApplyResult {
        if (!bDelivered || strSourceGroupId.empty()) {
            return CtEpisodeApplyResult::success(false, false);
        }
        const auto iterBatch = mapBatchSource.find(strSourceGroupId);
        if (iterBatch != mapBatchSource.end() && iterBatch->second != strClaimEpisodeId) {
            return CtEpisodeApplyResult::failure(
                "duplicate_source", "同一原始数据在同一批接收中被多个 Episode 占用",
                {{"episode_id", strClaimEpisodeId}, {"source_group_id", strSourceGroupId}});
        }
        const auto optSourceClaim = ctReadRecord(
            ctx.m_meta, ctSourceClaimKey(ctx.m_strProject, strSourceGroupId),
            "collection source claim");
        if (optSourceClaim.has_value() &&
            (ctStringField(*optSourceClaim, "collection_task_id") != strTaskId ||
             ctStringField(*optSourceClaim, "episode_id") != strClaimEpisodeId)) {
            return CtEpisodeApplyResult::failure(
                "duplicate_source", "同一原始数据已被其他 Episode 占用",
                {{"episode_id", strClaimEpisodeId}, {"source_group_id", strSourceGroupId}});
        }
        if (!optSourceClaim.has_value()) {
            vWrites.push_back(MetaState::rawPut(
                MetaState::cfMeta(),
                ctSourceClaimKey(ctx.m_strProject, strSourceGroupId),
                dumpJson({{"project_id", ctx.m_strProject},
                          {"collection_task_id", strTaskId},
                          {"execution_order_id", strOrderId},
                          {"episode_id", strClaimEpisodeId},
                          {"source_group_id", strSourceGroupId},
                          {"created_at", ctx.m_strCreatedAt}})));
        }
        mapBatchSource[strSourceGroupId] = strClaimEpisodeId;
        return CtEpisodeApplyResult::success(false, false);
    };
    if (bNewAttempt) {
        if (collections.m_vEpisodes.size() >= kCtMaxEpisodes) {
            return CtEpisodeApplyResult::failure("capacity_exceeded",
                                                 "已登记 Episode 数超过上限");
        }
        const auto optClaim = ctReadRecord(
            ctx.m_meta, ctEpisodeClaimKey(ctx.m_strProject, strEpisodeId),
            "collection episode claim");
        if (optClaim.has_value() &&
            (ctStringField(*optClaim, "collection_task_id") != strTaskId ||
             ctStringField(*optClaim, "execution_order_id") != strOrderId)) {
            return CtEpisodeApplyResult::failure(
                "duplicate_episode", "Episode 身份已属于其他任务",
                {{"episode_id", strEpisodeId}});
        }
        CtEpisodeApplyResult claimed = fnClaimSource(
            ctBoolField(jsObservation, "delivered"),
            ctStringField(jsObservation, "source_group_id"), strEpisodeId);
        if (!claimed.m_bOk) return claimed;
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(), ctEpisodeClaimKey(ctx.m_strProject, strEpisodeId),
            dumpJson({{"project_id", ctx.m_strProject},
                      {"collection_task_id", strTaskId},
                      {"execution_order_id", strOrderId},
                      {"episode_id", strEpisodeId},
                      {"created_at", ctx.m_strCreatedAt}})));
    } else {
        std::string strReason;
        if (!ctStableFactsMatch(jsObservation, *pExisting, strReason)) {
            return CtEpisodeApplyResult::failure(
                "reference_mismatch", "同一 Episode 的稳定事实或执行单不符：" + strReason,
                {{"episode_id", strEpisodeId}});
        }
        const bool bWasDelivered = ctBoolField(*pExisting, "delivered");
        const bool bDelivered = ctBoolField(jsObservation, "delivered");
        const std::string strSourceGroupId =
            ctStringField(jsObservation, "source_group_id");
        if (bDelivered && strSourceGroupId.empty()) {
            return CtEpisodeApplyResult::failure(
                "invalid_evidence", "已交付 Episode 缺少同源摘要");
        }
        if (bDelivered && !bWasDelivered) {
            CtEpisodeApplyResult claimed =
                fnClaimSource(bDelivered, strSourceGroupId, strEpisodeId);
            if (!claimed.m_bOk) return claimed;
        }
    }
    const Json jsPrevious = bNewAttempt ? Json::object() : *pExisting;
    Json jsEpisode = bNewAttempt ? Json::object() : *pExisting;
    jsEpisode["schema_version"] = 1;
    jsEpisode["project_id"] = ctx.m_strProject;
    jsEpisode["collection_task_id"] = strTaskId;
    for (const char *szField : {"episode_id", "execution_order_id", "collection_batch_id",
                                "recording_status", "task_id", "scene_id", "instruction",
                                "operator_id", "robot_id", "started_at", "source_group_id"}) {
        jsEpisode[szField] = jsObservation.value(szField, Json(nullptr));
    }
    jsEpisode["collection_task_ref"] = jsObservation["collection_task_ref"];
    jsEpisode["execution_order_ref"] = jsObservation["execution_order_ref"];
    jsEpisode["delivered"] = jsObservation["delivered"];
    jsEpisode["qualification"] = jsObservation["qualification"];
    jsEpisode["reason_codes"] = jsObservation["reason_codes"];
    jsEpisode["artifact"] = jsObservation["artifact"];
    jsEpisode["guards"] = jsObservation["guards"];
    jsEpisode["observed_at"] = jsObservation["observed_at"];
    jsEpisode["last_observation_attempt_at"] = jsObservation["last_observation_attempt_at"];
    jsEpisode["observation_status"] = "verified";
    jsEpisode["observation_error"] = Json(nullptr);
    jsEpisode["created_at"] =
        bNewAttempt ? ctx.m_strCreatedAt : ctStringField(jsEpisode, "created_at");
    jsEpisode["updated_at"] = ctx.m_strCreatedAt;
    if (bNewAttempt) {
        collections.m_vEpisodes.push_back(jsEpisode);
        jsState["attempt_count"] = ctUnsignedField(jsState, "attempt_count") + 1;
    } else {
        for (Json &jsStored : collections.m_vEpisodes) {
            if (ctStringField(jsStored, "episode_id") == strEpisodeId) {
                jsStored = jsEpisode;
                break;
            }
        }
    }
    const Json jsCounts = ctComputeCountsForContext(ctx, jsState, collections);
    jsState["qualified_count"] = ctUnsignedField(jsCounts, "qualified_count");
    jsState["target_met"] = ctUnsignedField(jsState, "qualified_count") >=
                                    ctUnsignedField(jsCounts, "target_count")
                                ? uint64_t{1}
                                : uint64_t{0};
    jsState["updated_at"] = ctx.m_strCreatedAt;
    jsState["state_version"] = ctUnsignedField(jsState, "state_version") + 1;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctEpisodeKey(ctx.m_strProject, strTaskId, strEpisodeId),
        dumpJson(jsEpisode)));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctStateKey(ctx.m_strProject, strTaskId), dumpJson(jsState)));
    Json jsAudit = {{"execution_order_id", strOrderId},
                    {"episode_id", strEpisodeId},
                    {"repin", !bNewAttempt},
                    {"delivered", ctBoolField(jsEpisode, "delivered")},
                    {"qualification", ctStringField(jsEpisode, "qualification")},
                    {"artifact", jsEpisode["artifact"]},
                    {"state_version", ctUnsignedField(jsState, "state_version")}};
    if (!bNewAttempt) {
        jsAudit["previous_artifact"] = jsPrevious.value("artifact", Json(nullptr));
        jsAudit["previous_qualification"] =
            jsPrevious.value("qualification", Json(nullptr));
        jsAudit["previous_delivered"] = jsPrevious.value("delivered", Json(nullptr));
    }
    ctAppendAudit(vWrites, ctx, strTaskId, jsAudit, strAuditSuffix);
    return CtEpisodeApplyResult::success(bNewAttempt, false);
}

CtOutcome ctHandleRegister(CtContext &ctx, const Json &jsInput,
                           std::vector<MetaState::RawWrite> &vWrites) {
    Json jsState;
    CtCollections collections;
    CtOutcome loaded = ctLoadStateForWrite(ctx, jsInput, jsState, collections);
    if (!loaded.m_bOk) return loaded;
    const std::string strStatus = ctStringField(jsState, "status");
    // pending_acceptance 仍允许登记事实（负责人已登记现场结束，但交付/转换/审核继续）；
    // cancelled 后的迟到事实只保留回流回执，不能新增 Episode 或信用。
    if (!ctTaskAcceptsDeliveryFacts(jsState)) {
        if (ctTaskStatusCancelled(jsState)) {
            return CtOutcome::failure("task_cancelled",
                                      "任务已取消，迟到事实只保留回执，不新增登记",
                                      {{"status", strStatus}});
        }
        return CtOutcome::failure("invalid_state", "只有进行中或待验收的任务可以登记 Episode",
                                  {{"status", strStatus}});
    }
    const std::string strOrderId = ctStringField(jsInput, "execution_order_id");
    const Json *pOrder = nullptr;
    for (const Json &jsOrder : collections.m_vOrders) {
        if (ctStringField(jsOrder, "execution_order_id") == strOrderId) {
            pOrder = &jsOrder;
            break;
        }
    }
    if (pOrder == nullptr) {
        return CtOutcome::failure("not_found", "执行单不属于此任务",
                                  {{"execution_order_id", strOrderId}});
    }
    if (ctx.m_bV2 && ctOrderRevision(*pOrder) != ctx.m_u64ActiveRevision) {
        return CtOutcome::failure("invalid_state", "执行单属于旧修订，不能登记到当前目标",
                                  {{"execution_order_id", strOrderId},
                                   {"order_revision", ctOrderRevision(*pOrder)},
                                   {"active_revision", ctx.m_u64ActiveRevision}});
    }
    Json jsCancelState;
    if (ctOrderHasCancelRequest(ctx.m_meta, ctx.m_strProject,
                                ctStringField(jsState, "collection_task_id"), strOrderId,
                                &jsCancelState)) {
        return CtOutcome::failure(
            "cancel_requested", "执行单已有取消请求/确认，不能新增交付登记",
            {{"execution_order_id", strOrderId},
             {"cancel_status", ctStringField(jsCancelState, "status")},
             {"request_id", ctStringField(jsCancelState, "request_id")}});
    }
    if (ctOrderIsSuperseded(collections.m_vOrders, strOrderId)) {
        return CtOutcome::failure("order_superseded", "执行单已被替换，不能新增登记",
                                  {{"execution_order_id", strOrderId}});
    }
    const Json jsRequestArtifact = jsInput.value("artifact", Json::object());
    const CtObservationResult observation =
        ctNormalizeObservation(jsState, *pOrder, jsRequestArtifact,
                               ctObjectField(jsInput, "prepared"), ctx.m_strCreatedAt);
    if (!observation.m_bOk) {
        return CtOutcome::failure(
            observation.m_strCode == "evidence_unavailable" ? "evidence_unavailable"
                                                            : observation.m_strCode,
            observation.m_strMessage);
    }
    Json jsObservation = observation.m_jsObservation;
    if (!ctGuardsComplete(jsObservation.value("guards", Json::object())) ||
        !ctx.m_fnGuard || !ctx.m_fnGuard(ctx.m_strProject,
                                         jsObservation.value("guards", Json::object()))) {
        return CtOutcome::failure("evidence_changed", "Episode 证据守卫已变化或未完整",
                                  {{"episode_id", ctStringField(jsObservation, "episode_id")}});
    }
    std::map<std::string, std::string> mapBatchSource;
    CtEpisodeApplyResult applied =
        ctApplyEpisodeRecord(ctx, jsState, collections, *pOrder, jsObservation, false,
                             mapBatchSource, vWrites, std::string());
    if (!applied.m_bOk) {
        return CtOutcome::failure(applied.m_strCode, applied.m_strMessage,
                                  applied.m_jsDetails);
    }
    return CtOutcome::success(ctBuildDetailForContext(ctx, jsState, collections));
}

CtOutcome ctHandleDispose(CtContext &ctx, const Json &jsInput,
                          std::vector<MetaState::RawWrite> &vWrites) {
    Json jsState;
    CtCollections collections;
    CtOutcome loaded = ctLoadStateForWrite(ctx, jsInput, jsState, collections);
    if (!loaded.m_bOk) return loaded;
    if (!ctTaskAcceptsDeliveryFacts(jsState)) {
        return CtOutcome::failure("invalid_state",
                                  "只有进行中或待验收的任务可以处置执行单");
    }
    const std::string strOrderId = ctStringField(jsInput, "execution_order_id");
    const std::string strDisposition = ctStringField(jsInput, "disposition");
    const std::string strReason = ctStringField(jsInput, "reason");
    if (strDisposition != "reported_done" && strDisposition != "cancel_unconfirmed") {
        return CtOutcome::failure("invalid_request",
                                  "disposition 必须是 reported_done/cancel_unconfirmed");
    }
    if (!ctValidText(strReason, kCtMaxReasonBytes, true)) {
        return CtOutcome::failure("invalid_request", "处置原因必填");
    }
    Json *pOrder = nullptr;
    for (Json &jsOrder : collections.m_vOrders) {
        if (ctStringField(jsOrder, "execution_order_id") == strOrderId) {
            pOrder = &jsOrder;
            break;
        }
    }
    if (pOrder == nullptr) {
        return CtOutcome::failure("not_found", "执行单不属于此任务",
                                  {{"execution_order_id", strOrderId}});
    }
    const uint64_t u64OrderRevision = ctOrderRevision(*pOrder);
    const uint64_t u64ActiveRevision = ctx.m_bV2 ? ctx.m_u64ActiveRevision
                                                 : ctActiveRevision(jsState);
    const bool bHistorical = u64OrderRevision != u64ActiveRevision;
    const bool bSuperseded = ctOrderIsSuperseded(collections.m_vOrders, strOrderId);
    // 历史/被替换的执行单不再参与当前计数，但必须允许负责人用既有 dispose 工作流
    // 显式登记结束/未确认取消（手工事实 + 固定执行单引用 + 原因），否则结项会死锁。
    if (ctStringField(*pOrder, "status") != "open") {
        return CtOutcome::failure("invalid_state", "执行单已处置，不能重复处置",
                                  {{"status", ctStringField(*pOrder, "status")}});
    }
    const Json jsPlannedStart = pOrder->value("planned_start_at", Json(nullptr));
    const Json jsPlannedEnd = pOrder->value("planned_end_at", Json(nullptr));
    const Json jsOrderRef = ctOrderRef(*pOrder);
    // 已进入执行单生命周期模型的迁移任务不能用自由文本 cancel_unconfirmed 冒充
    // 已取消：保留 open 状态并显式登记未确认处置，结项时仍会列入剩余处置；真正
    // cancelled 只能由 cancel-request + cancel-confirm 的持久化回执产生。
    const bool bLifecycleStrict =
        ctx.m_bV2 || ctUnsignedField(jsState, "order_lifecycle_model") >= 2;
    if (strDisposition == "cancel_unconfirmed" && bLifecycleStrict) {
        (*pOrder)["status"] = "open";
        (*pOrder)["disposition_unconfirmed"] = true;
    } else {
        (*pOrder)["status"] = strDisposition == "reported_done" ? "closed" : "cancelled";
        (*pOrder)["disposition_unconfirmed"] = false;
    }
    (*pOrder)["disposition"] = strDisposition;
    (*pOrder)["disposition_reason"] = strReason;
    (*pOrder)["disposition_order_revision"] = u64OrderRevision;
    (*pOrder)["disposition_historical"] = bHistorical;
    (*pOrder)["disposition_superseded"] = bSuperseded;
    (*pOrder)["disposition_execution_order_ref"] = jsOrderRef;
    (*pOrder)["disposed_at"] = ctx.m_strCreatedAt;
    (*pOrder)["disposed_by"] = ctx.m_strActor;
    (*pOrder)["updated_at"] = ctx.m_strCreatedAt;
    const std::string strTaskId = ctStringField(jsState, "collection_task_id");
    jsState["updated_at"] = ctx.m_strCreatedAt;
    jsState["state_version"] = ctUnsignedField(jsState, "state_version") + 1;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctOrderKey(ctx.m_strProject, strTaskId, strOrderId),
        dumpJson(*pOrder)));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctStateKey(ctx.m_strProject, strTaskId), dumpJson(jsState)));
    // 只记录人工获知的处置：计划时间与现场事实分列，不声称已核实远端设备状态。
    ctAppendAudit(vWrites, ctx, strTaskId,
                  {{"execution_order_id", strOrderId},
                   {"execution_order_ref", jsOrderRef},
                   {"order_revision", u64OrderRevision},
                   {"historical", bHistorical},
                   {"superseded", bSuperseded},
                   {"disposition", strDisposition},
                   {"reason", strReason},
                   {"manual_fact", true},
                   {"reported_at", ctx.m_strCreatedAt},
                   {"planned_start_at", jsPlannedStart},
                   {"planned_end_at", jsPlannedEnd},
                   {"state_version", ctUnsignedField(jsState, "state_version")}});
    return CtOutcome::success(ctBuildDetailForContext(ctx, jsState, collections));
}

// ---- 出站交接与回流接收 ----

CtOutcome ctHandleIssue(CtContext &ctx, const Json &jsInput,
                        std::vector<MetaState::RawWrite> &vWrites) {
    const std::string strTaskId = ctStringField(jsInput, "collection_task_id");
    const std::string strOrderId = ctStringField(jsInput, "execution_order_id");
    const std::string strTransferId = ctStringField(jsInput, "transfer_id");
    if (!ctValidTransferId(strTransferId)) {
        return CtOutcome::failure("invalid_request", "transfer_id 无效");
    }
    const auto optState = ctReadState(ctx.m_meta, ctx.m_strProject, strTaskId);
    if (!optState.has_value()) {
        return CtOutcome::failure("not_found", "采集任务不存在",
                                  {{"collection_task_id", strTaskId}});
    }
    const auto optExisting =
        ctReadHandoverOut(ctx.m_meta, ctx.m_strProject, strTransferId);
    if (optExisting.has_value()) {
        if (ctStringField(*optExisting, "collection_task_id") != strTaskId ||
            ctStringField(*optExisting, "execution_order_id") != strOrderId) {
            return CtOutcome::failure("transfer_conflict",
                                      "同一 transfer_id 已绑定其他任务/执行单",
                                      {{"transfer_id", strTransferId}});
        }
        return CtOutcome::success(
            optExisting->value("response", Json::object()));
    }
    Json jsState = *optState;
    CtOutcome versionOutcome;
    if (!ctExpectedVersion(jsInput, jsState, versionOutcome)) return versionOutcome;
    if (ctStringField(jsState, "status") != "in_progress") {
        return CtOutcome::failure("invalid_state", "只有进行中的任务可以签发交接",
                                  {{"status", ctStringField(jsState, "status")}});
    }
    CtOutcome recollection = ctCheckRecollectionOwner(
        ctx.m_meta, ctx.m_strProject, jsState, ctx.m_fnGuard,
        ctx.m_bStrictRecollectionClose);
    if (!recollection.m_bOk) return recollection;
    CtCollections collections;
    if (!ctLoadCollections(ctx.m_meta, ctx.m_strProject, strTaskId, collections)) {
        return CtOutcome::failure("database_unavailable", "采集任务记录读取不完整");
    }
    const Json *pOrder = nullptr;
    for (const Json &jsOrder : collections.m_vOrders) {
        if (ctStringField(jsOrder, "execution_order_id") == strOrderId) {
            pOrder = &jsOrder;
            break;
        }
    }
    if (pOrder == nullptr) {
        return CtOutcome::failure("not_found", "执行单不属于此任务",
                                  {{"execution_order_id", strOrderId}});
    }
    if (ctx.m_bV2 && ctOrderRevision(*pOrder) != ctx.m_u64ActiveRevision) {
        return CtOutcome::failure("invalid_state", "执行单属于旧修订，不能签发当前交接",
                                  {{"execution_order_id", strOrderId},
                                   {"order_revision", ctOrderRevision(*pOrder)}});
    }
    if (ctOrderHasCancelRequest(ctx.m_meta, ctx.m_strProject, strTaskId, strOrderId)) {
        return CtOutcome::failure("cancel_requested",
                                  "执行单已有取消请求/确认，不能新签交接",
                                  {{"execution_order_id", strOrderId}});
    }
    if (ctOrderIsSuperseded(collections.m_vOrders, strOrderId)) {
        return CtOutcome::failure("order_superseded", "执行单已被替换，不能新签交接",
                                  {{"execution_order_id", strOrderId}});
    }
    if (ctStringField(*pOrder, "status") != "open" ||
        !ctStringField(*pOrder, "disposition").empty()) {
        return CtOutcome::failure("invalid_state", "执行单已处置，不能签发交接",
                                  {{"status", ctStringField(*pOrder, "status")}});
    }
    const CtOutboundEnvelope envelope =
        ctBuildOutboundEnvelope(jsState, *pOrder, strTransferId, ctx.m_strCreatedAt);
    if (!envelope.m_bOk) {
        return CtOutcome::failure(envelope.m_strCode, envelope.m_strMessage);
    }
    Json jsRecord = {{"schema_version", 1},
                     {"kind", "outbound_transfer"},
                     {"project_id", ctx.m_strProject},
                     {"collection_task_id", strTaskId},
                     {"execution_order_id", strOrderId},
                     {"transfer_id", strTransferId},
                     {"manifest_sha256", envelope.m_strManifestSha},
                     {"collection_task_ref", ctTaskRef(jsState)},
                     {"execution_order_ref", ctOrderRef(*pOrder)},
                     {"manifest", envelope.m_jsManifest},
                     {"files", envelope.m_jsFiles},
                     {"response", envelope.m_jsResponse},
                     {"created_at", ctx.m_strCreatedAt},
                     {"created_by", ctx.m_strActor},
                     {"state_version_at_issue", ctUnsignedField(jsState, "state_version")}};
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctHandoverOutKey(ctx.m_strProject, strTransferId),
        dumpJson(jsRecord)));
    ctAppendAudit(vWrites, ctx, strTaskId,
                  {{"transfer_id", strTransferId},
                   {"execution_order_id", strOrderId},
                   {"manifest_sha256", envelope.m_strManifestSha},
                   {"state_version_at_issue", ctUnsignedField(jsState, "state_version")}},
                  "|issue|" + strTransferId);
    return CtOutcome::success(envelope.m_jsResponse);
}

struct CtReturnApplyResult {
    std::string m_strStatus;
    std::string m_strCode;
    Json m_jsDetails = Json::object();
};

CtOutcome ctHandleReturnImport(CtContext &ctx, const Json &jsInput,
                               std::vector<MetaState::RawWrite> &vWrites) {
    const std::string strTaskId = ctStringField(jsInput, "collection_task_id");
    const std::string strTransferId = ctStringField(jsInput, "transfer_id");
    const std::string strManifestSha = ctStringField(jsInput, "manifest_sha256");
    const Json jsArtifact = jsInput.value("artifact", Json::object());
    if (!ctValidTransferId(strTransferId) || !ctIsSha256(strManifestSha) ||
        !ctValidArtifactShape(jsArtifact)) {
        return CtOutcome::failure("invalid_request", "回流交接字段无效");
    }
    if (ctStringField(jsArtifact, "path") != "manifest.json") {
        return CtOutcome::failure("manifest_invalid",
                                  "回流清单固定引用必须指向 manifest.json");
    }
    if (ctStringField(jsArtifact, "sha256") != strManifestSha) {
        return CtOutcome::failure("checksum_mismatch",
                                  "回流清单 SHA 与固定引用不一致");
    }
    const auto optState = ctReadState(ctx.m_meta, ctx.m_strProject, strTaskId);
    if (!optState.has_value()) {
        return CtOutcome::failure("not_found", "采集任务不存在",
                                  {{"collection_task_id", strTaskId}});
    }
    const auto optExisting =
        ctReadReturnIn(ctx.m_meta, ctx.m_strProject, strTransferId);
    if (optExisting.has_value()) {
        if (ctStringField(*optExisting, "collection_task_id") != strTaskId ||
            ctStringField(*optExisting, "manifest_sha256") != strManifestSha) {
            return CtOutcome::failure("transfer_conflict",
                                      "同一 transfer_id 已绑定其他任务或不同清单 SHA",
                                      {{"transfer_id", strTransferId}});
        }
        // 最终回执一旦写入不可变：同身份同内容重放总是返回首张回执，不再走 pending
        // 选择，也不重新读证据。
        return CtOutcome::success(
            ctLabelReturnResponse(optExisting->value("response", Json::object())));
    }
    Json jsState = *optState;
    CtCollections collections;
    if (!ctLoadCollections(ctx.m_meta, ctx.m_strProject, strTaskId, collections)) {
        return CtOutcome::failure("database_unavailable", "采集任务记录读取不完整");
    }
    const Json jsManifestIn = jsInput.value("manifest", Json());
    if (!jsManifestIn.is_object()) {
        return CtOutcome::failure("manifest_invalid", "回流清单必须是对象");
    }
    const Json jsOrderRefIn = jsManifestIn.value("execution_order_ref", Json::object());
    const std::string strOrderId = ctStringField(jsOrderRefIn, "execution_order_id");
    const Json *pOrder = nullptr;
    for (const Json &jsOrder : collections.m_vOrders) {
        if (ctStringField(jsOrder, "execution_order_id") == strOrderId) {
            pOrder = &jsOrder;
            break;
        }
    }
    if (pOrder == nullptr) {
        return CtOutcome::failure("reference_mismatch", "回流清单的执行单不属于此任务",
                                  {{"execution_order_id", strOrderId}});
    }
    const std::string strOutboundTransferId =
        ctStringField(jsManifestIn, "outbound_transfer_id");
    // 出站引用必须是“确定不存在”才能暂存；读错误/损坏记录不得降级为 pending。
    Json jsOutboundRecord;
    const CtReadStatus eOutboundStatus = ctReadRecordStatus(
        ctx.m_meta, ctHandoverOutKey(ctx.m_strProject, strOutboundTransferId),
        ctx.m_strProject, strOutboundTransferId, jsOutboundRecord);
    if (eOutboundStatus == CtReadStatus::kError) {
        return CtOutcome::failure("database_unavailable",
                                  "出站交接记录不可读，不能判定为缺失");
    }
    const bool bOutboundPresent = eOutboundStatus == CtReadStatus::kOk;

    // 已签发交接按签发时固定引用接收（历史 r1 迟到数据仍有效）；只有缺失出站
    // 交接的 pending 分支才退回到迁移任务/当前任务的绑定引用。
    const Json jsManifestTaskRef = jsManifestIn.value("collection_task_ref", Json());
    const Json jsBoundTaskRef = bOutboundPresent
        ? ctObjectField(jsOutboundRecord, "collection_task_ref")
        : (pOrder->contains("collection_task_ref")
               ? pOrder->value("collection_task_ref", Json())
               : ctTaskRef(jsState));
    const Json jsBoundOrderRef = bOutboundPresent
        ? ctObjectField(jsOutboundRecord, "execution_order_ref")
        : ctOrderRef(*pOrder);
    if (!ctExactFixedRef(jsManifestTaskRef, jsBoundTaskRef)) {
        return CtOutcome::failure("reference_mismatch",
                                  "回流清单的任务固定引用与执行单绑定不符");
    }
    const uint64_t u64ReturnTaskRevision =
        ctRevisionOfRef(jsManifestTaskRef, 1);
    const Json jsReturnRevisionBody =
        ctRevisionBodyForRef(ctx.m_meta, jsState, jsManifestTaskRef);
    if (jsReturnRevisionBody.empty()) {
        return CtOutcome::failure("reference_mismatch", "回流引用的任务修订正文缺失");
    }
    Json jsReturnTaskView =
        ctBuildTaskViewForReturn(jsState, jsManifestTaskRef, jsReturnRevisionBody);
    const std::string strReturnRevisionStatus =
        ctRevisionLifecycleStatus(ctx.m_meta, jsState, u64ReturnTaskRevision);
    jsReturnTaskView["confirmed_at"] =
        ctEffectiveConfirmedAt(ctx.m_meta, jsState, jsReturnRevisionBody,
                               u64ReturnTaskRevision, strReturnRevisionStatus);
    Json jsReturnOrderView = *pOrder;
    jsReturnOrderView["ref"] = jsBoundOrderRef;
    Json jsManifest;
    CtOutcome validated = ctValidateReturnManifest(
        jsManifestIn, jsReturnTaskView, jsReturnOrderView,
        jsOutboundRecord, bOutboundPresent, jsManifest,
        ctx.m_bV2Command, ctx.m_bOrderReportV1);
    if (!validated.m_bOk) return validated;
    if (ctStringField(jsManifest, "transfer_id") != strTransferId) {
        return CtOutcome::failure("reference_mismatch",
                                  "回流清单 transfer_id 与请求不一致");
    }
    const Json jsPendingPin = ctReturnPendingPin(
        strTransferId, strOutboundTransferId, jsArtifact, jsManifestTaskRef,
        jsBoundOrderRef);
    Json jsPendingRecord;
    const CtReadStatus ePendingStatus = ctReadRecordStatus(
        ctx.m_meta, ctReturnPendingKey(ctx.m_strProject, strTaskId, strTransferId),
        ctx.m_strProject, strTransferId, jsPendingRecord);
    if (ePendingStatus == CtReadStatus::kError) {
        return CtOutcome::failure("database_unavailable",
                                  "pending 回流记录不可读");
    }
    const bool bPendingPresent = ePendingStatus == CtReadStatus::kOk;
    if (bPendingPresent &&
        !ctSameReturnPin(jsPendingRecord.value("pin", Json()), jsPendingPin)) {
        return CtOutcome::failure("transfer_conflict",
                                  "同一 transfer_id 的 pending 固定身份不一致",
                                  {{"transfer_id", strTransferId}});
    }
    // 项目级 owner 必须与任务分片一致：pending(A) 之后任何任务都不能用同一 transfer_id
    // 另起 pending/最终回执。读错误同样不能降级成“未占用”。
    Json jsPendingOwner;
    const CtReadStatus eOwnerStatus = ctReadRecordStatus(
        ctx.m_meta, ctReturnPendingOwnerKey(ctx.m_strProject, strTransferId),
        ctx.m_strProject, strTransferId, jsPendingOwner);
    if (eOwnerStatus == CtReadStatus::kError) {
        return CtOutcome::failure("database_unavailable",
                                  "pending 回流归属记录不可读");
    }
    const bool bOwnerPresent = eOwnerStatus == CtReadStatus::kOk;
    if (bOwnerPresent) {
        const Json jsOwnerPin = jsPendingOwner.value("pin", Json());
        if (!ctSameReturnPin(jsOwnerPin, jsPendingPin) ||
            ctStringField(jsPendingOwner, "collection_task_id") != strTaskId ||
            ctStringField(jsPendingOwner, "transfer_id") != strTransferId) {
            return CtOutcome::failure(
                "transfer_conflict",
                "同一 transfer_id 已属于其他任务或不同固定 pin",
                {{"transfer_id", strTransferId}});
        }
    }
    if (bPendingPresent && !bOwnerPresent) {
        return CtOutcome::failure("database_unavailable",
                                  "pending 回流缺少项目级归属记录");
    }
    const bool bPendingOnlyCommand = ctBoolField(jsInput, "pending_mode");
    if (bPendingOnlyCommand && bOutboundPresent) {
        // Leader 预检时出站交接尚不存在，apply 时已到达：不能用未准备的 items/
        // events 形成最终回执。返回可重试冲突且不写 pending/回执/幂等成功。
        return CtOutcome::failure(
            "evidence_changed",
            "出站交接已到达，请用同一请求重新准备后重试",
            {{"transfer_id", strTransferId},
             {"outbound_transfer_id", strOutboundTransferId}});
    }
    if (!bOutboundPresent) {
        if (bPendingPresent) {
            return CtOutcome::success(ctPendingReturnResponse(jsPendingRecord));
        }
        // 旧 cv17/18/22 回流不能创建 pending；只有 cv23 的显式暂存语义可以。
        if (!ctx.m_bCompletionV1) {
            return CtOutcome::failure(
                "reference_mismatch", "回流清单引用的已签发交接不存在");
        }
        std::vector<Json> vPendingRecords;
        if (!ctScanRecords(ctx.m_meta,
                           ctReturnPendingPrefix(ctx.m_strProject, strTaskId),
                           "collection return pending", kCtMaxPendingReturns,
                           vPendingRecords)) {
            return CtOutcome::failure("database_unavailable",
                                      "pending 回流记录读取不完整");
        }
        if (vPendingRecords.size() >= kCtMaxPendingReturns) {
            return CtOutcome::failure("capacity_exceeded",
                                      "pending 回流记录数量超过上限");
        }
        const Json jsCountsNow = ctComputeCountsForContext(ctx, jsState, collections);
        Json jsPending = {
            {"schema_version", 1},
            {"kind", "return_pending"},
            {"project_id", ctx.m_strProject},
            {"collection_task_id", strTaskId},
            {"execution_order_id", strOrderId},
            {"transfer_id", strTransferId},
            {"status", "pending_reference"},
            {"outbound_transfer_id", strOutboundTransferId},
            {"pin", jsPendingPin},
            {"manifest_sha256", strManifestSha},
            {"artifact", jsArtifact},
            {"missing_dependency",
             {{"code", "outbound_reference_missing"},
              {"field", "outbound_transfer_id"},
              {"transfer_id", strOutboundTransferId}}},
            {"counts", jsCountsNow},
            {"received_at", ctx.m_strCreatedAt},
            {"received_by", ctx.m_strActor},
            {"affects_counts", false}};
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(),
            ctReturnPendingKey(ctx.m_strProject, strTaskId, strTransferId),
            dumpJson(jsPending)));
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(),
            ctReturnPendingOwnerKey(ctx.m_strProject, strTransferId),
            dumpJson({{"schema_version", 1},
                      {"kind", "return_pending_owner"},
                      {"project_id", ctx.m_strProject},
                      {"collection_task_id", strTaskId},
                      {"transfer_id", strTransferId},
                      {"pin", jsPendingPin},
                      {"received_at", ctx.m_strCreatedAt}})));
        ctAppendAudit(vWrites, ctx, strTaskId,
                      {{"transfer_id", strTransferId},
                       {"outbound_transfer_id", strOutboundTransferId},
                       {"manifest_sha256", strManifestSha},
                       {"status", "pending_reference"},
                       {"missing_dependency", "outbound_reference_missing"},
                       {"state_version", ctUnsignedField(jsState, "state_version")}},
                      "|return-pending|" + strTransferId);
        return CtOutcome::success(ctPendingReturnResponse(jsPending));
    }
    // 出站交接已到达：旧命令不得绕过已存在的 pending 身份直接形成最终回执；必须由
    // cv23 用新 HTTP 幂等键重试同一五字段 pin。
    if (bPendingPresent && !ctx.m_bCompletionV1) {
        return CtOutcome::success(ctPendingReturnResponse(jsPendingRecord));
    }
    // 回流必须按签发时固定的任务/执行单引用接收；迁移到 r2 后仍可保存 r1 迟到数据，
    // 但该数据只记在旧修订名下，不计入当前目标。
    const Json jsOutboundTaskRef =
        ctObjectField(jsOutboundRecord, "collection_task_ref");
    const Json jsOutboundOrderRef =
        ctObjectField(jsOutboundRecord, "execution_order_ref");
    if (ctStringField(jsOutboundTaskRef, "collection_task_id") != strTaskId ||
        ctStringField(jsOutboundOrderRef, "execution_order_id") !=
            ctStringField(*pOrder, "execution_order_id") ||
        !ctExactFixedRef(ctOrderRef(*pOrder), jsOutboundOrderRef) ||
        !ctExactFixedRef(jsOutboundTaskRef, jsManifestTaskRef)) {
        return CtOutcome::failure("reference_mismatch",
                                  "回流引用的固定任务/执行单与目标不符");
    }
    if (ctStringField(jsManifest, "transfer_id") != strTransferId) {
        return CtOutcome::failure("reference_mismatch",
                                  "回流清单 transfer_id 与请求不一致");
    }
    const Json jsEpisodes = jsManifest.value("episodes", Json::array());
    const Json jsItemsIn = jsInput.value("items", Json());
    if (!jsItemsIn.is_array() || jsItemsIn.size() != jsEpisodes.size()) {
        return CtOutcome::failure("invalid_request", "回流逐项结果与 Episode 数量不一致");
    }
    const uint64_t u64StateBefore = ctUnsignedField(jsState, "state_version");
    // reported_done 是人工结束报告，不是取消证明：任务仍 in_progress 时，
    // 已处置为 reported_done 的执行单仍可接收正常交付；cancelled 或已结项任务
    // 一律不计数，并给出可核对的迟到原因。
    const std::string strTaskStatus = ctStringField(jsState, "status");
    const std::string strOrderStatus = ctStringField(*pOrder, "status");
    const std::string strOrderDisposition = ctStringField(*pOrder, "disposition");
    bool bTaskActive = false;
    std::string strInactiveCode;
    bool bTaskLevelInactive = false;
    if (strTaskStatus == "cancelled") {
        // 取消后的迟到事实只保留在首次回执中，不再产生当前目标信用。
        strInactiveCode = "task_cancelled";
        bTaskLevelInactive = true;
    } else if (strTaskStatus != "in_progress" &&
               strTaskStatus != "pending_acceptance") {
        strInactiveCode = strTaskStatus == "completed" ? "task_completed"
                                                       : "task_not_active";
        bTaskLevelInactive = true;
    }
    // pending_acceptance 与 in_progress 一样必须经过执行单取消/处置/替换检查；
    // 只有执行单本身仍可接收时，交付事实才产生当前目标信用。
    if (!bTaskLevelInactive) {
        if (strOrderStatus == "open" &&
            strOrderDisposition == "cancel_unconfirmed") {
            // 迁移任务把未确认取消保留为显式 open 处置；迟到交付同样只留回执，不计数。
            strInactiveCode = "cancel_unconfirmed";
        } else if (strOrderStatus == "open" ||
                   (strOrderStatus == "closed" &&
                    strOrderDisposition == "reported_done")) {
            bTaskActive = true;
        } else if (strOrderStatus == "cancelled") {
            strInactiveCode = "order_cancelled";
        } else {
            strInactiveCode = "order_not_open";
        }
    }
    std::map<std::string, std::string> mapBatchSource;
    Json jsItemsOut = Json::array();
    uint64_t u64Accepted = 0;
    uint64_t u64Already = 0;
    uint64_t u64Conflict = 0;
    uint64_t u64Rejected = 0;
    for (std::size_t nIndex = 0; nIndex < jsEpisodes.size(); ++nIndex) {
        const Json &jsEpisode = jsEpisodes[nIndex];
        const Json &jsItem = jsItemsIn[nIndex];
        const std::string strEpisodeId = ctStringField(jsEpisode, "episode_id");
        if (!jsItem.is_object() ||
            ctStringField(jsItem, "episode_id") != strEpisodeId) {
            return CtOutcome::failure("invalid_request", "回流逐项结果与清单顺序不一致");
        }
        const std::string strPath = ctStringField(jsEpisode, "path");
        const std::string strSha = ctStringField(jsEpisode, "sha256");
        CtReturnApplyResult applied;
        Json jsCancelState;
        const bool bCancelRequested = ctOrderHasCancelRequest(
            ctx.m_meta, ctx.m_strProject, strTaskId, strOrderId, &jsCancelState);
        const bool bOrderSuperseded =
            ctOrderIsSuperseded(collections.m_vOrders, strOrderId);
        if (bCancelRequested) {
            // 取消请求/确认后任何迟到交付都不再产生新的合格计数，但逐项回执保留。
            applied.m_strStatus = "rejected";
            applied.m_strCode = "cancel_requested";
            applied.m_jsDetails = {
                {"request_id", ctStringField(jsCancelState, "request_id")},
                {"cancel_status", ctStringField(jsCancelState, "status")}};
        } else if (bOrderSuperseded) {
            // 已被替换的执行单只保留历史证据；新回流不得再记入当前/旧单信用。
            applied.m_strStatus = "rejected";
            applied.m_strCode = "order_superseded";
        } else if (!bTaskActive) {
            applied.m_strStatus = "rejected";
            applied.m_strCode = strInactiveCode;
        } else if (!ctBoolField(jsItem, "ok")) {
            applied.m_strCode = ctStringField(jsItem, "code");
            if (applied.m_strCode.empty()) applied.m_strCode = "invalid_evidence";
            // Leader 未提交暂态失败；这里防御性再判一次，避免旧命令把临时
            // 不可读写成终态回执。整条命令失败时本批 staged writes 全部丢弃。
            if (ctRetryableFailure(409, applied.m_strCode)) {
                return CtOutcome::failure(applied.m_strCode,
                                          "Episode 证据暂时不可复核，请用同一请求重试");
            }
            applied.m_strStatus = ctConflictCode(applied.m_strCode) ? "conflict"
                                                                    : "rejected";
        } else {
            const Json jsObservation = ctObjectField(jsItem, "observation");
            const Json jsGuards = jsObservation.value("guards", Json::object());
            if (ctStringField(jsObservation, "episode_id") != strEpisodeId ||
                jsItem.value("artifact", Json::object()).value("sha256", std::string()) !=
                    strSha ||
                jsObservation.value("artifact", Json::object()).value("path", std::string()) !=
                    strPath ||
                !ctExactFixedRef(
                    jsObservation.value("collection_task_ref", Json()), jsOutboundTaskRef) ||
                !ctExactFixedRef(
                    jsObservation.value("execution_order_ref", Json()), jsOutboundOrderRef)) {
                return CtOutcome::failure("invalid_request",
                                          "回流逐项证据与清单/签发引用不一致");
            }
            if (!ctGuardsComplete(jsGuards) || !ctx.m_fnGuard ||
                !ctx.m_fnGuard(ctx.m_strProject, jsGuards)) {
                return CtOutcome::failure("evidence_changed",
                                          "Episode 证据守卫已变化，请用同一请求重试");
            }
            CtEpisodeApplyResult registered = ctApplyEpisodeRecord(
                ctx, jsState, collections, *pOrder, jsObservation, true,
                mapBatchSource, vWrites, "|item|" + strEpisodeId);
            if (registered.m_bOk) {
                applied.m_strStatus = registered.m_bNew ? "accepted" : "already_received";
            } else {
                if (ctRetryableFailure(409, registered.m_strCode)) {
                    return CtOutcome::failure(registered.m_strCode,
                                              "Episode 证据暂时不可复核，请用同一请求重试");
                }
                applied.m_strStatus =
                    ctConflictCode(registered.m_strCode) ? "conflict" : "rejected";
                applied.m_strCode = registered.m_strCode;
                applied.m_jsDetails = registered.m_jsDetails;
            }
        }
        if (applied.m_strStatus == "accepted") {
            ++u64Accepted;
        } else if (applied.m_strStatus == "already_received") {
            ++u64Already;
        } else if (applied.m_strStatus == "conflict") {
            ++u64Conflict;
        } else {
            ++u64Rejected;
        }
        Json jsReceipt = {{"schema_version", 1},
                          {"kind", "return_item"},
                          {"project_id", ctx.m_strProject},
                          {"collection_task_id", strTaskId},
                          {"transfer_id", strTransferId},
                          {"task_revision", u64ReturnTaskRevision},
                          {"episode_id", strEpisodeId},
                          {"path", strPath},
                          {"sha256", strSha},
                          {"status", applied.m_strStatus},
                          {"code", applied.m_strCode},
                          {"received_at", ctx.m_strCreatedAt}};
        if (applied.m_jsDetails.is_object() && !applied.m_jsDetails.empty()) {
            jsReceipt["details"] = applied.m_jsDetails;
        }
        // 稳定响应项只带契约声明的 identity/status/code；路径、SHA 与冲突细节
        // 保留在逐项回执记录里，避免同一契约在不同实现间出现额外键。
        Json jsItemOut = {{"episode_id", strEpisodeId},
                          {"status", applied.m_strStatus},
                          {"code", applied.m_strCode}};
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(),
            ctReturnItemKey(ctx.m_strProject, strTaskId, strTransferId, strEpisodeId),
            dumpJson(jsReceipt)));
        jsItemsOut.push_back(std::move(jsItemOut));
    }

    const Json jsEventsIn = jsInput.value("execution_events", Json::array());
    const Json jsEvents = jsManifest.value("execution_events", Json::array());
    if (!jsEventsIn.is_array() || jsEventsIn.size() != jsEvents.size()) {
        return CtOutcome::failure("invalid_request",
                                  "回流执行事件结果与清单数量不一致");
    }
    Json jsEventsOut = Json::array();
    uint64_t u64EventAccepted = 0;
    uint64_t u64EventAlready = 0;
    uint64_t u64EventConflict = 0;
    uint64_t u64EventRejected = 0;
    std::map<std::string, std::string> mapBatchEvents;
    const Json jsOrderRef = jsOutboundOrderRef;
    Json jsOrderReport = *pOrder;
    bool bOrderReportWrite = false;
    // 读取当前 latest 报告投影并判定本次声明如何接续；已持久化事件不会经由本函数
    // 改写，只有真正的新事件才把结果用于 accepted/conflict 决策。
    const auto fnEvaluateOrderReport =
        [&](const Json &jsEvent, const std::string &strRecordId,
            const std::string &strProducerComponent,
            CollectionOrderReportSummary &summary) {
            std::string strReportCode;
            std::string strReportMessage;
            CollectionOrderReportCurrent stCurrentReport;
            std::optional<CollectionOrderReportCurrent> optCurrentReport;
            const auto iterCurrentReportId = jsOrderReport.find("report_record_id");
            const bool bHasExistingReport =
                iterCurrentReportId != jsOrderReport.end() &&
                iterCurrentReportId->is_string();
            if (bHasExistingReport &&
                !parseCollectionOrderReportCurrent(jsOrderReport, stCurrentReport)) {
                // 既有 current 损坏时 fail-closed，不能用新报告覆盖。
                return CollectionOrderReportOutcome::kReportConflict;
            }
            if (bHasExistingReport) optCurrentReport = stCurrentReport;
            if (!parseCollectionOrderReportSummary(jsEvent, strRecordId, summary,
                                                   strReportCode,
                                                   strReportMessage)) {
                return CollectionOrderReportOutcome::kContentConflict;
            }
            return evaluateCollectionOrderReportSuccession(
                summary, strRecordId, strProducerComponent,
                ctUnsignedField(jsEvent, "event_seq"),
                ctStringField(jsEvent, "occurred_at"), optCurrentReport);
        };
    const auto fnReportConflictCode = [](CollectionOrderReportOutcome eOutcome) {
        if (eOutcome == CollectionOrderReportOutcome::kContentConflict) {
            return kCollectionOrderReportCodeContentConflict;
        }
        if (eOutcome == CollectionOrderReportOutcome::kPredecessorConflict) {
            return kCollectionOrderReportCodePredecessorConflict;
        }
        return kCollectionOrderReportCodeReportConflict;
    };
    for (std::size_t nIndex = 0; nIndex < jsEvents.size(); ++nIndex) {
        const Json &jsEvent = jsEvents[nIndex];
        const std::string strRecordId = ctStringField(jsEvent, "record_id");
        const Json jsProducer = ctObjectField(jsEvent, "producer");
        const std::string strComponent = ctStringField(jsProducer, "component");
        std::string strStatus;
        std::string strCode;
        if (!ctExactFixedRef(jsEvent.value("execution_order_ref", Json()), jsOrderRef)) {
            // 事件是自报事实，引用不符不冒充本执行单事件，但只在本次回执中留痕。
            strStatus = "rejected";
            strCode = "reference_mismatch";
        } else {
            const bool bHasReportSummary =
                jsEvent.contains("reported_attempt_count") ||
                jsEvent.contains("reported_saved_count") ||
                jsEvent.contains("coverage") ||
                jsEvent.contains("attempt_ids") ||
                jsEvent.contains("supersedes_report_id");
            Json jsContent = {{"project_id", ctx.m_strProject},
                              {"collection_task_id", strTaskId},
                              {"transfer_id", strTransferId},
                              {"record_id", strRecordId},
                              {"producer", jsProducer},
                              {"event_seq", ctUnsignedField(jsEvent, "event_seq")},
                              {"event_type", ctStringField(jsEvent, "event_type")},
                              {"occurred_at", ctStringField(jsEvent, "occurred_at")},
                              {"operator_id", ctStringField(jsEvent, "operator_id")},
                              {"robot_id", ctStringField(jsEvent, "robot_id")},
                              {"execution_order_ref", jsOrderRef}};
            if (jsEvent.contains("cancel_request_id")) {
                jsContent["cancel_request_id"] = jsEvent["cancel_request_id"];
            }
            for (const char *szField :
                 {"reported_attempt_count", "reported_saved_count", "coverage",
                  "attempt_ids", "supersedes_report_id"}) {
                if (jsEvent.contains(szField)) jsContent[szField] = jsEvent[szField];
            }
            const std::string strContentSha = sha256Hex(canonicalJson(jsContent));
            const std::string strEventKey =
                ctExecutionEventKey(ctx.m_strProject, strComponent, strRecordId);
            // 先按 producer+record_id 的事件身份判重/判冲突：已持久化事件不可改写。
            // 只有项目/任务/转移/执行单固定引用整体相同且内容一致才可重放；绑定不同
            // （尤其是同一 record_id 被搬到另一执行单/转移）必须冲突，且不写事件、
            // 不覆盖任何执行单的报告投影。即使 current 已前移，也不能把旧事件重放
            // 误判成 predecessor_conflict，只有真正的新事件才竞争 current。
            const auto iterBatch = mapBatchEvents.find(strEventKey);
            const bool bBatchDuplicate =
                iterBatch != mapBatchEvents.end() &&
                iterBatch->second == strContentSha;
            const bool bBatchConflict =
                iterBatch != mapBatchEvents.end() &&
                iterBatch->second != strContentSha;
            bool bExistingDuplicate = false;
            bool bExistingConflict = false;
            if (!bBatchDuplicate && !bBatchConflict) {
                const auto optEvent = ctReadRecord(ctx.m_meta, strEventKey,
                                                   "collection execution event");
                if (optEvent.has_value()) {
                    if (!isSameCollectionExecutionEventBinding(
                            *optEvent, ctx.m_strProject, strTaskId, strTransferId,
                            jsOrderRef)) {
                        // 身份入口命中但业务绑定不同：不可借用、不可另写。
                        bExistingConflict = true;
                    } else if (ctStringField(*optEvent, "content_sha256") ==
                               strContentSha) {
                        bExistingDuplicate = true;
                    } else {
                        bExistingConflict = true;
                    }
                }
            }
            if (bBatchConflict || bExistingConflict) {
                strStatus = "conflict";
                // 报告事件同 producer+record_id 异内容属于声明冲突，使用稳定
                // content_conflict；普通执行事件仍沿用 event_conflict。
                strCode = bHasReportSummary
                    ? kCollectionOrderReportCodeContentConflict
                    : "event_conflict";
                ++u64EventConflict;
            } else if (bBatchDuplicate || bExistingDuplicate) {
                // 同一事件已落盘：保留原事件与最新报告投影，幂等返回。
                strStatus = "already_received";
                ++u64EventAlready;
            } else {
                CollectionOrderReportSummary orderReportSummary;
                CollectionOrderReportOutcome eReportOutcome =
                    CollectionOrderReportOutcome::kNoCurrent;
                if (bHasReportSummary) {
                    eReportOutcome = fnEvaluateOrderReport(
                        jsEvent, strRecordId, strComponent, orderReportSummary);
                }
                const bool bReportConflict =
                    eReportOutcome ==
                        CollectionOrderReportOutcome::kContentConflict ||
                    eReportOutcome ==
                        CollectionOrderReportOutcome::kPredecessorConflict ||
                    eReportOutcome ==
                        CollectionOrderReportOutcome::kReportConflict;
                if (bReportConflict) {
                    // 竞争/回退报告只留回执，不落事件、不覆盖最新 current。
                    strStatus = "conflict";
                    strCode = fnReportConflictCode(eReportOutcome);
                    ++u64EventConflict;
                } else {
                    Json jsEventRecord = {{"schema_version", 1},
                                          {"kind", "execution_event"},
                                          {"project_id", ctx.m_strProject},
                                          {"collection_task_id", strTaskId},
                                          {"transfer_id", strTransferId},
                                          {"producer", jsProducer},
                                          {"record_id", strRecordId},
                                          {"event_seq", ctUnsignedField(jsEvent, "event_seq")},
                                          {"event_type", ctStringField(jsEvent, "event_type")},
                                          {"occurred_at", ctStringField(jsEvent, "occurred_at")},
                                          {"operator_id", ctStringField(jsEvent, "operator_id")},
                                          {"robot_id", ctStringField(jsEvent, "robot_id")},
                                          {"execution_order_ref", jsOrderRef},
                                          {"content_sha256", strContentSha},
                                          {"received_at", ctx.m_strCreatedAt}};
                    if (jsEvent.contains("cancel_request_id")) {
                        jsEventRecord["cancel_request_id"] =
                            jsEvent["cancel_request_id"];
                    }
                    for (const char *szField :
                         {"reported_attempt_count", "reported_saved_count",
                          "coverage", "attempt_ids", "supersedes_report_id"}) {
                        if (jsEvent.contains(szField)) {
                            jsEventRecord[szField] = jsEvent[szField];
                        }
                    }
                    vWrites.push_back(MetaState::rawPut(
                        MetaState::cfMeta(), strEventKey, dumpJson(jsEventRecord)));
                    mapBatchEvents[strEventKey] = strContentSha;
                    strStatus = "accepted";
                    ++u64EventAccepted;
                    if (bHasReportSummary &&
                        eReportOutcome !=
                            CollectionOrderReportOutcome::kSameCurrent) {
                        jsOrderReport["reported_attempt_count"] =
                            orderReportSummary.m_u64ReportedAttemptCount;
                        jsOrderReport["reported_saved_count"] =
                            orderReportSummary.m_u64ReportedSavedCount;
                        jsOrderReport["coverage"] = orderReportSummary.m_strCoverage;
                        jsOrderReport["report_attempt_ids"] =
                            orderReportSummary.m_jsAttemptIds;
                        jsOrderReport["reported_at"] =
                            ctStringField(jsEvent, "occurred_at");
                        jsOrderReport["report_record_id"] = strRecordId;
                        jsOrderReport["report_event_seq"] =
                            ctUnsignedField(jsEvent, "event_seq");
                        jsOrderReport["report_supersedes_report_id"] =
                            orderReportSummary.m_strSupersedesReportId.empty()
                                ? Json(nullptr)
                                : Json(orderReportSummary.m_strSupersedesReportId);
                        jsOrderReport["report_producer"] = jsProducer;
                        jsOrderReport["report_transfer_id"] = strTransferId;
                        jsOrderReport["report_only"] = true;
                        jsOrderReport["updated_at"] = ctx.m_strCreatedAt;
                        bOrderReportWrite = true;
                    }
                }
            }
        }
        if (strStatus == "rejected") ++u64EventRejected;
        Json jsEventOut = {{"record_id", strRecordId},
                           {"producer", jsProducer},
                           {"event_seq", ctUnsignedField(jsEvent, "event_seq")},
                           {"event_type", ctStringField(jsEvent, "event_type")},
                           {"occurred_at", ctStringField(jsEvent, "occurred_at")},
                           {"operator_id", ctStringField(jsEvent, "operator_id")},
                           {"robot_id", ctStringField(jsEvent, "robot_id")},
                           {"execution_order_ref",
                            jsEvent.value("execution_order_ref", Json())},
                           {"status", strStatus},
                           {"code", strCode}};
        if (jsEvent.contains("cancel_request_id")) {
            jsEventOut["cancel_request_id"] = jsEvent["cancel_request_id"];
        }
        const bool bOutHasReportSummary =
            jsEvent.contains("reported_attempt_count") ||
            jsEvent.contains("reported_saved_count") ||
            jsEvent.contains("coverage") || jsEvent.contains("attempt_ids") ||
            jsEvent.contains("supersedes_report_id");
        if (bOutHasReportSummary) {
            for (const char *szField :
                 {"reported_attempt_count", "reported_saved_count", "coverage",
                  "attempt_ids", "supersedes_report_id"}) {
                if (jsEvent.contains(szField)) {
                    jsEventOut[szField] = jsEvent[szField];
                }
            }
            // reported_done 汇总始终只是生产者声明：不改变订单/设备状态、
            // 不替代已登记尝试、交付/合格或分配额度。
            jsEventOut["report_only"] = true;
            jsEventOut["affects_counts"] = false;
            jsEventOut["device_state_changed"] = false;
            jsEventOut["order_status_changed"] = false;
        }
        jsEventsOut.push_back(std::move(jsEventOut));
    }
    if (bOrderReportWrite) {
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(),
            ctOrderKey(ctx.m_strProject, strTaskId, strOrderId),
            dumpJson(jsOrderReport)));
    }

    const uint64_t u64StateAfter = ctUnsignedField(jsState, "state_version");
    std::string strStatus;
    if (u64Conflict + u64Rejected + u64EventConflict + u64EventRejected == 0) {
        strStatus = (u64Accepted + u64EventAccepted) > 0 ? "accepted" : "already_received";
    } else if (u64Accepted + u64Already + u64EventAccepted + u64EventAlready > 0) {
        strStatus = "partial";
    } else {
        strStatus = "rejected";
    }
    Json jsResponse = {
        {"transfer_id", strTransferId},
        {"status", strStatus},
        {"collection_task_id", strTaskId},
        {"task_revision", u64ReturnTaskRevision},
        {"collection_task_ref", jsOutboundTaskRef},
        {"execution_order_ref", jsOutboundOrderRef},
        {"outbound_transfer_id", ctStringField(jsManifest, "outbound_transfer_id")},
        {"manifest_sha256", strManifestSha},
        {"artifact", jsArtifact},
        {"manifest", jsManifest},
        {"items", jsItemsOut},
        {"execution_events", jsEventsOut},
        {"received_at", ctx.m_strCreatedAt},
        {"state_version_before", u64StateBefore},
        {"state_version_after", u64StateAfter},
        {"counts",
         {{"episodes_accepted", u64Accepted},
          {"episodes_already_received", u64Already},
          {"episodes_conflict", u64Conflict},
          {"episodes_rejected", u64Rejected},
          {"events_accepted", u64EventAccepted},
          {"events_already_received", u64EventAlready},
          {"events_conflict", u64EventConflict},
          {"events_rejected", u64EventRejected}}}};
    Json jsRecord = {{"schema_version", 1},
                     {"kind", "return_transfer"},
                     {"project_id", ctx.m_strProject},
                     {"collection_task_id", strTaskId},
                     {"execution_order_id", strOrderId},
                     {"transfer_id", strTransferId},
                     {"manifest_sha256", strManifestSha},
                     {"artifact", jsArtifact},
                     {"outbound_transfer_id",
                      ctStringField(jsManifest, "outbound_transfer_id")},
                     {"task_revision", u64ReturnTaskRevision},
                     {"collection_task_ref", jsOutboundTaskRef},
                     {"execution_order_ref", jsOutboundOrderRef},
                     {"manifest", jsManifest},
                     {"response", jsResponse},
                     {"received_at", ctx.m_strCreatedAt},
                     {"received_by", ctx.m_strActor}};
    if (bPendingPresent) {
        // 保留首次 pending 声明的紧凑身份与时间；pending 键本身不被覆盖或删除。
        Json jsPendingHistory = {
            {"pin", jsPendingRecord.value("pin", Json::object())},
            {"artifact", jsPendingRecord.value("artifact", Json::object())},
            {"manifest_sha256", ctStringField(jsPendingRecord, "manifest_sha256")},
            {"received_at", ctStringField(jsPendingRecord, "received_at")},
            {"received_by", ctStringField(jsPendingRecord, "received_by")},
            {"missing_dependency",
             jsPendingRecord.value("missing_dependency", Json::object())}};
        jsRecord["pending_reference"] = jsPendingHistory;
        jsResponse["pending_reference"] = jsPendingHistory;
        // 最终记录保存首张回执正文，GET 重放与首次响应逐字段一致（含 pending 历史）。
        jsRecord["response"] = jsResponse;
    }
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctReturnInKey(ctx.m_strProject, strTransferId),
        dumpJson(jsRecord)));
    ctAppendAudit(vWrites, ctx, strTaskId,
                  {{"transfer_id", strTransferId},
                   {"outbound_transfer_id",
                    ctStringField(jsManifest, "outbound_transfer_id")},
                   {"manifest_sha256", strManifestSha},
                   {"task_revision", u64ReturnTaskRevision},
                   {"status", strStatus},
                   {"items", jsItemsOut},
                   {"execution_events", jsEventsOut},
                   {"state_version_before", u64StateBefore},
                   {"state_version_after", u64StateAfter}},
                  "|return|" + strTransferId);
    return CtOutcome::success(jsResponse);
}

// ---- 任务修订写操作 ----

Json ctRevisionItem(const Json &jsBody, const Json &jsMeta, uint64_t u64StateVersion) {
    return {{"collection_task_id", ctStringField(jsBody, "collection_task_id")},
            {"revision", ctUnsignedField(jsBody, "revision")},
            {"status", ctStringField(jsMeta, "status")},
            {"ref", jsBody.value("ref", Json(nullptr))},
            {"change_reason", ctStringField(jsMeta, "change_reason")},
            {"state_version", u64StateVersion}};
}

CtOutcome ctHandleRevise(CtContext &ctx, const Json &jsInput,
                         std::vector<MetaState::RawWrite> &vWrites) {
    Json jsState;
    CtCollections collections;
    CtOutcome loaded = ctLoadStateForWrite(ctx, jsInput, jsState, collections);
    if (!loaded.m_bOk) return loaded;
    if (ctStringField(jsState, "status") == "draft") {
        return CtOutcome::failure("invalid_state", "草稿任务确认后才能建立修订");
    }
    // 待验收期间暂停修订/激活/丢弃，直到 resume；取消后不可再改要求。
    if (ctLifecycleWriteBlocked(jsState)) {
        return CtOutcome::failure(
            ctTaskStatusCancelled(jsState) ? "task_cancelled" : "invalid_state",
            ctTaskStatusCancelled(jsState) ? "任务已取消，不能再修订"
                                           : "待验收期间不能建立新修订，请先恢复");
    }
    const std::string strChangeReason = ctStringField(jsInput, "reason");
    if (!ctValidText(strChangeReason, kCtMaxReasonBytes, true)) {
        return CtOutcome::failure("invalid_request", "修订原因必填");
    }
    // 先在内存中归档 r1（若尚未迁移），再只把新要求写进草稿正文；当前指针与
    // 当前目标在 activate 之前不变。
    Json jsActiveBody;
    if (ctTaskMigrated(jsState)) {
        const auto optBody = ctReadRevisionBody(
            ctx.m_meta, ctx.m_strProject, ctStringField(jsState, "collection_task_id"),
            ctActiveRevision(jsState));
        if (!optBody.has_value()) {
            return CtOutcome::failure("invalid_state", "当前修订正文缺失");
        }
        jsActiveBody = *optBody;
    } else {
        jsActiveBody = ctEnsureRevisionArchive(ctx, jsState, vWrites);
        if (jsActiveBody.empty()) {
            return CtOutcome::failure("invalid_state", "任务固定引用不完整，不能建立修订");
        }
    }
    Json jsBase = jsActiveBody;
    bool bAnyField = false;
    const auto fnChanged = [&](const char *szField, const Json &jsValue) {
        if (jsBase.value(szField, Json()) != jsValue) {
            jsBase[szField] = jsValue;
            bAnyField = true;
        }
    };
    const auto fnOptionalText = [&](const char *szField, std::size_t nMax, bool bAllowSlash)
        -> CtOutcome {
        if (!jsInput.contains(szField)) return CtOutcome::success(Json::object());
        const Json &jsValue = jsInput[szField];
        if (!jsValue.is_string()) {
            return CtOutcome::failure("invalid_request", std::string(szField) + " 必须是字符串");
        }
        const std::string strValue = jsValue.get<std::string>();
        if (!ctValidText(strValue, nMax, bAllowSlash)) {
            return CtOutcome::failure("invalid_request", std::string(szField) + " 无效");
        }
        fnChanged(szField, strValue);
        return CtOutcome::success(Json::object());
    };
    for (const auto &[szField, nMax] : std::initializer_list<std::pair<const char *, std::size_t>>{
             {"task_id", kCtMaxIdBytes}, {"scene_id", kCtMaxIdBytes},
             {"owner_id", kCtMaxIdBytes}, {"instruction", kCtMaxInstructionBytes}}) {
        CtOutcome field = fnOptionalText(szField, nMax, std::string(szField) == "instruction");
        if (!field.m_bOk) return field;
    }
    if (jsInput.contains("target_count")) {
        uint64_t u64Target = 0;
        if (!ctJsonUnsigned(jsInput["target_count"], u64Target) || u64Target == 0 ||
            u64Target > kCtMaxEpisodes) {
            return CtOutcome::failure("invalid_request", "target_count 无效");
        }
        fnChanged("target_count", u64Target);
    }
    if (!bAnyField) {
        return CtOutcome::failure("no_changes", "修订未包含任何实际变化");
    }
    CtOutcome recollection = ctValidateAllocatedRevisionFields(
        jsState, jsActiveBody, jsBase);
    if (!recollection.m_bOk) return recollection;
    if (jsActiveBody.contains("source")) {
        const Json jsGroup = ctObjectField(jsActiveBody["source"], "group");
        if (ctStringField(jsBase, "task_id") != ctStringField(jsGroup, "task_id") ||
            ctStringField(jsBase, "scene_id") != ctStringField(jsGroup, "scene_id")) {
            return CtOutcome::failure(
                "reference_mismatch",
                "有来源任务不能通过修订静默切换 task_id/scene_id 分组");
        }
    }
    const std::string strTaskId = ctStringField(jsState, "collection_task_id");
    const uint64_t u64NextRevision =
        std::max<uint64_t>({ctUnsignedField(jsState, "revision_seq"),
                            ctActiveRevision(jsState), 1}) + 1;
    if (u64NextRevision > kCtMaxRevisions) {
        return CtOutcome::failure("capacity_exceeded", "修订数量超过上限");
    }
    Json jsBody = ctBuildRevisionBody(jsBase, u64NextRevision, strChangeReason,
                                      ctx.m_strCreatedAt, ctx.m_strActor, false);
    if (!jsBody.value("ref", Json()).is_object()) {
        return CtOutcome::failure("invalid_state", "无法生成修订固定引用");
    }
    Json jsMeta = ctBuildRevisionMeta(ctx.m_strProject, strTaskId, u64NextRevision, "draft",
                                      strChangeReason, ctx.m_strCreatedAt, ctx.m_strActor);
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctRevisionBodyKey(ctx.m_strProject, strTaskId, u64NextRevision),
        dumpJson(jsBody)));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctRevisionMetaKey(ctx.m_strProject, strTaskId, u64NextRevision),
        dumpJson(jsMeta)));
    jsState["revision_model"] = kCtRevisionModelV2;
    jsState["revision_seq"] = u64NextRevision;
    if (ctUnsignedField(jsState, "active_revision") == 0) jsState["active_revision"] = 1;
    jsState["updated_at"] = ctx.m_strCreatedAt;
    jsState["state_version"] = ctUnsignedField(jsState, "state_version") + 1;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctStateKey(ctx.m_strProject, strTaskId), dumpJson(jsState)));
    ctAppendAudit(vWrites, ctx, strTaskId,
                  {{"revision", u64NextRevision},
                   {"status", "draft"},
                   {"change_reason", strChangeReason},
                   {"state_version", ctUnsignedField(jsState, "state_version")}},
                  "|revise|" + std::to_string(u64NextRevision));
    return CtOutcome::success(ctRevisionItem(jsBody, jsMeta,
                                             ctUnsignedField(jsState, "state_version")));
}

CtOutcome ctHandleActivate(CtContext &ctx, const Json &jsInput,
                           std::vector<MetaState::RawWrite> &vWrites) {
    Json jsState;
    CtCollections collections;
    CtOutcome loaded = ctLoadStateForWrite(ctx, jsInput, jsState, collections);
    if (!loaded.m_bOk) return loaded;
    const std::string strTaskId = ctStringField(jsState, "collection_task_id");
    uint64_t u64Revision = 0;
    if (!ctJsonUnsigned(jsInput.value("revision", Json()), u64Revision) ||
        u64Revision == 0) {
        return CtOutcome::failure("invalid_request", "revision 必须是正整数");
    }
    if (!ctTaskMigrated(jsState)) {
        return CtOutcome::failure("invalid_state", "任务尚未进入修订模型");
    }
    const std::string strStatus = ctStringField(jsState, "status");
    if (strStatus != "confirmed" && strStatus != "in_progress") {
        if (ctTaskStatusCancelled(jsState)) {
            return CtOutcome::failure("task_cancelled", "任务已取消，不能激活修订",
                                      {{"status", strStatus}});
        }
        return CtOutcome::failure("invalid_state",
                                  "只有确认或进行中的任务可以激活修订",
                                  {{"status", strStatus}});
    }
    const uint64_t u64Active = ctActiveRevision(jsState);
    if (u64Revision <= u64Active) {
        return CtOutcome::failure("revision_conflict", "只能激活比当前更新的修订",
                                  {{"active_revision", u64Active},
                                   {"revision", u64Revision}});
    }
    const auto optBody = ctReadRevisionBody(ctx.m_meta, ctx.m_strProject, strTaskId,
                                            u64Revision);
    const auto optMeta = ctReadRevisionMeta(ctx.m_meta, ctx.m_strProject, strTaskId,
                                            u64Revision);
    if (!optBody.has_value() || !optMeta.has_value()) {
        return CtOutcome::failure("not_found", "修订不存在",
                                  {{"revision", u64Revision}});
    }
    if (ctStringField(*optMeta, "status") != "draft") {
        return CtOutcome::failure("revision_conflict", "只有草稿修订可以激活",
                                  {{"status", ctStringField(*optMeta, "status")}});
    }
    const std::string strReason = ctStringField(jsInput, "reason");
    if (!ctValidText(strReason, kCtMaxReasonBytes, true)) {
        return CtOutcome::failure("invalid_request", "激活原因必填");
    }
    CtOutcome recollection = ctCheckRecollectionOwner(
        ctx.m_meta, ctx.m_strProject, jsState, ctx.m_fnGuard,
        ctx.m_bStrictRecollectionClose);
    if (!recollection.m_bOk) return recollection;
    recollection = ctValidateAllocatedRevisionFields(jsState, jsState, *optBody);
    if (!recollection.m_bOk) return recollection;
    if (ctStringField(*optBody, "task_id") != ctStringField(jsState, "task_id") ||
        ctStringField(*optBody, "scene_id") != ctStringField(jsState, "scene_id")) {
        recollection = ctCheckRecollectionOwner(
            ctx.m_meta, ctx.m_strProject, *optBody, ctx.m_fnGuard,
            ctx.m_bStrictRecollectionClose);
        if (!recollection.m_bOk) return recollection;
    }
    // 当前修订只改生命周期元数据；旧正文/旧结项/旧返回证据保持不可变。
    Json jsOldMeta = ctReadRevisionMeta(ctx.m_meta, ctx.m_strProject, strTaskId, u64Active)
                         .value_or(ctBuildRevisionMeta(ctx.m_strProject, strTaskId, u64Active,
                                                        "superseded", "initial",
                                                        ctStringField(jsState, "created_at"),
                                                        ctStringField(jsState, "owner_id")));
    jsOldMeta["status"] = "superseded";
    jsOldMeta["superseded_at"] = ctx.m_strCreatedAt;
    jsOldMeta["superseded_by"] = ctx.m_strActor;
    jsOldMeta["superseded_reason"] = strReason;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctRevisionMetaKey(ctx.m_strProject, strTaskId, u64Active),
        dumpJson(jsOldMeta)));
    Json jsNewMeta = *optMeta;
    jsNewMeta["status"] = "active";
    jsNewMeta["activated_at"] = ctx.m_strCreatedAt;
    jsNewMeta["activated_by"] = ctx.m_strActor;
    jsNewMeta["activation_reason"] = strReason;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctRevisionMetaKey(ctx.m_strProject, strTaskId, u64Revision),
        dumpJson(jsNewMeta)));

    if (optBody->contains("source")) {
        const Json jsSource = (*optBody)["source"];
        const CollectionPlanSource source = resolveCollectionPlanSource(
            ctx.m_meta, ctx.m_strProject, jsSource.value("plan_ref", Json()),
            ctStringField(*optBody, "task_id"), ctStringField(*optBody, "scene_id"));
        if (!source.m_bOk) {
            return CtOutcome::failure(source.m_strCode, source.m_strMessage,
                                      source.m_jsDetails);
        }
        if (!ctExactFixedRef(jsSource.value("plan_ref", Json()), source.m_jsPlanRef)) {
            return CtOutcome::failure("reference_mismatch",
                                      "激活修订的计划来源与当前已确认正文不一致");
        }
    }
    for (const char *szField : {"task_id", "scene_id", "instruction", "owner_id",
                                "target_count", "reason"}) {
        jsState[szField] = optBody->value(szField, Json(nullptr));
    }
    if (optBody->contains("source")) jsState["source"] = (*optBody)["source"];
    jsState["ref"] = optBody->value("ref", Json(nullptr));
    // 新修订的生效确认时间取 activation 时间；r1 正文/旧 ref/旧订单创建时间不变。
    jsState["confirmed_at"] = ctx.m_strCreatedAt;
    jsState["active_revision"] = u64Revision;
    jsState["revision_model"] = kCtRevisionModelV2;
    jsState["revision_seq"] = std::max<uint64_t>(ctUnsignedField(jsState, "revision_seq"),
                                                 u64Revision);
    // 当前修订尚未整体复核；旧修订的观察状态不能冒充新目标的最新观察。
    jsState["last_full_observed_at"] = Json(nullptr);
    jsState["observation_complete"] = Json(nullptr);
    jsState["observation_status"] = Json(nullptr);
    jsState["updated_at"] = ctx.m_strCreatedAt;
    jsState["state_version"] = ctUnsignedField(jsState, "state_version") + 1;
    const Json jsCounts = ctComputeCounts(jsState, collections.m_vOrders,
                                          collections.m_vEpisodes, u64Revision,
                                          ctUnsignedField(*optBody, "target_count"));
    jsState["qualified_count"] = ctUnsignedField(jsCounts, "qualified_count");
    jsState["target_met"] = ctUnsignedField(jsCounts, "qualified_count") >=
                                    ctUnsignedField(jsCounts, "target_count")
                                ? uint64_t{1}
                                : uint64_t{0};
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctStateKey(ctx.m_strProject, strTaskId), dumpJson(jsState)));
    ctAppendAudit(vWrites, ctx, strTaskId,
                  {{"revision", u64Revision},
                   {"previous_revision", u64Active},
                   {"status", "active"},
                   {"reason", strReason},
                   {"counts", jsCounts},
                   {"state_version", ctUnsignedField(jsState, "state_version")}},
                  "|activate|" + std::to_string(u64Revision));
    return CtOutcome::success(ctRevisionItem(*optBody, jsNewMeta,
                                             ctUnsignedField(jsState, "state_version")));
}

CtOutcome ctHandleDiscardRevision(CtContext &ctx, const Json &jsInput,
                                  std::vector<MetaState::RawWrite> &vWrites) {
    Json jsState;
    CtCollections collections;
    CtOutcome loaded = ctLoadStateForWrite(ctx, jsInput, jsState, collections);
    if (!loaded.m_bOk) return loaded;
    if (ctLifecycleWriteBlocked(jsState)) {
        return CtOutcome::failure(
            ctTaskStatusCancelled(jsState) ? "task_cancelled" : "invalid_state",
            ctTaskStatusCancelled(jsState) ? "任务已取消，不能丢弃修订"
                                           : "待验收期间不能丢弃修订，请先恢复");
    }
    const std::string strTaskId = ctStringField(jsState, "collection_task_id");
    uint64_t u64Revision = 0;
    if (!ctJsonUnsigned(jsInput.value("revision", Json()), u64Revision) ||
        u64Revision == 0) {
        return CtOutcome::failure("invalid_request", "revision 必须是正整数");
    }
    const auto optBody = ctReadRevisionBody(ctx.m_meta, ctx.m_strProject, strTaskId,
                                            u64Revision);
    const auto optMeta = ctReadRevisionMeta(ctx.m_meta, ctx.m_strProject, strTaskId,
                                            u64Revision);
    if (!optBody.has_value() || !optMeta.has_value()) {
        return CtOutcome::failure("not_found", "修订不存在",
                                  {{"revision", u64Revision}});
    }
    if (ctStringField(*optMeta, "status") != "draft") {
        return CtOutcome::failure("revision_conflict", "只有草稿修订可以丢弃",
                                  {{"status", ctStringField(*optMeta, "status")}});
    }
    const std::string strReason = ctStringField(jsInput, "reason");
    if (!ctValidText(strReason, kCtMaxReasonBytes, true)) {
        return CtOutcome::failure("invalid_request", "丢弃原因必填");
    }
    Json jsMeta = *optMeta;
    jsMeta["status"] = "discarded";
    jsMeta["discarded_at"] = ctx.m_strCreatedAt;
    jsMeta["discarded_by"] = ctx.m_strActor;
    jsMeta["discard_reason"] = strReason;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctRevisionMetaKey(ctx.m_strProject, strTaskId, u64Revision),
        dumpJson(jsMeta)));
    jsState["updated_at"] = ctx.m_strCreatedAt;
    jsState["state_version"] = ctUnsignedField(jsState, "state_version") + 1;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctStateKey(ctx.m_strProject, strTaskId), dumpJson(jsState)));
    ctAppendAudit(vWrites, ctx, strTaskId,
                  {{"revision", u64Revision},
                   {"status", "discarded"},
                   {"reason", strReason},
                   {"state_version", ctUnsignedField(jsState, "state_version")}},
                  "|discard|" + std::to_string(u64Revision));
    return CtOutcome::success(ctRevisionItem(*optBody, jsMeta,
                                             ctUnsignedField(jsState, "state_version")));
}

// ---- 执行单替换与取消生命周期（cv18，全部经 collection_task_v2） ----

Json ctOrderRevisionItem(const Json &jsOrder, uint64_t u64StateVersion) {
    Json jsItem = {{"collection_task_id", ctStringField(jsOrder, "collection_task_id")},
                   {"execution_order_id",
                    ctStringField(jsOrder, "execution_order_id")},
                   {"ref", jsOrder.value("ref", Json(nullptr))},
                   {"task_revision", ctOrderRevision(jsOrder)},
                   {"status", ctStringField(jsOrder, "status")},
                   {"operator_id", ctStringField(jsOrder, "operator_id")},
                   {"robot_id", ctStringField(jsOrder, "robot_id")},
                   {"allocated_count", ctUnsignedField(jsOrder, "allocated_count")},
                   {"planned_start_at", jsOrder.value("planned_start_at", Json(nullptr))},
                   {"planned_end_at", jsOrder.value("planned_end_at", Json(nullptr))},
                   {"created_at", ctStringField(jsOrder, "created_at")},
                   {"state_version", u64StateVersion}};
    if (jsOrder.contains("supersedes")) jsItem["supersedes"] = jsOrder["supersedes"];
    if (jsOrder.contains("supersedes_order_id")) {
        jsItem["supersedes_order_id"] = jsOrder["supersedes_order_id"];
    }
    if (jsOrder.contains("change_reason")) {
        jsItem["change_reason"] = jsOrder["change_reason"];
    }
    return jsItem;
}

CtOutcome ctHandleOrderRevise(CtContext &ctx, const Json &jsInput,
                              std::vector<MetaState::RawWrite> &vWrites) {
    Json jsState;
    CtCollections collections;
    CtOutcome loaded = ctLoadStateForWrite(ctx, jsInput, jsState, collections);
    if (!loaded.m_bOk) return loaded;
    if (ctStringField(jsState, "status") != "in_progress") {
        return CtOutcome::failure("invalid_state", "只有进行中的任务可以替换执行单");
    }
    CtOutcome recollection = ctCheckRecollectionOwner(
        ctx.m_meta, ctx.m_strProject, jsState, ctx.m_fnGuard,
        ctx.m_bStrictRecollectionClose);
    if (!recollection.m_bOk) return recollection;
    const std::string strTaskId = ctStringField(jsState, "collection_task_id");
    const std::string strOldOrderId = ctStringField(jsInput, "execution_order_id");
    const Json jsOldRef = jsInput.value("execution_order_ref", Json());
    const Json *pOld = nullptr;
    for (const Json &jsOrder : collections.m_vOrders) {
        if (ctStringField(jsOrder, "execution_order_id") == strOldOrderId) {
            pOld = &jsOrder;
            break;
        }
    }
    if (pOld == nullptr) {
        return CtOutcome::failure("not_found", "执行单不属于此任务",
                                  {{"execution_order_id", strOldOrderId}});
    }
    if (!ctExactFixedRef(ctOrderRef(*pOld), jsOldRef)) {
        return CtOutcome::failure("reference_mismatch", "执行单固定引用不匹配",
                                  {{"execution_order_id", strOldOrderId}});
    }
    const uint64_t u64Active = ctx.m_bV2 ? ctx.m_u64ActiveRevision
                                         : ctActiveRevision(jsState);
    if (ctOrderRevision(*pOld) != u64Active) {
        return CtOutcome::failure("invalid_state", "只能替换当前修订的执行单",
                                  {{"execution_order_id", strOldOrderId}});
    }
    if (ctOrderIsSuperseded(collections.m_vOrders, strOldOrderId)) {
        return CtOutcome::failure("order_superseded", "执行单已被替换",
                                  {{"execution_order_id", strOldOrderId}});
    }
    Json jsCancelState;
    if (ctOrderHasCancelRequest(ctx.m_meta, ctx.m_strProject, strTaskId, strOldOrderId,
                                &jsCancelState)) {
        return CtOutcome::failure("cancel_requested", "执行单已有取消请求/确认",
                                  {{"execution_order_id", strOldOrderId}});
    }
    const std::string strChangeReason = ctStringField(jsInput, "reason");
    if (!ctValidText(strChangeReason, kCtMaxReasonBytes, true)) {
        return CtOutcome::failure("invalid_request", "替换原因必填");
    }
    const std::string strOperator = ctStringField(jsInput, "operator_id");
    const std::string strRobot = ctStringField(jsInput, "robot_id");
    uint64_t u64Allocated = 0;
    if (!ctValidCode(strOperator) || !ctValidCode(strRobot) ||
        !ctJsonUnsigned(jsInput.value("allocated_count", Json()), u64Allocated) ||
        u64Allocated == 0 || u64Allocated > kCtMaxCount) {
        return CtOutcome::failure("invalid_request", "替换执行单字段无效");
    }
    Json jsPlannedStart = Json(nullptr);
    Json jsPlannedEnd = Json(nullptr);
    const auto fnPlanned = [&](const char *szField, Json &jsOut) {
        const Json jsValue = jsInput.value(szField, Json(nullptr));
        if (jsValue.is_null()) return true;
        const auto optTime = jsValue.is_string() ? parseRfc3339(jsValue.get<std::string>())
                                                 : std::nullopt;
        if (!optTime.has_value()) return false;
        jsOut = formatRfc3339(*optTime);
        return true;
    };
    if (!fnPlanned("planned_start_at", jsPlannedStart) ||
        !fnPlanned("planned_end_at", jsPlannedEnd)) {
        return CtOutcome::failure("invalid_request", "计划时间必须是带时区的 RFC 3339");
    }
    if (!jsPlannedStart.is_null() && !jsPlannedEnd.is_null()) {
        const auto optStart = parseRfc3339(jsPlannedStart.get<std::string>());
        const auto optEnd = parseRfc3339(jsPlannedEnd.get<std::string>());
        if (!optStart.has_value() || !optEnd.has_value() || *optEnd < *optStart) {
            return CtOutcome::failure("invalid_request", "计划结束时间早于开始时间");
        }
    }
    if (collections.m_vOrders.size() >= kCtMaxOrders) {
        return CtOutcome::failure("capacity_exceeded", "执行单数量超过上限");
    }
    const std::string strNewOrderId =
        ctDeriveId(ctx.m_strProject, "order-revise|" + strOldOrderId, ctx.m_strScopedKey);
    for (const Json &jsOrder : collections.m_vOrders) {
        if (ctStringField(jsOrder, "execution_order_id") == strNewOrderId) {
            if (ctStringField(jsOrder, "supersedes_order_id") == strOldOrderId &&
                ctExactFixedRef(jsOrder.value("supersedes", Json()), jsOldRef)) {
                return CtOutcome::success(
                    ctOrderRevisionItem(jsOrder, ctUnsignedField(jsState, "state_version")));
            }
            return CtOutcome::failure("order_superseded", "替换执行单身份已存在",
                                      {{"execution_order_id", strNewOrderId}});
        }
    }
    const Json jsTaskRef = ctTaskRef(jsState);
    if (!jsTaskRef.is_object()) {
        return CtOutcome::failure("invalid_state", "任务固定引用不完整");
    }
    Json jsOrder = {{"schema_version", 2},
                    {"kind", "execution_order_revision"},
                    {"project_id", ctx.m_strProject},
                    {"collection_task_id", strTaskId},
                    {"execution_order_id", strNewOrderId},
                    {"revision", uint64_t{1}},
                    {"collection_task_ref", jsTaskRef},
                    {"supersedes", jsOldRef},
                    {"supersedes_order_id", strOldOrderId},
                    {"operator_id", strOperator},
                    {"robot_id", strRobot},
                    {"allocated_count", u64Allocated},
                    {"planned_start_at", jsPlannedStart},
                    {"planned_end_at", jsPlannedEnd},
                    {"status", "open"},
                    {"disposition", Json(nullptr)},
                    {"disposition_reason", Json(nullptr)},
                    {"disposed_at", Json(nullptr)},
                    {"disposed_by", Json(nullptr)},
                    {"change_reason", strChangeReason},
                    {"created_at", ctx.m_strCreatedAt}};
    jsOrder["ref"] = ctBuildOrderRefV2(jsOrder, jsTaskRef, jsOldRef);
    collections.m_vOrders.push_back(jsOrder);
    jsState["order_seq"] = ctUnsignedField(jsState, "order_seq") + 1;
    jsState["order_lifecycle_model"] = 2;
    jsState["updated_at"] = ctx.m_strCreatedAt;
    jsState["state_version"] = ctUnsignedField(jsState, "state_version") + 1;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctOrderKey(ctx.m_strProject, strTaskId, strNewOrderId),
        dumpJson(jsOrder)));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctStateKey(ctx.m_strProject, strTaskId), dumpJson(jsState)));
    ctAppendAudit(vWrites, ctx, strTaskId,
                  {{"execution_order_id", strNewOrderId},
                   {"supersedes_order_id", strOldOrderId},
                   {"supersedes", jsOldRef},
                   {"change_reason", strChangeReason},
                   {"state_version", ctUnsignedField(jsState, "state_version")}},
                  "|order-revise|" + strNewOrderId);
    return CtOutcome::success(
        ctOrderRevisionItem(jsOrder, ctUnsignedField(jsState, "state_version")));
}

CtOutcome ctHandleCancelRequest(CtContext &ctx, const Json &jsInput,
                                std::vector<MetaState::RawWrite> &vWrites) {
    Json jsState;
    CtCollections collections;
    CtOutcome loaded = ctLoadStateForWrite(ctx, jsInput, jsState, collections);
    if (!loaded.m_bOk) return loaded;
    if (!ctTaskAcceptsOrderCancel(jsState, ctx.m_bStrictRecollectionClose)) {
        return CtOutcome::failure("invalid_state",
                                  "当前任务状态不允许请求取消执行单");
    }
    const std::string strTaskId = ctStringField(jsState, "collection_task_id");
    const std::string strOrderId = ctStringField(jsInput, "execution_order_id");
    const std::string strRequestId = ctStringField(jsInput, "request_id");
    const Json jsOrderRef = jsInput.value("execution_order_ref", Json());
    if (!ctValidTransferId(strRequestId)) {
        return CtOutcome::failure("invalid_request", "request_id 无效");
    }
    const std::string strReason = ctStringField(jsInput, "reason");
    if (!ctValidText(strReason, kCtMaxReasonBytes, true)) {
        return CtOutcome::failure("invalid_request", "取消请求原因必填");
    }
    const Json *pOrder = nullptr;
    for (const Json &jsOrder : collections.m_vOrders) {
        if (ctStringField(jsOrder, "execution_order_id") == strOrderId) {
            pOrder = &jsOrder;
            break;
        }
    }
    if (pOrder == nullptr) {
        return CtOutcome::failure("not_found", "执行单不属于此任务",
                                  {{"execution_order_id", strOrderId}});
    }
    if (!ctExactFixedRef(ctOrderRef(*pOrder), jsOrderRef)) {
        return CtOutcome::failure("reference_mismatch", "执行单固定引用不匹配",
                                  {{"execution_order_id", strOrderId}});
    }
    // 已替换/历史修订的执行单仍允许显式取消请求；取消不是停止证明，只阻断新计入。
    // 旧 cv17 的 cancelled/cancel_unconfirmed 也在此恢复，确认真实回执由 confirm 校验。
    if (!ctOrderCanRequestCancel(*pOrder)) {
        return CtOutcome::failure("invalid_state", "执行单已处置，不能请求取消",
                                  {{"status", ctStringField(*pOrder, "status")},
                                   {"disposition",
                                    ctStringField(*pOrder, "disposition")}});
    }
    const auto optExistingState =
        ctReadCancelState(ctx.m_meta, ctx.m_strProject, strTaskId, strOrderId);
    if (optExistingState.has_value()) {
        const auto optExistingRequest = ctReadCancelRequest(
            ctx.m_meta, ctx.m_strProject, strTaskId, strOrderId, strRequestId);
        if (ctStringField(*optExistingState, "request_id") != strRequestId ||
            !ctExactFixedRef(optExistingState->value("execution_order_ref", Json()),
                             jsOrderRef) ||
            !optExistingRequest.has_value() ||
            !ctExactFixedRef(
                optExistingRequest->value("execution_order_ref", Json()), jsOrderRef) ||
            ctStringField(*optExistingRequest, "reason") != strReason) {
            return CtOutcome::failure("cancel_conflict",
                                      "执行单已有其他取消请求或同一编号内容不同",
                                      {{"execution_order_id", strOrderId},
                                       {"request_id",
                                        ctStringField(*optExistingState, "request_id")}});
        }
        return CtOutcome::success(
            {{"collection_task_id", strTaskId},
             {"execution_order_id", strOrderId},
             {"execution_order_ref", jsOrderRef},
             {"request_id", strRequestId},
             {"status", "requested"},
             {"state_version", ctUnsignedField(jsState, "state_version")}});
    }
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctCancelRequestKey(ctx.m_strProject, strTaskId, strOrderId,
                                                strRequestId),
        dumpJson({{"schema_version", 2},
                  {"kind", "cancel_request"},
                  {"project_id", ctx.m_strProject},
                  {"collection_task_id", strTaskId},
                  {"execution_order_id", strOrderId},
                  {"execution_order_ref", jsOrderRef},
                  {"request_id", strRequestId},
                  {"reason", strReason},
                  {"requested_at", ctx.m_strCreatedAt},
                  {"requested_by", ctx.m_strActor}})));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctCancelStateKey(ctx.m_strProject, strTaskId, strOrderId),
        dumpJson({{"schema_version", 2},
                  {"kind", "cancel_state"},
                  {"project_id", ctx.m_strProject},
                  {"collection_task_id", strTaskId},
                  {"execution_order_id", strOrderId},
                  {"execution_order_ref", jsOrderRef},
                  {"request_id", strRequestId},
                  {"status", "requested"},
                  {"updated_at", ctx.m_strCreatedAt},
                  {"updated_by", ctx.m_strActor}})));
    jsState["order_lifecycle_model"] = 2;
    jsState["updated_at"] = ctx.m_strCreatedAt;
    jsState["state_version"] = ctUnsignedField(jsState, "state_version") + 1;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctStateKey(ctx.m_strProject, strTaskId), dumpJson(jsState)));
    ctAppendAudit(vWrites, ctx, strTaskId,
                  {{"execution_order_id", strOrderId},
                   {"execution_order_ref", jsOrderRef},
                   {"request_id", strRequestId},
                   {"status", "requested"},
                   {"reason", strReason},
                   {"state_version", ctUnsignedField(jsState, "state_version")}},
                  "|cancel-request|" + strRequestId);
    return CtOutcome::success(
        {{"collection_task_id", strTaskId},
         {"execution_order_id", strOrderId},
         {"execution_order_ref", jsOrderRef},
         {"request_id", strRequestId},
         {"status", "requested"},
         {"state_version", ctUnsignedField(jsState, "state_version")}});
}

CtOutcome ctHandleCancelConfirm(CtContext &ctx, const Json &jsInput,
                                std::vector<MetaState::RawWrite> &vWrites) {
    Json jsState;
    CtCollections collections;
    CtOutcome loaded = ctLoadStateForWrite(ctx, jsInput, jsState, collections);
    if (!loaded.m_bOk) return loaded;
    if (!ctTaskAcceptsOrderCancel(jsState, ctx.m_bStrictRecollectionClose)) {
        return CtOutcome::failure("invalid_state",
                                  "当前任务状态不允许确认取消执行单");
    }
    const std::string strTaskId = ctStringField(jsState, "collection_task_id");
    const std::string strOrderId = ctStringField(jsInput, "execution_order_id");
    const std::string strRequestId = ctStringField(jsInput, "request_id");
    const std::string strCancelRecordId = ctStringField(jsInput, "cancel_record_id");
    const Json jsOrderRef = jsInput.value("execution_order_ref", Json());
    const Json jsProducer = ctObjectField(jsInput, "producer");
    const std::string strComponent = ctStringField(jsProducer, "component");
    const std::string strVersion = ctStringField(jsProducer, "version");
    const std::string strOccurredAt = ctStringField(jsInput, "occurred_at");
    const std::string strReason = ctStringField(jsInput, "reason");
    if (!ctValidTransferId(strRequestId) ||
        !ctValidText(strCancelRecordId, kCtMaxEventRecordIdBytes, true) ||
        !ctValidText(strComponent, kCtMaxProducerComponentBytes, true) ||
        !ctValidText(strVersion, kCtMaxProducerVersionBytes, true) ||
        !parseRfc3339(strOccurredAt).has_value() ||
        !ctValidText(strReason, kCtMaxReasonBytes, true)) {
        return CtOutcome::failure("invalid_request", "取消确认字段无效");
    }
    const Json *pOrder = nullptr;
    for (const Json &jsOrder : collections.m_vOrders) {
        if (ctStringField(jsOrder, "execution_order_id") == strOrderId) {
            pOrder = &jsOrder;
            break;
        }
    }
    if (pOrder == nullptr) {
        return CtOutcome::failure("not_found", "执行单不属于此任务",
                                  {{"execution_order_id", strOrderId}});
    }
    if (!ctExactFixedRef(ctOrderRef(*pOrder), jsOrderRef)) {
        return CtOutcome::failure("reference_mismatch", "执行单固定引用不匹配",
                                  {{"execution_order_id", strOrderId}});
    }
    // 已替换/历史修订的执行单仍允许显式取消确认；确认只记录事实并阻断新计入。
    const auto optCancelState =
        ctReadCancelState(ctx.m_meta, ctx.m_strProject, strTaskId, strOrderId);
    if (!optCancelState.has_value() ||
        ctStringField(*optCancelState, "request_id") != strRequestId) {
        return CtOutcome::failure("cancel_conflict", "取消请求不存在或编号不匹配",
                                  {{"execution_order_id", strOrderId},
                                   {"request_id", strRequestId}});
    }
    const auto optRequest = ctReadCancelRequest(
        ctx.m_meta, ctx.m_strProject, strTaskId, strOrderId, strRequestId);
    if (!optRequest.has_value() ||
        !ctExactFixedRef(optRequest->value("execution_order_ref", Json()), jsOrderRef)) {
        return CtOutcome::failure("cancel_conflict", "取消请求记录缺失或引用不符");
    }
    const auto optRequestedAt =
        parseRfc3339(ctStringField(*optRequest, "requested_at"));
    const auto optOccurredAt = parseRfc3339(strOccurredAt);
    if (!optRequestedAt.has_value() || !optOccurredAt.has_value() ||
        *optOccurredAt < *optRequestedAt) {
        return CtOutcome::failure(
            "cancel_conflict", "cancel_received 事件时间早于取消请求",
            {{"requested_at", ctStringField(*optRequest, "requested_at")},
             {"occurred_at", strOccurredAt}});
    }
    const std::string strOccurredAtNormalized = formatRfc3339(*optOccurredAt);
    const auto optExistingConfirm = ctReadCancelConfirm(
        ctx.m_meta, ctx.m_strProject, strTaskId, strOrderId, strRequestId);
    if (optExistingConfirm.has_value()) {
        if (ctStringField(*optExistingConfirm, "cancel_record_id") == strCancelRecordId &&
            ctExactFixedRef(optExistingConfirm->value("execution_order_ref", Json()),
                            jsOrderRef) &&
            ctExactFixedRef(optExistingConfirm->value("producer", Json()), jsProducer) &&
            ctStringField(*optExistingConfirm, "occurred_at") ==
                strOccurredAtNormalized &&
            ctStringField(*optExistingConfirm, "reason") == strReason) {
            return CtOutcome::success(
                {{"collection_task_id", strTaskId},
                 {"execution_order_id", strOrderId},
                 {"execution_order_ref", jsOrderRef},
                 {"request_id", strRequestId},
                 {"cancel_record_id", strCancelRecordId},
                 {"producer", jsProducer},
                 {"status", "confirmed"},
                 {"state_version", ctUnsignedField(jsState, "state_version")}});
        }
        return CtOutcome::failure("cancel_conflict", "同一请求已有不同取消确认",
                                  {{"request_id", strRequestId}});
    }
    const auto optEvent = ctReadRecord(
        ctx.m_meta, ctExecutionEventKey(ctx.m_strProject, strComponent, strCancelRecordId),
        "collection cancel event");
    if (!optEvent.has_value() ||
        ctStringField(*optEvent, "event_type") != "cancel_received" ||
        ctStringField(*optEvent, "cancel_request_id") != strRequestId ||
        !ctExactFixedRef(optEvent->value("execution_order_ref", Json()), jsOrderRef) ||
        ctStringField(*optEvent, "record_id") != strCancelRecordId ||
        ctStringField(*optEvent, "occurred_at") != strOccurredAtNormalized ||
        !ctExactFixedRef(optEvent->value("producer", Json()), jsProducer)) {
        return CtOutcome::failure(
            "cancel_conflict",
            "取消确认必须引用同一取消请求的已持久化 cancel_received 事件",
            {{"cancel_record_id", strCancelRecordId}, {"request_id", strRequestId}});
    }
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctCancelConfirmKey(ctx.m_strProject, strTaskId, strOrderId,
                                                strRequestId),
        dumpJson({{"schema_version", 2},
                  {"kind", "cancel_confirmation"},
                  {"project_id", ctx.m_strProject},
                  {"collection_task_id", strTaskId},
                  {"execution_order_id", strOrderId},
                  {"execution_order_ref", jsOrderRef},
                  {"request_id", strRequestId},
                  {"cancel_record_id", strCancelRecordId},
                  {"producer", jsProducer},
                  {"occurred_at", strOccurredAtNormalized},
                  {"reason", strReason},
                  {"confirmed_at", ctx.m_strCreatedAt},
                  {"confirmed_by", ctx.m_strActor}})));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctCancelStateKey(ctx.m_strProject, strTaskId, strOrderId),
        dumpJson({{"schema_version", 2},
                  {"kind", "cancel_state"},
                  {"project_id", ctx.m_strProject},
                  {"collection_task_id", strTaskId},
                  {"execution_order_id", strOrderId},
                  {"execution_order_ref", jsOrderRef},
                  {"request_id", strRequestId},
                  {"status", "confirmed"},
                  {"cancel_record_id", strCancelRecordId},
                  {"producer", jsProducer},
                  {"updated_at", ctx.m_strCreatedAt},
                  {"updated_by", ctx.m_strActor}})));
    Json jsOrder = *pOrder;
    // 取消确认是独立事实：open 单或此前仅以 cancel_unconfirmed 记下的 cancelled
    // 单在收到精确回执后升级为 cancel_confirmed；已 reported_done 的单保持原处置，
    // 仍记录 cancel_record_id，绝不改写成停止证明。
    const std::string strPriorStatus = ctStringField(jsOrder, "status");
    const std::string strPriorDisposition = ctStringField(jsOrder, "disposition");
    if (strPriorStatus == "open" ||
        (strPriorStatus == "cancelled" && strPriorDisposition == "cancel_unconfirmed")) {
        jsOrder["status"] = "cancelled";
        jsOrder["disposition"] = "cancel_confirmed";
        jsOrder["disposition_reason"] = strReason;
        jsOrder["disposition_unconfirmed"] = false;
        jsOrder["disposed_at"] = ctx.m_strCreatedAt;
        jsOrder["disposed_by"] = ctx.m_strActor;
    }
    jsOrder["cancel_request_id"] = strRequestId;
    jsOrder["cancel_record_id"] = strCancelRecordId;
    jsOrder["cancel_producer"] = jsProducer;
    jsOrder["cancel_confirmed_at"] = ctx.m_strCreatedAt;
    jsOrder["updated_at"] = ctx.m_strCreatedAt;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctOrderKey(ctx.m_strProject, strTaskId, strOrderId),
        dumpJson(jsOrder)));
    jsState["order_lifecycle_model"] = 2;
    jsState["updated_at"] = ctx.m_strCreatedAt;
    jsState["state_version"] = ctUnsignedField(jsState, "state_version") + 1;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctStateKey(ctx.m_strProject, strTaskId), dumpJson(jsState)));
    ctAppendAudit(vWrites, ctx, strTaskId,
                  {{"execution_order_id", strOrderId},
                   {"execution_order_ref", jsOrderRef},
                   {"request_id", strRequestId},
                   {"cancel_record_id", strCancelRecordId},
                   {"producer", jsProducer},
                   {"status", "confirmed"},
                   {"reason", strReason},
                   {"state_version", ctUnsignedField(jsState, "state_version")}},
                  "|cancel-confirm|" + strRequestId);
    return CtOutcome::success(
        {{"collection_task_id", strTaskId},
         {"execution_order_id", strOrderId},
         {"execution_order_ref", jsOrderRef},
         {"request_id", strRequestId},
         {"cancel_record_id", strCancelRecordId},
         {"producer", jsProducer},
         {"status", "confirmed"},
         {"state_version", ctUnsignedField(jsState, "state_version")}});
}

// ---- 人工提交计划反馈（cv19） ----

CtOutcome ctHandlePlanFeedback(CtContext &ctx, const Json &jsInput,
                               std::vector<MetaState::RawWrite> &vWrites) {
    const std::string strTaskId = ctStringField(jsInput, "collection_task_id");
    const std::string strClosureId = ctStringField(jsInput, "closure_id");
    const std::string strBatchId = ctStringField(jsInput, "batch_id");
    const std::string strReason = ctStringField(jsInput, "reason");
    const Json jsArtifact = jsInput.value("artifact", Json::object());
    if (!ctIsTaskId(strClosureId) ||
        !ctValidText(strBatchId, kCtMaxEpisodeIdBytes, false) ||
        !ctValidText(strReason, kCtMaxReasonBytes, true) ||
        !ctValidArtifactShape(jsArtifact)) {
        return CtOutcome::failure("invalid_request", "计划反馈字段无效");
    }
    const auto optState = ctReadState(ctx.m_meta, ctx.m_strProject, strTaskId);
    if (!optState.has_value()) {
        return CtOutcome::failure("not_found", "采集任务不存在",
                                  {{"collection_task_id", strTaskId}});
    }
    if (jsInput.contains("expected_state_version")) {
        uint64_t u64Expected = 0;
        if (!ctJsonUnsigned(jsInput["expected_state_version"], u64Expected) ||
            u64Expected != ctUnsignedField(*optState, "state_version")) {
            return CtOutcome::failure("version_conflict", "任务状态版本已变化，请重新读取",
                                      {{"current_state_version",
                                        ctUnsignedField(*optState, "state_version")}});
        }
    }
    CtCollections collections;
    if (!ctLoadCollections(ctx.m_meta, ctx.m_strProject, strTaskId, collections)) {
        return CtOutcome::failure("database_unavailable", "采集任务记录读取不完整");
    }
    const Json *pClosure = ctFindClosure(collections, strClosureId);
    if (pClosure == nullptr) {
        return CtOutcome::failure("not_found", "结项记录不存在",
                                  {{"closure_id", strClosureId}});
    }
    // 回执身份只依赖不可变闭包摘要、固定 pin SHA 与 reason；同内容 replay 必须在
    // QC/Blob/guard 准备之前返回，不能因证据后来吊销/删除而改变历史回执。
    const std::string strArtifactSha = ctStringField(jsArtifact, "sha256");
    const std::string strContentDigest = sha256Hex(canonicalJson(
        {{"artifact_sha256", strArtifactSha}, {"reason", strReason}}));
    const uint64_t u64TaskRevision = ctRevisionOfRef(
        pClosure->value("task_ref", Json()), 1);
    const std::string strReceiptKey = ctPlanFeedbackReceiptKey(
        ctx.m_strProject, strTaskId, u64TaskRevision, strClosureId, strBatchId);
    if (const auto optExisting = ctReadRecord(ctx.m_meta, strReceiptKey,
                                              "collection plan feedback receipt");
        optExisting.has_value()) {
        if (ctStringField(*optExisting, "artifact_sha256") == strArtifactSha &&
            ctSameFixedArtifact(optExisting->value("artifact", Json()), jsArtifact) &&
            ctStringField(*optExisting, "reason") == strReason) {
            return CtOutcome::success(*optExisting);
        }
        return CtOutcome::failure("record_conflict",
                                  "同一固定 CT 版本/闭包/批次已有不同反馈内容",
                                  {{"closure_id", strClosureId},
                                   {"batch_id", strBatchId}});
    }
    const uint64_t u64ClosureSeq = ctUnsignedField(*pClosure, "closure_seq");
    const auto optEvidence = ctReadRecord(
        ctx.m_meta, ctClosureEvidenceKey(ctx.m_strProject, strTaskId, u64ClosureSeq),
        "collection closure evidence");
    if (!optEvidence.has_value()) {
        return CtOutcome::failure("database_unavailable", "结项固定证据不可读");
    }
    const Json jsEpisodes = optEvidence->value("episodes", Json::array());
    if (!jsEpisodes.is_array() ||
        sha256Hex(canonicalJson(jsEpisodes)) !=
            ctStringField(*pClosure, "episode_evidence_sha256")) {
        return CtOutcome::failure("database_unavailable", "结项固定证据摘要不一致");
    }
    const Json jsSource = ctSourceForClosure(ctx.m_meta, *optState, *pClosure);
    if (jsSource.empty()) {
        return CtOutcome::failure("source_missing", "采集任务没有冻结计划来源");
    }
    const Json jsPrepared = jsInput.value("prepared", Json::object());
    const Json jsRecord = ctObjectField(jsPrepared, "record");
    const Json jsGuards = ctObjectField(jsPrepared, "guards");
    if (jsRecord.empty() || !ctGuardsComplete(jsGuards) || !ctx.m_fnGuard ||
        !ctx.m_fnGuard(ctx.m_strProject, jsGuards)) {
        return CtOutcome::failure("evidence_changed", "计划反馈证据守卫不完整或已变化");
    }
    if (!ctSameFixedArtifact(ctObjectField(jsRecord, "artifact"), jsArtifact)) {
        return CtOutcome::failure("reference_mismatch",
                                  "已准备记录 artifact 与请求固定引用不一致");
    }
    CtOutcome recordCheck = ctValidatePlanFeedbackRecord(
        jsSource, *pClosure, jsEpisodes, collections, strBatchId, jsRecord);
    if (!recordCheck.m_bOk) return recordCheck;

    CollectionFeedbackOrigin origin;
    origin.m_strCollectionTaskId = strTaskId;
    origin.m_u64CollectionTaskRevision = u64TaskRevision;
    origin.m_strClosureId = strClosureId;
    origin.m_strCollectionBatchId = strBatchId;
    const CollectionPlanFeedbackResult staged = stageCollectionPlanFeedback(
        ctx.m_meta, ctx.m_strProject, ctx.m_strActor, ctx.m_strScopedKey,
        ctx.m_strCreatedAt, ctx.m_i64Now, jsSource.value("plan_ref", Json()), origin,
        strReason, jsArtifact, jsPrepared, ctx.m_fnGuard, vWrites);
    if (!staged.m_bOk) {
        return CtOutcome::failure(staged.m_strCode, staged.m_strMessage,
                                  staged.m_jsDetails);
    }
    Json jsReceipt = {
        {"schema_version", 1},
        {"kind", "plan_feedback_receipt"},
        {"project_id", ctx.m_strProject},
        {"collection_task_id", strTaskId},
        {"collection_task_ref", pClosure->value("task_ref", Json())},
        {"collection_task_revision", u64TaskRevision},
        {"closure_id", strClosureId},
        {"collection_state_version", pClosure->value("state_version", Json(nullptr))},
        {"batch_id", strBatchId},
        {"plan_ref", jsSource.value("plan_ref", Json())},
        {"artifact", jsArtifact},
        {"artifact_sha256", strArtifactSha},
        {"reason", strReason},
        {"content_digest", strContentDigest},
        {"result_id", staged.m_strResultId},
        {"result_revision", staged.m_u64ResultRevision},
        {"record_seq", staged.m_u64RecordSeq},
        {"status", "accepted"},
        {"received_at", ctx.m_strCreatedAt},
        {"received_by", ctx.m_strActor}};
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), strReceiptKey,
                                       dumpJson(jsReceipt)));
    ctAppendAudit(vWrites, ctx, strTaskId,
                  {{"closure_id", strClosureId},
                   {"batch_id", strBatchId},
                   {"plan_ref", jsSource.value("plan_ref", Json())},
                   {"artifact_sha256", strArtifactSha},
                   {"result_id", staged.m_strResultId},
                   {"result_revision", staged.m_u64ResultRevision},
                   {"record_seq", staged.m_u64RecordSeq},
                   {"content_digest", strContentDigest}},
                  "|plan-feedback|" + strClosureId + "|" + strBatchId);
    return CtOutcome::success(std::move(jsReceipt));
}

// ---- 归属差异 hold/no_credit 审计（cv20） ----

bool ctValidAttributionRecordId(const std::string &strValue) {
    if (strValue.empty() || strValue.size() > 128) return false;
    for (char chValue : strValue) {
        const bool bAlnum = (chValue >= '0' && chValue <= '9') ||
                            (chValue >= 'A' && chValue <= 'Z') ||
                            (chValue >= 'a' && chValue <= 'z');
        if (!bAlnum && chValue != '-' && chValue != '_' && chValue != '.' &&
            chValue != ':') {
            return false;
        }
    }
    return true;
}

// resolve 只能采信真正已交付且当前质检合格的实际采集；pending/rejected/
// not_saved 一律不得生成 credit overlay。
bool ctAttributionRecordCreditable(const Json &jsRecord) {
    return ctStringField(jsRecord, "recording_status") == "saved" &&
           ctBoolField(jsRecord, "delivered") &&
           ctStringField(jsRecord, "qualification") == "qualified" &&
           ctIsSha256(ctStringField(jsRecord, "source_group_id"));
}

// 在检查任何可变证据（QC/Blob/guards）之前，用 durable event 判定同 record
// 身份的历史重放。0=无既有事件，1=同 subject/review/predecessor 可重放，
// 2=冲突（填充 code/message）。
int ctLookupAttributionEventReplay(
    MetaState &meta, const std::string &strProject, const std::string &strTaskId,
    const std::string &strRecordId, const std::string &strSupersedes,
    const CollectionAttributionSubjectIdentity &subject,
    const CollectionAttributionReview &review, Json &jsEventOut,
    std::string &strCode, std::string &strMessage) {
    jsEventOut = Json::object();
    strCode.clear();
    strMessage.clear();
    const auto optEvent = ctReadRecord(
        meta, collectionAttributionEventKey(strProject, strTaskId, strRecordId),
        "collection attribution event");
    if (!optEvent.has_value()) return 0;
    std::string strStoredSha;
    std::string strStoredSupersedes;
    bool bStoredHasSupersedes = false;
    if (!detail::isStoredEventIdentity(*optEvent, strProject, strTaskId, strRecordId,
                                       subject, strStoredSha, strStoredSupersedes,
                                       bStoredHasSupersedes)) {
        strCode = "stored_event_invalid";
        strMessage = "既有归属事件身份/形状非法";
        return 2;
    }
    const bool bSamePredecessor =
        bStoredHasSupersedes ? (strStoredSupersedes == strSupersedes)
                             : strSupersedes.empty();
    if (strStoredSha != collectionAttributionContentDigest(subject, review) ||
        !bSamePredecessor) {
        strCode = "content_conflict";
        strMessage = "同一 record_id 的 subject/review/predecessor 不同";
        return 2;
    }
    jsEventOut = *optEvent;
    return 1;
}

// 归属占用的原子校验/预留：episode 与 source 都是项目级唯一。已存在的占用必须
// 精确属于本任务/本 Episode，否则拒绝外部冲突；缺失时用实际旧执行单身份预留，
// 与 overlay 写入同批提交。
CtOutcome ctVerifyOrReserveAttributionClaims(
    CtContext &ctx, const std::string &strTaskId, const std::string &strEpisodeId,
    const std::string &strSourceGroupId, const std::string &strOrderId,
    std::vector<MetaState::RawWrite> &vWrites) {
    const auto optEpisodeClaim = ctReadRecord(
        ctx.m_meta, ctEpisodeClaimKey(ctx.m_strProject, strEpisodeId),
        "collection episode claim");
    if (optEpisodeClaim.has_value()) {
        if (ctStringField(*optEpisodeClaim, "project_id") != ctx.m_strProject ||
            ctStringField(*optEpisodeClaim, "collection_task_id") != strTaskId ||
            ctStringField(*optEpisodeClaim, "episode_id") != strEpisodeId ||
            ctStringField(*optEpisodeClaim, "execution_order_id") != strOrderId) {
            return CtOutcome::failure(
                "duplicate_episode",
                "Episode 身份已被其他项目/任务/执行单占用，不能在本任务内记入 credit",
                {{"episode_id", strEpisodeId},
                 {"execution_order_id", strOrderId}});
        }
    } else {
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(), ctEpisodeClaimKey(ctx.m_strProject, strEpisodeId),
            dumpJson({{"project_id", ctx.m_strProject},
                      {"collection_task_id", strTaskId},
                      {"execution_order_id", strOrderId},
                      {"episode_id", strEpisodeId},
                      {"created_at", ctx.m_strCreatedAt}})));
    }
    if (!ctIsSha256(strSourceGroupId)) {
        return CtOutcome::failure("invalid_evidence",
                                  "resolve 缺少规范的 source_group_id");
    }
    const auto optSourceClaim = ctReadRecord(
        ctx.m_meta, ctSourceClaimKey(ctx.m_strProject, strSourceGroupId),
        "collection source claim");
    if (optSourceClaim.has_value()) {
        if (ctStringField(*optSourceClaim, "project_id") != ctx.m_strProject ||
            ctStringField(*optSourceClaim, "collection_task_id") != strTaskId ||
            ctStringField(*optSourceClaim, "episode_id") != strEpisodeId ||
            ctStringField(*optSourceClaim, "source_group_id") != strSourceGroupId) {
            return CtOutcome::failure(
                "duplicate_source",
                "同一原始数据已被其他项目/任务/Episode 占用，不能在本任务内重复记入",
                {{"episode_id", strEpisodeId},
                 {"source_group_id", strSourceGroupId}});
        }
    } else {
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(), ctSourceClaimKey(ctx.m_strProject, strSourceGroupId),
            dumpJson({{"project_id", ctx.m_strProject},
                      {"collection_task_id", strTaskId},
                      {"execution_order_id", strOrderId},
                      {"episode_id", strEpisodeId},
                      {"source_group_id", strSourceGroupId},
                      {"created_at", ctx.m_strCreatedAt}})));
    }
    return CtOutcome::success(Json::object());
}

CtOutcome ctBuildAttributionSubject(MetaState &meta, const std::string &strProject,
                                    const std::string &strTaskId,
                                    const CtCollections &collections,
                                    const Json &jsSubject,
                                    CollectionAttributionSubjectIdentity &subjectOut) {
    if (!jsSubject.is_object()) {
        return CtOutcome::failure("invalid_request", "subject 必须是对象");
    }
    const std::string strKind = ctStringField(jsSubject, "kind");
    if (strKind == "registered_episode_pin") {
        const std::string strEpisodeId = ctStringField(jsSubject, "episode_id");
        if (!ctValidEpisodeId(strEpisodeId)) {
            return CtOutcome::failure("invalid_request", "subject.episode_id 无效");
        }
        std::string strSourceGroup;
        if (jsSubject.contains("source_group_id") &&
            !jsSubject["source_group_id"].is_null()) {
            if (!jsSubject["source_group_id"].is_string()) {
                return CtOutcome::failure("invalid_request",
                                          "subject.source_group_id 类型非法");
            }
            strSourceGroup = jsSubject["source_group_id"].get<std::string>();
            if (!ctIsSha256(strSourceGroup)) {
                return CtOutcome::failure("invalid_request",
                                          "subject.source_group_id 无效");
            }
        }
        const Json *pEpisode = nullptr;
        for (const Json &jsEpisode : collections.m_vEpisodes) {
            if (ctStringField(jsEpisode, "episode_id") == strEpisodeId) {
                pEpisode = &jsEpisode;
                break;
            }
        }
        if (pEpisode == nullptr) {
            return CtOutcome::failure("subject_missing", "登记 Episode 不存在",
                                      {{"episode_id", strEpisodeId}});
        }
        if (!strSourceGroup.empty() &&
            ctStringField(*pEpisode, "source_group_id") != strSourceGroup) {
            return CtOutcome::failure("subject_missing",
                                      "登记 Episode 的同源摘要不匹配",
                                      {{"episode_id", strEpisodeId}});
        }
        const Json jsArtifact = pEpisode->value("artifact", Json());
        if (jsArtifact.is_object()) {
            if (!ctValidArtifactShape(jsArtifact)) {
                return CtOutcome::failure(
                    "invalid_evidence", "登记 Episode 的固定 artifact 不完整",
                    {{"episode_id", strEpisodeId}});
            }
            subjectOut.m_optArtifact = CollectionArtifactFixedRef{
                ctStringField(jsArtifact, "package_id"),
                ctUnsignedField(jsArtifact, "version"),
                ctStringField(jsArtifact, "manifest_digest"),
                ctStringField(jsArtifact, "path"),
                ctStringField(jsArtifact, "sha256")};
        } else if (!jsArtifact.is_null()) {
            return CtOutcome::failure(
                "invalid_evidence", "登记 Episode 的固定 artifact 形状非法",
                {{"episode_id", strEpisodeId}});
        }
        subjectOut.m_eKind = CollectionAttributionSubjectKind::kRegisteredEpisodePin;
        subjectOut.m_strEpisodeId = strEpisodeId;
        subjectOut.m_strSourceGroupId = strSourceGroup;
        return CtOutcome::success(Json::object());
    }
    if (strKind == "receipt_item") {
        const std::string strTransferId = ctStringField(jsSubject, "transfer_id");
        const std::string strEpisodeId = ctStringField(jsSubject, "episode_id");
        const std::string strItemSha = ctStringField(jsSubject, "item_sha256");
        if (!ctValidTransferId(strTransferId) || !ctValidEpisodeId(strEpisodeId) ||
            !ctIsSha256(strItemSha)) {
            return CtOutcome::failure("invalid_request", "receipt subject 字段无效");
        }
        const auto optReceipt = ctReadRecord(
            meta, ctReturnItemKey(strProject, strTaskId, strTransferId, strEpisodeId),
            "collection return item receipt");
        if (!optReceipt.has_value() ||
            ctStringField(*optReceipt, "sha256") != strItemSha ||
            ctStringField(*optReceipt, "episode_id") != strEpisodeId ||
            ctStringField(*optReceipt, "transfer_id") != strTransferId) {
            return CtOutcome::failure("subject_missing", "回流逐项回执不存在或摘要不符",
                                      {{"transfer_id", strTransferId},
                                       {"episode_id", strEpisodeId}});
        }
        subjectOut.m_eKind = CollectionAttributionSubjectKind::kReceiptItem;
        subjectOut.m_strEpisodeId = strEpisodeId;
        subjectOut.m_strTransferId = strTransferId;
        subjectOut.m_strItemSha256 = strItemSha;
        return CtOutcome::success(Json::object());
    }
    return CtOutcome::failure("invalid_request",
                              "subject.kind 必须是 registered_episode_pin/receipt_item");
}

CtOutcome ctHandleRecordAttributionDifference(
    CtContext &ctx, const Json &jsInput, std::vector<MetaState::RawWrite> &vWrites) {
    const std::string strTaskId = ctStringField(jsInput, "collection_task_id");
    const std::string strRecordId = ctStringField(jsInput, "record_id");
    const std::string strSupersedes = ctStringField(jsInput, "supersedes_record_id");
    if (!ctValidAttributionRecordId(strRecordId) ||
        (!strSupersedes.empty() && !ctValidAttributionRecordId(strSupersedes))) {
        return CtOutcome::failure("invalid_request", "record_id/supersedes_record_id 无效");
    }
    uint64_t u64Expected = 0;
    if (!ctJsonUnsigned(jsInput.value("expected_state_version", Json()), u64Expected) ||
        u64Expected == 0) {
        return CtOutcome::failure("invalid_request", "expected_state_version 必填");
    }
    const auto optState = ctReadState(ctx.m_meta, ctx.m_strProject, strTaskId);
    if (!optState.has_value()) {
        return CtOutcome::failure("not_found", "采集任务不存在",
                                  {{"collection_task_id", strTaskId}});
    }
    // 取消后固定的观察计数与信用不得再被归属审计/覆盖改变；迟到事实只保留回执。
    if (ctTaskStatusCancelled(*optState)) {
        return CtOutcome::failure("task_cancelled",
                                  "任务已取消，不能改变归属审计或信用覆盖",
                                  {{"status", ctStringField(*optState, "status")}});
    }
    CtCollections collections;
    if (!ctLoadCollections(ctx.m_meta, ctx.m_strProject, strTaskId, collections)) {
        return CtOutcome::failure("database_unavailable", "采集任务记录读取不完整");
    }
    CollectionAttributionSubjectIdentity subject;
    CtOutcome subjectOutcome = ctBuildAttributionSubject(
        ctx.m_meta, ctx.m_strProject, strTaskId, collections,
        jsInput.value("subject", Json()), subject);
    if (!subjectOutcome.m_bOk) return subjectOutcome;

    const CollectionAttributionReviewParse parsed =
        parseCollectionAttributionReview(jsInput.value("review", Json()));
    if (!parsed.m_bOk) {
        return CtOutcome::failure(parsed.m_strCode, parsed.m_strMessage);
    }
    const CollectionAttributionReview &review = parsed.m_review;
    if (review.m_eDecision == CollectionAttributionDecision::kResolve) {
        return CtOutcome::failure(
            "attribution_resolve_not_enabled",
            "resolve/credit 归属纠正尚未开放，只能记录 hold/no_credit 审计决定");
    }
    if (review.m_optResolvedTaskRef.has_value() ||
        review.m_optResolvedOrderRef.has_value()) {
        return CtOutcome::failure(
            "attribution_resolve_not_enabled",
            "hold/no_credit 不接受 resolved 引用");
    }
    CollectionVerifiedReceiptContext verifyContext;
    verifyContext.m_jsOriginalReported = Json(nullptr);
    verifyContext.m_strAuthenticatedProjectId = ctx.m_strProject;
    verifyContext.m_strAuthenticatedCollectionTaskId = strTaskId;
    verifyContext.m_strDecisionAt = ctx.m_strCreatedAt;
    const CollectionAttributionResult decision =
        evaluateVerifiedReceiptAttribution(verifyContext, review);
    if (!decision.accepted()) {
        return CtOutcome::failure(decision.m_strCode, decision.m_strMessage);
    }

    CollectionAttributionStageRequest request;
    request.m_strProjectId = ctx.m_strProject;
    request.m_strCollectionTaskId = strTaskId;
    request.m_strRecordId = strRecordId;
    request.m_strSupersedesRecordId = strSupersedes;
    request.m_strActor = ctx.m_strActor;
    request.m_strDecidedAt = ctx.m_strCreatedAt;
    request.m_subject = subject;
    request.m_review = review;
    request.m_decision = decision;
    request.m_jsOriginalReported =
        decision.m_jsDecisionEvent.value("original_reported", Json(nullptr));
    std::vector<MetaState::RawWrite> vAttributionWrites;
    const CollectionAttributionStageResult staged = stageCollectionAttributionDecision(
        ctx.m_meta, request, vAttributionWrites);
    if (staged.m_eOutcome == CollectionAttributionStageOutcome::kReplayed) {
        return CtOutcome::success(
            {{"status", "replayed"},
             {"affects_counts", false},
             {"event", staged.m_jsEvent},
             {"record_id", staged.m_strRecordId},
             {"content_sha256", staged.m_strContentSha256},
             {"state_version", ctUnsignedField(*optState, "state_version")}});
    }
    if (staged.m_eOutcome != CollectionAttributionStageOutcome::kStored) {
        const std::string strCode = staged.m_strCode.empty()
            ? std::string("invalid_request")
            : staged.m_strCode;
        return CtOutcome::failure(strCode, staged.m_strMessage);
    }
    Json jsState = *optState;
    if (u64Expected != ctUnsignedField(jsState, "state_version")) {
        return CtOutcome::failure("version_conflict", "任务状态版本已变化，请重新读取",
                                  {{"current_state_version",
                                    ctUnsignedField(jsState, "state_version")}});
    }
    vWrites.insert(vWrites.end(), vAttributionWrites.begin(), vAttributionWrites.end());
    jsState["updated_at"] = ctx.m_strCreatedAt;
    jsState["state_version"] = ctUnsignedField(jsState, "state_version") + 1;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctStateKey(ctx.m_strProject, strTaskId), dumpJson(jsState)));
    ctAppendAudit(vWrites, ctx, strTaskId,
                  {{"record_id", strRecordId},
                   {"supersedes_record_id", strSupersedes},
                   {"episode_id", subject.m_strEpisodeId},
                   {"decision", detail::decisionCode(review.m_eDecision)},
                   {"affects_counts", false},
                   {"content_sha256", staged.m_strContentSha256},
                   {"state_version", ctUnsignedField(jsState, "state_version")}},
                  "|attribution|" + strRecordId);
    return CtOutcome::success(
        {{"status", "stored"},
         {"affects_counts", false},
         {"event", staged.m_jsEvent},
         {"record_id", staged.m_strRecordId},
         {"content_sha256", staged.m_strContentSha256},
         {"state_version", ctUnsignedField(jsState, "state_version")}});
}

// ---- 归属纠正 resolve/credit overlay（cv21） ----

Json ctAttributionTaskRefJson(const CollectionTaskFixedRef &ref) {
    return {{"collection_task_id", ref.m_strCollectionTaskId},
            {"revision", ref.m_u64Revision},
            {"sha256", ref.m_strSha256}};
}

Json ctAttributionOrderRefJson(const CollectionOrderFixedRef &ref) {
    return {{"execution_order_id", ref.m_strExecutionOrderId},
            {"revision", ref.m_u64Revision},
            {"sha256", ref.m_strSha256}};
}

struct CtAttributionSubjectEvidence {
    bool m_bOk = false;
    std::string m_strCode;
    std::string m_strMessage;
    Json m_jsReportedTaskRef = Json::object();
    Json m_jsReportedOrderRef = Json::object();
    Json m_jsEvidenceArtifact = Json::object();
    std::string m_strOrderId;
};

bool ctAttributionTaskRefFromJson(const Json &jsRef, CollectionTaskFixedRef &refOut) {
    if (!jsRef.is_object()) return false;
    refOut.m_strCollectionTaskId = ctStringField(jsRef, "collection_task_id");
    refOut.m_u64Revision = ctUnsignedField(jsRef, "revision");
    refOut.m_strSha256 = ctStringField(jsRef, "sha256");
    return ctIsTaskId(refOut.m_strCollectionTaskId) && refOut.m_u64Revision > 0 &&
           ctIsSha256(refOut.m_strSha256);
}

bool ctAttributionOrderRefFromJson(const Json &jsRef, CollectionOrderFixedRef &refOut) {
    if (!jsRef.is_object()) return false;
    refOut.m_strExecutionOrderId = ctStringField(jsRef, "execution_order_id");
    refOut.m_u64Revision = ctUnsignedField(jsRef, "revision");
    refOut.m_strSha256 = ctStringField(jsRef, "sha256");
    return ctIsTaskId(refOut.m_strExecutionOrderId) && refOut.m_u64Revision > 0 &&
           ctIsSha256(refOut.m_strSha256);
}

CtOutcome ctResolveAttributionSubjectEvidence(
    MetaState &meta, const std::string &strProject, const std::string &strTaskId,
    const CtCollections &collections,
    const CollectionAttributionSubjectIdentity &subject,
    CtAttributionSubjectEvidence &evidence) {
    if (subject.m_eKind == CollectionAttributionSubjectKind::kRegisteredEpisodePin) {
        const Json *pEpisode = nullptr;
        for (const Json &jsEpisode : collections.m_vEpisodes) {
            if (ctStringField(jsEpisode, "episode_id") == subject.m_strEpisodeId) {
                pEpisode = &jsEpisode;
                break;
            }
        }
        if (pEpisode == nullptr) {
            return CtOutcome::failure("subject_missing", "登记 Episode 不存在");
        }
        evidence.m_jsReportedTaskRef =
            pEpisode->value("collection_task_ref", Json());
        evidence.m_jsReportedOrderRef =
            pEpisode->value("execution_order_ref", Json());
        evidence.m_strOrderId = ctStringField(*pEpisode, "execution_order_id");
        evidence.m_jsEvidenceArtifact = pEpisode->value("artifact", Json());
        if (subject.m_optArtifact.has_value()) {
            if (!ctValidArtifactShape(evidence.m_jsEvidenceArtifact) ||
                ctStringField(evidence.m_jsEvidenceArtifact, "package_id") !=
                    subject.m_optArtifact->m_strPackageId ||
                ctUnsignedField(evidence.m_jsEvidenceArtifact, "version") !=
                    subject.m_optArtifact->m_u64Version ||
                ctStringField(evidence.m_jsEvidenceArtifact, "manifest_digest") !=
                    subject.m_optArtifact->m_strManifestDigest ||
                ctStringField(evidence.m_jsEvidenceArtifact, "path") !=
                    subject.m_optArtifact->m_strPath ||
                ctStringField(evidence.m_jsEvidenceArtifact, "sha256") !=
                    subject.m_optArtifact->m_strSha256) {
                return CtOutcome::failure(
                    "reference_mismatch", "subject artifact pin 与登记 Episode 当前值不一致");
            }
        }
    } else {
        const Json *pTransfer = nullptr;
        const auto optTransfer =
            ctReadReturnIn(meta, strProject, subject.m_strTransferId);
        if (optTransfer.has_value()) pTransfer = &*optTransfer;
        const auto optReceipt = ctReadRecord(
            meta,
            ctReturnItemKey(strProject, strTaskId, subject.m_strTransferId,
                            subject.m_strEpisodeId),
            "collection return item receipt");
        if (pTransfer == nullptr || !optReceipt.has_value()) {
            return CtOutcome::failure("subject_missing", "回流回执不存在");
        }
        const Json jsTransferArtifact =
            ctObjectField(*pTransfer, "artifact");
        if (!ctValidArtifactShape(jsTransferArtifact)) {
            return CtOutcome::failure("invalid_evidence",
                                      "回流交接缺少固定清单引用");
        }
        evidence.m_jsReportedTaskRef =
            pTransfer->value("collection_task_ref", Json());
        evidence.m_jsReportedOrderRef =
            pTransfer->value("execution_order_ref", Json());
        evidence.m_strOrderId = ctStringField(*pTransfer, "execution_order_id");
        evidence.m_jsEvidenceArtifact = {
            {"package_id", ctStringField(jsTransferArtifact, "package_id")},
            {"version", jsTransferArtifact.value("version", Json())},
            {"manifest_digest", ctStringField(jsTransferArtifact, "manifest_digest")},
            {"path", ctStringField(*optReceipt, "path")},
            {"sha256", ctStringField(*optReceipt, "sha256")}};
    }
    const bool bRequireReportedRefs =
        subject.m_eKind == CollectionAttributionSubjectKind::kRegisteredEpisodePin;
    if ((bRequireReportedRefs &&
         (!evidence.m_jsReportedTaskRef.is_object() ||
          !evidence.m_jsReportedOrderRef.is_object())) ||
        !ctValidArtifactShape(evidence.m_jsEvidenceArtifact)) {
        return CtOutcome::failure("invalid_evidence",
                                  "归属主体缺少固定任务/执行单/证据引用");
    }
    evidence.m_bOk = true;
    return CtOutcome::success(Json::object());
}

std::string ctAttributionRequirementScopeSha(
    const Json &jsState, const Json &jsBody, const std::string &strContextBasis,
    const std::string &strAcceptanceBasis) {
    const Json jsSource = jsBody.value("source", Json());
    const Json jsPlanRef = ctObjectField(jsSource, "plan_ref");
    const Json jsGroup = ctObjectField(jsSource, "group");
    return sha256Hex(canonicalJson(
        {{"collection_task_id", ctStringField(jsState, "collection_task_id")},
         {"project_id", ctStringField(jsState, "project_id")},
         {"task_id", ctStringField(jsBody, "task_id")},
         {"scene_id", ctStringField(jsBody, "scene_id")},
         {"instruction", ctStringField(jsBody, "instruction")},
         {"reason", ctStringField(jsBody, "reason")},
         {"source",
          jsSource.is_object()
              ? Json{{"plan_ref", jsPlanRef}, {"group", jsGroup}}
              : Json(nullptr)},
         {"context_basis", strContextBasis},
         {"acceptance_basis", strAcceptanceBasis}}));
}

bool ctBuildTaskAttributionScope(
    MetaState &meta, const Json &jsState, const Json &jsTaskRef, bool bCurrentActive,
    CollectionTaskAttributionScope &scopeOut) {
    const Json jsBody = ctRevisionBodyForRef(meta, jsState, jsTaskRef);
    if (jsBody.empty()) return false;
    const uint64_t u64Revision = ctRevisionOfRef(jsTaskRef, 1);
    const std::string strStatus = u64Revision == ctActiveRevision(jsState)
        ? "active"
        : ctRevisionLifecycleStatus(meta, jsState, u64Revision);
    const Json jsConfirmed =
        ctEffectiveConfirmedAt(meta, jsState, jsBody, u64Revision, strStatus);
    if (!jsConfirmed.is_string() || jsConfirmed.get<std::string>().empty()) {
        return false;
    }
    const Json jsSource = jsBody.value("source", Json());
    const Json jsPlanRef = ctObjectField(jsSource, "plan_ref");
    const Json jsGroup = ctObjectField(jsSource, "group");
    const std::string strContextBasis = jsSource.is_object()
        ? "active_learning:" + ctStringField(jsPlanRef, "plan_id") + ":" +
              std::to_string(ctUnsignedField(jsPlanRef, "revision")) + ":" +
              ctStringField(jsPlanRef, "sha256")
        : std::string("manual");
    const std::string strAcceptanceBasis = "collection_episode_v1";
    scopeOut = {};
    scopeOut.m_ref.m_strCollectionTaskId =
        ctStringField(jsTaskRef, "collection_task_id");
    scopeOut.m_ref.m_u64Revision = u64Revision;
    scopeOut.m_ref.m_strSha256 = ctStringField(jsTaskRef, "sha256");
    scopeOut.m_strProjectId = ctStringField(jsState, "project_id");
    scopeOut.m_strTaskId = ctStringField(jsBody, "task_id");
    scopeOut.m_strSceneId = ctStringField(jsBody, "scene_id");
    scopeOut.m_strInstruction = ctStringField(jsBody, "instruction");
    scopeOut.m_strContextBasis = strContextBasis;
    scopeOut.m_strAcceptanceBasis = strAcceptanceBasis;
    scopeOut.m_strRequirementScopeSha256 = ctAttributionRequirementScopeSha(
        jsState, jsBody, strContextBasis, strAcceptanceBasis);
    scopeOut.m_strSourceKind =
        jsSource.is_object() ? "active_learning" : "manual";
    scopeOut.m_strPlanId = ctStringField(jsPlanRef, "plan_id");
    scopeOut.m_u64PlanRevision = ctUnsignedField(jsPlanRef, "revision");
    scopeOut.m_strPlanSha256 = ctStringField(jsPlanRef, "sha256");
    scopeOut.m_strGroupTaskId = ctStringField(jsGroup, "task_id");
    scopeOut.m_strGroupSceneId = ctStringField(jsGroup, "scene_id");
    scopeOut.m_u64TargetCount = ctUnsignedField(jsBody, "target_count");
    scopeOut.m_u64PriorityOrder = 0;
    scopeOut.m_strOwnerId = ctStringField(jsBody, "owner_id");
    scopeOut.m_strConfirmedAt = jsConfirmed.get<std::string>();
    // 只有带固定 plan_ref（sha/group）依据的 AL 来源才能声明跨版本管理字段等效。
    // 人工来源没有可核验的 context_mapping_ref/acceptance basis，相同标签不能证明等效；
    // 保留其精确引用历史（exact_ref 仍可 resolve），但不授予 target-only 等效。
    scopeOut.m_strEquivalenceBasis =
        (bCurrentActive && scopeOut.m_strSourceKind == "active_learning")
            ? kCollectionAttributionBasisManagementOnly
            : std::string();
    return true;
}

bool ctBuildOrderAttributionScope(const Json &jsState, const Json &jsOrder,
                                  const Json &jsFallbackTaskRef,
                                  CollectionOrderAttributionScope &scopeOut) {
    const Json jsOrderRef = ctOrderRef(jsOrder);
    if (!jsOrderRef.is_object()) return false;
    const Json jsTaskRef = jsOrder.contains("collection_task_ref")
        ? jsOrder["collection_task_ref"]
        : jsFallbackTaskRef;
    if (!jsTaskRef.is_object()) return false;
    scopeOut = {};
    scopeOut.m_ref.m_strExecutionOrderId =
        ctStringField(jsOrderRef, "execution_order_id");
    scopeOut.m_ref.m_u64Revision = ctUnsignedField(jsOrderRef, "revision");
    scopeOut.m_ref.m_strSha256 = ctStringField(jsOrderRef, "sha256");
    scopeOut.m_strProjectId = ctStringField(jsState, "project_id");
    scopeOut.m_taskRef.m_strCollectionTaskId =
        ctStringField(jsTaskRef, "collection_task_id");
    scopeOut.m_taskRef.m_u64Revision = ctUnsignedField(jsTaskRef, "revision");
    scopeOut.m_taskRef.m_strSha256 = ctStringField(jsTaskRef, "sha256");
    scopeOut.m_strOperatorId = ctStringField(jsOrder, "operator_id");
    scopeOut.m_strRobotId = ctStringField(jsOrder, "robot_id");
    scopeOut.m_strCreatedAt = ctStringField(jsOrder, "created_at");
    return true;
}

CtOutcome ctHandleRecordAttributionCorrection(
    CtContext &ctx, const Json &jsInput, std::vector<MetaState::RawWrite> &vWrites) {
    const std::string strTaskId = ctStringField(jsInput, "collection_task_id");
    const std::string strRecordId = ctStringField(jsInput, "record_id");
    const std::string strSupersedes = ctStringField(jsInput, "supersedes_record_id");
    if (!ctValidAttributionRecordId(strRecordId) ||
        (!strSupersedes.empty() && !ctValidAttributionRecordId(strSupersedes))) {
        return CtOutcome::failure("invalid_request", "record_id/supersedes_record_id 无效");
    }
    uint64_t u64Expected = 0;
    if (!ctJsonUnsigned(jsInput.value("expected_state_version", Json()), u64Expected) ||
        u64Expected == 0) {
        return CtOutcome::failure("invalid_request", "expected_state_version 必填");
    }
    const auto optState = ctReadState(ctx.m_meta, ctx.m_strProject, strTaskId);
    if (!optState.has_value()) {
        return CtOutcome::failure("not_found", "采集任务不存在",
                                  {{"collection_task_id", strTaskId}});
    }
    // 取消后固定的观察计数与信用不得再被归属审计/覆盖改变；迟到事实只保留回执。
    if (ctTaskStatusCancelled(*optState)) {
        return CtOutcome::failure("task_cancelled",
                                  "任务已取消，不能改变归属审计或信用覆盖",
                                  {{"status", ctStringField(*optState, "status")}});
    }
    CtCollections collections;
    if (!ctLoadCollections(ctx.m_meta, ctx.m_strProject, strTaskId, collections)) {
        return CtOutcome::failure("database_unavailable", "采集任务记录读取不完整");
    }
    CollectionAttributionSubjectIdentity subject;
    CtOutcome subjectOutcome = ctBuildAttributionSubject(
        ctx.m_meta, ctx.m_strProject, strTaskId, collections,
        jsInput.value("subject", Json()), subject);
    if (!subjectOutcome.m_bOk) return subjectOutcome;

    const CollectionAttributionReviewParse parsed =
        parseCollectionAttributionReview(jsInput.value("review", Json()));
    if (!parsed.m_bOk) {
        return CtOutcome::failure(parsed.m_strCode, parsed.m_strMessage);
    }
    const CollectionAttributionReview &review = parsed.m_review;
    // 同 record 身份的历史重放：先读 durable event，命中即返回首条结果，
    // 不再重新读取 QC/Blob/guards（这些可变证据现在可能已变化）。
    {
        Json jsReplayEvent;
        std::string strReplayCode;
        std::string strReplayMessage;
        const int nReplay = ctLookupAttributionEventReplay(
            ctx.m_meta, ctx.m_strProject, strTaskId, strRecordId, strSupersedes,
            subject, review, jsReplayEvent, strReplayCode, strReplayMessage);
        if (nReplay == 2) {
            return CtOutcome::failure(strReplayCode, strReplayMessage);
        }
        if (nReplay == 1) {
            return CtOutcome::success(
                {{"status", "replayed"},
                 {"affects_counts", false},
                 {"event", jsReplayEvent},
                 {"record_id", strRecordId},
                 {"content_sha256",
                  collectionAttributionContentDigest(subject, review)},
                 {"state_version", ctUnsignedField(*optState, "state_version")}});
        }
    }
    const Json jsCurrentTaskRef = ctTaskRef(*optState);
    if (!jsCurrentTaskRef.is_object()) {
        return CtOutcome::failure("invalid_state", "当前任务修订固定引用缺失");
    }
    const bool bResolve = review.m_eDecision == CollectionAttributionDecision::kResolve;
    if (!bResolve) {
        if (review.m_optResolvedTaskRef.has_value() ||
            review.m_optResolvedOrderRef.has_value() ||
            review.m_optCreditTaskRef.has_value()) {
            return CtOutcome::failure("invalid_request",
                                      "hold/no_credit 不接受 resolved/credit 引用");
        }
        // drop/recheck 不要求当前证据仍可读：只依赖已认证主体与持久化回执。
        CollectionVerifiedReceiptContext verifyContext;
        verifyContext.m_jsOriginalReported = Json(nullptr);
        verifyContext.m_strAuthenticatedProjectId = ctx.m_strProject;
        verifyContext.m_strAuthenticatedCollectionTaskId = strTaskId;
        verifyContext.m_strDecisionAt = ctx.m_strCreatedAt;
        const CollectionAttributionResult decision =
            evaluateVerifiedReceiptAttribution(verifyContext, review);
        if (!decision.accepted()) {
            return CtOutcome::failure(decision.m_strCode, decision.m_strMessage);
        }
        CollectionAttributionStageRequest request;
        request.m_strProjectId = ctx.m_strProject;
        request.m_strCollectionTaskId = strTaskId;
        request.m_strRecordId = strRecordId;
        request.m_strSupersedesRecordId = strSupersedes;
        request.m_strActor = ctx.m_strActor;
        request.m_strDecidedAt = ctx.m_strCreatedAt;
        request.m_subject = subject;
        request.m_review = review;
        request.m_decision = decision;
        request.m_jsOriginalReported =
            decision.m_jsDecisionEvent.value("original_reported", Json(nullptr));
        std::vector<MetaState::RawWrite> vAttributionWrites;
        const CollectionAttributionStageResult staged =
            stageCollectionAttributionDecision(ctx.m_meta, request, vAttributionWrites);
        if (staged.m_eOutcome == CollectionAttributionStageOutcome::kReplayed) {
            return CtOutcome::success(
                {{"status", "replayed"},
                 {"affects_counts", false},
                 {"event", staged.m_jsEvent},
                 {"record_id", staged.m_strRecordId},
                 {"content_sha256", staged.m_strContentSha256},
                 {"state_version", ctUnsignedField(*optState, "state_version")}});
        }
        if (staged.m_eOutcome != CollectionAttributionStageOutcome::kStored) {
            const std::string strCode = staged.m_strCode.empty()
                ? std::string("invalid_request")
                : staged.m_strCode;
            return CtOutcome::failure(strCode, staged.m_strMessage);
        }
        Json jsState = *optState;
        if (u64Expected != ctUnsignedField(jsState, "state_version")) {
            return CtOutcome::failure("version_conflict",
                                      "任务状态版本已变化，请重新读取",
                                      {{"current_state_version",
                                        ctUnsignedField(jsState, "state_version")}});
        }
        vWrites.insert(vWrites.end(), vAttributionWrites.begin(),
                       vAttributionWrites.end());
        // 撤销信号必须如实反映是否移除了既有 resolve credit，而不是永远 false。
        bool bDroppedPriorCredit = false;
        if (const auto optPriorOverlay = ctReadRecord(
                ctx.m_meta,
                ctAttributionOverlayKey(ctx.m_strProject, strTaskId,
                                        subject.m_strEpisodeId),
                "collection attribution overlay");
            optPriorOverlay.has_value()) {
            bDroppedPriorCredit =
                ctStringField(*optPriorOverlay, "status") == "resolved" &&
                ctExactFixedRef(optPriorOverlay->value("credit_task_ref", Json()),
                                jsCurrentTaskRef);
        }
        Json jsOverlay = {
            {"schema_version", 1},
            {"kind", "collection_attribution_credit_overlay"},
            {"project_id", ctx.m_strProject},
            {"collection_task_id", strTaskId},
            {"episode_id", subject.m_strEpisodeId},
            {"record_id", strRecordId},
            {"supersedes_record_id",
             strSupersedes.empty() ? Json(nullptr) : Json(strSupersedes)},
            {"status", review.m_eDecision == CollectionAttributionDecision::kNoCredit
                           ? "no_credit"
                           : "hold"},
            {"decision", detail::decisionCode(review.m_eDecision)},
            {"affects_counts", bDroppedPriorCredit},
            {"credit_task_ref", nullptr},
            {"resolved_task_ref", nullptr},
            {"resolved_order_ref", nullptr},
            {"actual", nullptr},
            {"guards", nullptr},
            {"source_group_id", nullptr},
            {"collection_batch_id", nullptr},
            {"decision_reason", review.m_strReason},
            {"actor", ctx.m_strActor},
            {"decided_at", ctx.m_strCreatedAt},
            {"content_sha256", staged.m_strContentSha256}};
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(),
            ctAttributionOverlayKey(ctx.m_strProject, strTaskId,
                                    subject.m_strEpisodeId),
            dumpJson(jsOverlay)));
        // no_credit/hold 会替换同一 Episode 的旧 resolve，必须同步重算状态投影，
        // 让已撤销的 credit 立即从当前修订计数中消失（历史记录不改写）。
        ctUpdateStateCountsForAttribution(ctx, jsState, collections, jsOverlay);
        jsState["updated_at"] = ctx.m_strCreatedAt;
        jsState["state_version"] = ctUnsignedField(jsState, "state_version") + 1;
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(), ctStateKey(ctx.m_strProject, strTaskId),
            dumpJson(jsState)));
        ctAppendAudit(vWrites, ctx, strTaskId,
                      {{"record_id", strRecordId},
                       {"supersedes_record_id", strSupersedes},
                       {"episode_id", subject.m_strEpisodeId},
                       {"decision", detail::decisionCode(review.m_eDecision)},
                       {"affects_counts", bDroppedPriorCredit},
                       {"reason", review.m_strReason},
                       {"content_sha256", staged.m_strContentSha256},
                       {"state_version", ctUnsignedField(jsState, "state_version")}},
                      "|attribution-v2|" + strRecordId);
        return CtOutcome::success(
            {{"status", "stored"},
             {"affects_counts", bDroppedPriorCredit},
             {"event", staged.m_jsEvent},
             {"overlay", jsOverlay},
             {"record_id", staged.m_strRecordId},
             {"content_sha256", staged.m_strContentSha256},
             {"state_version", ctUnsignedField(jsState, "state_version")}});
    }
    if (!review.m_optResolvedTaskRef.has_value() ||
        !review.m_optResolvedOrderRef.has_value() ||
        !review.m_optCreditTaskRef.has_value()) {
        return CtOutcome::failure(
            "attribution_resolve_not_enabled",
            "resolve 必须给出 resolved_task_ref/resolved_order_ref/credit_task_ref");
    }
    const bool bVerifiedReceiptSubject =
        subject.m_eKind == CollectionAttributionSubjectKind::kReceiptItem;
    CtAttributionSubjectEvidence evidence;
    CtOutcome evidenceOutcome = ctResolveAttributionSubjectEvidence(
        ctx.m_meta, ctx.m_strProject, strTaskId, collections, subject, evidence);
    if (!evidenceOutcome.m_bOk) return evidenceOutcome;

    // 登记 Episode 的 reported 引用直接来自不可变登记行，必须与 resolved 精确一致；
    // receipt_item 允许交接/回执元数据错误或缺失，改由已核验证据 pin 建立绑定。
    if (!bVerifiedReceiptSubject) {
        // 自然模型：resolved 固定为原始执行任务/执行单（历史不可改写），credit 固定为
        // 当前生效修订（纯等效转移）。不再要求 resolved=当前修订。
        if (!ctExactFixedRef(ctAttributionTaskRefJson(*review.m_optResolvedTaskRef),
                             evidence.m_jsReportedTaskRef)) {
            return CtOutcome::failure(
                "attribution_resolve_not_enabled",
                "resolved_task_ref 必须等于原始执行任务修订");
        }
        if (!ctExactFixedRef(ctAttributionOrderRefJson(*review.m_optResolvedOrderRef),
                             evidence.m_jsReportedOrderRef)) {
            return CtOutcome::failure(
                "attribution_resolve_not_enabled",
                "resolved_order_ref 必须等于原始执行单");
        }
    }
    // credit 目标对两种 subject 都必须是当前生效修订：receipt 可以纠正错误的上报
    // 任务/执行单，但不能把 credit 记到历史或已丢弃的版本上。
    if (!ctExactFixedRef(ctAttributionTaskRefJson(*review.m_optCreditTaskRef),
                         jsCurrentTaskRef)) {
        return CtOutcome::failure(
            "attribution_resolve_not_enabled",
            "credit_task_ref 必须等于当前生效修订引用");
    }

    const Json jsPrepared = jsInput.value("prepared", Json::object());
    const Json jsRecord = ctObjectField(jsPrepared, "record");
    const Json jsGuards = ctObjectField(jsPrepared, "guards");
    if (jsRecord.empty() || !ctGuardsComplete(jsGuards) || !ctx.m_fnGuard ||
        !ctx.m_fnGuard(ctx.m_strProject, jsGuards)) {
        return CtOutcome::failure("evidence_changed", "归属证据守卫不完整或已变化");
    }
    // prepare 200 不等于可记 credit：必须是 saved + delivered + 当前质检 qualified。
    if (!ctAttributionRecordCreditable(jsRecord)) {
        return CtOutcome::failure(
            "evidence_not_qualified",
            "归属证据未交付或当前未通过质检，不能生成 resolved credit",
            {{"episode_id", ctStringField(jsRecord, "episode_id")},
             {"recording_status", ctStringField(jsRecord, "recording_status")},
             {"delivered", ctBoolField(jsRecord, "delivered")},
             {"qualification", ctStringField(jsRecord, "qualification")}});
    }
    if (!ctSameFixedArtifact(ctObjectField(jsRecord, "artifact"),
                             evidence.m_jsEvidenceArtifact) ||
        ctStringField(jsRecord, "episode_id") != subject.m_strEpisodeId ||
        (!bVerifiedReceiptSubject &&
         (!ctExactFixedRef(jsRecord.value("collection_task_ref", Json()),
                           evidence.m_jsReportedTaskRef) ||
          !ctExactFixedRef(jsRecord.value("execution_order_ref", Json()),
                           evidence.m_jsReportedOrderRef)))) {
        return CtOutcome::failure("reference_mismatch",
                                  "已准备归属证据与主体/固定引用不一致");
    }

    CollectionAttributionActualFacts actual;
    actual.m_strEpisodeId = ctStringField(jsRecord, "episode_id");
    actual.m_strSourceGroupId = ctStringField(jsRecord, "source_group_id");
    actual.m_artifact.m_strPackageId =
        ctStringField(evidence.m_jsEvidenceArtifact, "package_id");
    actual.m_artifact.m_u64Version =
        ctUnsignedField(evidence.m_jsEvidenceArtifact, "version");
    actual.m_artifact.m_strManifestDigest =
        ctStringField(evidence.m_jsEvidenceArtifact, "manifest_digest");
    actual.m_artifact.m_strPath = ctStringField(evidence.m_jsEvidenceArtifact, "path");
    actual.m_artifact.m_strSha256 =
        ctStringField(evidence.m_jsEvidenceArtifact, "sha256");
    actual.m_strTaskId = ctStringField(jsRecord, "task_id");
    actual.m_strSceneId = ctStringField(jsRecord, "scene_id");
    actual.m_strInstruction = ctStringField(jsRecord, "instruction");
    actual.m_strOperatorId = ctStringField(jsRecord, "operator_id");
    actual.m_strRobotId = ctStringField(jsRecord, "robot_id");
    actual.m_strStartedAt = ctStringField(jsRecord, "started_at");

    std::string strClaimOrderId = evidence.m_strOrderId;
    CollectionAttributionResult decision;
    if (bVerifiedReceiptSubject) {
        // receipt_item：以已核验证据自身的固定任务/执行单 pin 作为服务端支撑，不再
        // 采信交接/回执元数据；评审必须给出与证据 pin 精确一致的 resolved 引用。
        CollectionTaskFixedRef resolvedTaskRef;
        CollectionOrderFixedRef resolvedOrderRef;
        if (!ctAttributionTaskRefFromJson(
                ctAttributionTaskRefJson(*review.m_optResolvedTaskRef), resolvedTaskRef) ||
            !ctAttributionOrderRefFromJson(
                ctAttributionOrderRefJson(*review.m_optResolvedOrderRef), resolvedOrderRef)) {
            return CtOutcome::failure("invalid_request", "resolved 固定引用形状非法");
        }
        const Json *pResolvedOrder = nullptr;
        for (const Json &jsOrder : collections.m_vOrders) {
            if (ctStringField(jsOrder, "execution_order_id") ==
                resolvedOrderRef.m_strExecutionOrderId) {
                pResolvedOrder = &jsOrder;
                break;
            }
        }
        if (pResolvedOrder == nullptr) {
            return CtOutcome::failure("resolved_unavailable",
                                      "resolved 执行单不在当前任务视图");
        }

        CollectionVerifiedReceiptContext verified;
        verified.m_strAuthenticatedProjectId = ctx.m_strProject;
        verified.m_strAuthenticatedCollectionTaskId = strTaskId;
        verified.m_optVerifiedActual = actual;
        verified.m_strDecisionAt = ctx.m_strCreatedAt;
        if (evidence.m_jsReportedTaskRef.is_object() &&
            evidence.m_jsReportedOrderRef.is_object()) {
            verified.m_jsOriginalReported = {
                {"collection_task_ref", evidence.m_jsReportedTaskRef},
                {"execution_order_ref", evidence.m_jsReportedOrderRef}};
        }
        const Json jsResolvedTaskRef =
            ctAttributionTaskRefJson(*review.m_optResolvedTaskRef);
        CollectionTaskAttributionScope resolvedScope;
        if (!ctBuildTaskAttributionScope(
                ctx.m_meta, *optState, jsResolvedTaskRef,
                ctExactFixedRef(jsResolvedTaskRef, jsCurrentTaskRef), resolvedScope)) {
            return CtOutcome::failure("invalid_state", "resolved 任务归属范围不可读");
        }
        verified.m_vTaskScopes.push_back(resolvedScope);
        CollectionOrderAttributionScope resolvedOrderScope;
        if (!ctBuildOrderAttributionScope(*optState, *pResolvedOrder,
                                          jsResolvedTaskRef, resolvedOrderScope)) {
            return CtOutcome::failure("reference_mismatch",
                                      "resolved 执行单范围不可读");
        }
        verified.m_vOrderScopes.push_back(resolvedOrderScope);
        if (review.m_optCreditTaskRef.has_value() &&
            !(*review.m_optCreditTaskRef == resolvedScope.m_ref)) {
            const Json jsCreditRef =
                ctAttributionTaskRefJson(*review.m_optCreditTaskRef);
            CollectionTaskAttributionScope creditScope;
            if (!ctBuildTaskAttributionScope(
                    ctx.m_meta, *optState, jsCreditRef,
                    ctExactFixedRef(jsCreditRef, jsCurrentTaskRef), creditScope)) {
                return CtOutcome::failure("credit_unavailable",
                                          "credit 任务归属范围不可读");
            }
            verified.m_vTaskScopes.push_back(creditScope);
        }
        CollectionAttributionSupportPin pin;
        pin.m_strEpisodeId = actual.m_strEpisodeId;
        pin.m_strSourceGroupId = actual.m_strSourceGroupId;
        if (!ctAttributionTaskRefFromJson(
                jsRecord.value("collection_task_ref", Json()), pin.m_taskRef) ||
            !ctAttributionOrderRefFromJson(
                jsRecord.value("execution_order_ref", Json()), pin.m_orderRef)) {
            return CtOutcome::failure(
                "reference_mismatch",
                "已核验证据缺少固定任务/执行单 pin，不能建立归属绑定");
        }
        pin.m_strEvidenceSha256 = actual.m_artifact.m_strSha256;
        pin.m_strVerifiedAt = ctx.m_strCreatedAt;
        verified.m_vSupportPins.push_back(pin);
        decision = evaluateVerifiedReceiptAttribution(verified, review);
        strClaimOrderId = resolvedOrderRef.m_strExecutionOrderId;
    } else {
        CollectionAttributionContext attribution;
        attribution.m_facts.m_reportedTaskRef.m_strCollectionTaskId =
            ctStringField(evidence.m_jsReportedTaskRef, "collection_task_id");
        attribution.m_facts.m_reportedTaskRef.m_u64Revision =
            ctUnsignedField(evidence.m_jsReportedTaskRef, "revision");
        attribution.m_facts.m_reportedTaskRef.m_strSha256 =
            ctStringField(evidence.m_jsReportedTaskRef, "sha256");
        attribution.m_facts.m_reportedOrderRef.m_strExecutionOrderId =
            ctStringField(evidence.m_jsReportedOrderRef, "execution_order_id");
        attribution.m_facts.m_reportedOrderRef.m_u64Revision =
            ctUnsignedField(evidence.m_jsReportedOrderRef, "revision");
        attribution.m_facts.m_reportedOrderRef.m_strSha256 =
            ctStringField(evidence.m_jsReportedOrderRef, "sha256");
        attribution.m_facts.m_actual = actual;
        attribution.m_facts.m_bOriginalAttributionPresent = true;
        attribution.m_facts.m_originalTaskRef = attribution.m_facts.m_reportedTaskRef;
        attribution.m_facts.m_originalOrderRef = attribution.m_facts.m_reportedOrderRef;
        attribution.m_strDecisionAt = ctx.m_strCreatedAt;

        if (!ctBuildTaskAttributionScope(ctx.m_meta, *optState,
                                         evidence.m_jsReportedTaskRef, false,
                                         attribution.m_reportedTask)) {
            return CtOutcome::failure("invalid_state", "reported 任务修订范围不可读");
        }
        const Json *pReportedOrder = nullptr;
        for (const Json &jsOrder : collections.m_vOrders) {
            if (ctStringField(jsOrder, "execution_order_id") == evidence.m_strOrderId) {
                pReportedOrder = &jsOrder;
                break;
            }
        }
        if (pReportedOrder == nullptr ||
            !ctBuildOrderAttributionScope(*optState, *pReportedOrder,
                                          evidence.m_jsReportedTaskRef,
                                          attribution.m_reportedOrder)) {
            return CtOutcome::failure("reference_mismatch",
                                      "reported 执行单固定范围不可读");
        }
        attribution.m_vTaskScopes.push_back(attribution.m_reportedTask);
        attribution.m_vOrderScopes.push_back(attribution.m_reportedOrder);
        if (bResolve) {
            CollectionTaskAttributionScope currentScope;
            if (!ctBuildTaskAttributionScope(ctx.m_meta, *optState, jsCurrentTaskRef,
                                             true, currentScope)) {
                return CtOutcome::failure("invalid_state", "当前修订归属范围不可读");
            }
            attribution.m_vTaskScopes.push_back(currentScope);
            if (!ctExactFixedRef(ctAttributionOrderRefJson(*review.m_optResolvedOrderRef),
                                 evidence.m_jsReportedOrderRef)) {
                return CtOutcome::failure(
                    "attribution_resolve_not_enabled",
                    "仅支持 resolved_order_ref=原实际执行单");
            }
        }
        decision = evaluateCollectionAttribution(attribution, review);
    }
    if (!decision.accepted()) {
        return CtOutcome::failure(decision.m_strCode, decision.m_strMessage);
    }

    CollectionAttributionStageRequest request;
    request.m_strProjectId = ctx.m_strProject;
    request.m_strCollectionTaskId = strTaskId;
    request.m_strRecordId = strRecordId;
    request.m_strSupersedesRecordId = strSupersedes;
    request.m_strActor = ctx.m_strActor;
    request.m_strDecidedAt = ctx.m_strCreatedAt;
    request.m_subject = subject;
    request.m_review = review;
    request.m_decision = decision;
    request.m_jsOriginalReported =
        decision.m_jsDecisionEvent.value("original_reported", Json(nullptr));
    if (bResolve) request.m_optActualSnapshot = actual;
    std::vector<MetaState::RawWrite> vAttributionWrites;
    const CollectionAttributionStageResult staged = stageCollectionAttributionDecision(
        ctx.m_meta, request, vAttributionWrites);
    if (staged.m_eOutcome == CollectionAttributionStageOutcome::kReplayed) {
        return CtOutcome::success(
            {{"status", "replayed"},
             {"affects_counts", false},
             {"event", staged.m_jsEvent},
             {"record_id", staged.m_strRecordId},
             {"content_sha256", staged.m_strContentSha256},
             {"state_version", ctUnsignedField(*optState, "state_version")}});
    }
    if (staged.m_eOutcome != CollectionAttributionStageOutcome::kStored) {
        const std::string strCode = staged.m_strCode.empty()
            ? std::string("invalid_request")
            : staged.m_strCode;
        return CtOutcome::failure(strCode, staged.m_strMessage);
    }
    Json jsState = *optState;
    if (u64Expected != ctUnsignedField(jsState, "state_version")) {
        return CtOutcome::failure("version_conflict", "任务状态版本已变化，请重新读取",
                                  {{"current_state_version",
                                    ctUnsignedField(jsState, "state_version")}});
    }
    vWrites.insert(vWrites.end(), vAttributionWrites.begin(), vAttributionWrites.end());
    Json jsOverlay = {
        {"schema_version", 1},
        {"kind", "collection_attribution_credit_overlay"},
        {"project_id", ctx.m_strProject},
        {"collection_task_id", strTaskId},
        {"episode_id", subject.m_strEpisodeId},
        {"record_id", strRecordId},
        {"supersedes_record_id",
         strSupersedes.empty() ? Json(nullptr) : Json(strSupersedes)},
        {"status", bResolve ? "resolved" : (review.m_eDecision ==
                                                CollectionAttributionDecision::kNoCredit
                                            ? "no_credit"
                                            : "hold")},
        {"decision", detail::decisionCode(review.m_eDecision)},
        {"affects_counts", bResolve ? true : false},
        {"credit_task_ref",
         review.m_optCreditTaskRef.has_value()
             ? ctAttributionTaskRefJson(*review.m_optCreditTaskRef)
             : Json(nullptr)},
        {"resolved_task_ref",
         review.m_optResolvedTaskRef.has_value()
             ? ctAttributionTaskRefJson(*review.m_optResolvedTaskRef)
             : Json(nullptr)},
        {"resolved_order_ref",
         review.m_optResolvedOrderRef.has_value()
             ? ctAttributionOrderRefJson(*review.m_optResolvedOrderRef)
             : Json(nullptr)},
        {"actual",
         bResolve ? Json({{"episode_id", actual.m_strEpisodeId},
                          {"source_group_id", actual.m_strSourceGroupId},
                          {"artifact", evidence.m_jsEvidenceArtifact},
                          {"task_id", actual.m_strTaskId},
                          {"scene_id", actual.m_strSceneId},
                          {"instruction", actual.m_strInstruction},
                          {"operator_id", actual.m_strOperatorId},
                          {"robot_id", actual.m_strRobotId},
                          {"started_at", actual.m_strStartedAt},
                          {"collection_batch_id",
                           ctStringField(jsRecord, "collection_batch_id")}})
                    : Json(nullptr)},
        {"guards", bResolve ? jsGuards : Json(nullptr)},
        {"source_group_id",
         bResolve ? Json(actual.m_strSourceGroupId) : Json(nullptr)},
        {"collection_batch_id",
         bResolve ? Json(ctStringField(jsRecord, "collection_batch_id"))
                  : Json(nullptr)},
        {"decision_reason", review.m_strReason},
        {"actor", ctx.m_strActor},
        {"decided_at", ctx.m_strCreatedAt},
        {"content_sha256", staged.m_strContentSha256}};
    if (bResolve) {
        // 迟到的回流尚未登记：在写 overlay 的同一批内原子预留 episode/source 占用，
        // 归属记录为实际旧执行单；原始资产与历史 Episode 保持不变。
        CtOutcome claimOutcome = ctVerifyOrReserveAttributionClaims(
            ctx, strTaskId, subject.m_strEpisodeId, actual.m_strSourceGroupId,
            strClaimOrderId, vWrites);
        if (!claimOutcome.m_bOk) return claimOutcome;
    }
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(),
        ctAttributionOverlayKey(ctx.m_strProject, strTaskId, subject.m_strEpisodeId),
        dumpJson(jsOverlay)));
    ctUpdateStateCountsForAttribution(ctx, jsState, collections, jsOverlay);
    jsState["updated_at"] = ctx.m_strCreatedAt;
    jsState["state_version"] = ctUnsignedField(jsState, "state_version") + 1;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctStateKey(ctx.m_strProject, strTaskId), dumpJson(jsState)));
    ctAppendAudit(vWrites, ctx, strTaskId,
                  {{"record_id", strRecordId},
                   {"supersedes_record_id", strSupersedes},
                   {"episode_id", subject.m_strEpisodeId},
                   {"decision", detail::decisionCode(review.m_eDecision)},
                   {"affects_counts", true},
                   {"reason", review.m_strReason},
                   {"content_sha256", staged.m_strContentSha256},
                   {"state_version", ctUnsignedField(jsState, "state_version")}},
                  "|attribution-v2|" + strRecordId);
    return CtOutcome::success(
        {{"status", "stored"},
         {"affects_counts", bResolve},
         {"event", staged.m_jsEvent},
         {"overlay", jsOverlay},
         {"record_id", staged.m_strRecordId},
         {"content_sha256", staged.m_strContentSha256},
         {"state_version", ctUnsignedField(jsState, "state_version")}});
}

// 把一组「已覆盖全部 episode」的观察应用到内存记录；失败时不产生写入。
CtOutcome ctApplyObservations(CtContext &ctx, Json &jsState, CtCollections &collections,
                              const Json &jsInput, bool bRequireAllVerified,
                              std::vector<MetaState::RawWrite> *pWrites) {
    const std::string strTaskId = ctStringField(jsState, "collection_task_id");
    const Json jsEpisodeIds = jsInput.value("episode_ids", Json());
    if (!jsEpisodeIds.is_array() ||
        jsEpisodeIds.size() != collections.m_vEpisodes.size()) {
        return CtOutcome::failure("version_conflict", "Episode 集合已变化，请重新读取");
    }
    std::set<std::string> setExpected;
    for (const Json &jsId : jsEpisodeIds) {
        if (!jsId.is_string()) {
            return CtOutcome::failure("invalid_request", "episode_ids 必须是字符串数组");
        }
        if (!setExpected.insert(jsId.get<std::string>()).second) {
            return CtOutcome::failure("invalid_request", "episode_ids 重复");
        }
    }
    std::map<std::string, std::size_t> mapIndex;
    for (std::size_t nIndex = 0; nIndex < collections.m_vEpisodes.size(); ++nIndex) {
        mapIndex[ctStringField(collections.m_vEpisodes[nIndex], "episode_id")] = nIndex;
    }
    if (mapIndex.size() != setExpected.size()) {
        return CtOutcome::failure("version_conflict", "Episode 集合已变化，请重新读取");
    }
    for (const std::string &strId : setExpected) {
        if (!mapIndex.contains(strId)) {
            return CtOutcome::failure("version_conflict", "Episode 集合已变化，请重新读取");
        }
    }
    std::set<std::string> setSeen;
    // 同一批命令内尚未落盘的 source 占用不可见；必须在内存里按 source -> episode
    // 去重，避免两条「不可用 -> 已交付」在同一 refresh/close 中重复计分。
    std::map<std::string, std::string> mapBatchSource;
    const auto fnFindOrder = [&](const std::string &strOrderId) -> const Json * {
        for (const Json &jsOrder : collections.m_vOrders) {
            if (ctStringField(jsOrder, "execution_order_id") == strOrderId) return &jsOrder;
        }
        return nullptr;
    };
    const auto fnApplyOne = [&](const Json &jsObservation, Json &jsTarget) -> CtOutcome {
        const std::string strEpisodeId = ctStringField(jsObservation, "episode_id");
        std::string strReason;
        if (!ctStableFactsMatch(jsObservation, jsTarget, strReason)) {
            return CtOutcome::failure(
                "reference_mismatch", "重新核验的 Episode 稳定事实已变化：" + strReason,
                {{"episode_id", strEpisodeId}});
        }
        if (!ctSameFixedArtifact(jsObservation.value("artifact", Json::object()),
                                 jsTarget.value("artifact", Json::object()))) {
            return CtOutcome::failure("reference_mismatch",
                                      "重新核验的 Episode 固定引用已变化",
                                      {{"episode_id", strEpisodeId}});
        }
        const bool bWasDelivered = ctBoolField(jsTarget, "delivered");
        const bool bDelivered = ctBoolField(jsObservation, "delivered");
        const std::string strSourceGroupId = ctStringField(jsObservation, "source_group_id");
        if (bDelivered && !strSourceGroupId.empty()) {
            const auto iterBatch = mapBatchSource.find(strSourceGroupId);
            if (iterBatch != mapBatchSource.end() && iterBatch->second != strEpisodeId) {
                return CtOutcome::failure(
                    "duplicate_source", "同一原始数据在同一批核验中被多个 Episode 占用",
                    {{"episode_id", strEpisodeId}, {"source_group_id", strSourceGroupId}});
            }
            mapBatchSource[strSourceGroupId] = strEpisodeId;
        }
        if (bDelivered && !bWasDelivered && !strSourceGroupId.empty()) {
            const auto optClaim = ctReadRecord(
                ctx.m_meta, ctSourceClaimKey(ctx.m_strProject, strSourceGroupId),
                "collection source claim");
            if (optClaim.has_value() &&
                (ctStringField(*optClaim, "collection_task_id") != strTaskId ||
                 ctStringField(*optClaim, "episode_id") != strEpisodeId)) {
                return CtOutcome::failure(
                    "duplicate_source", "同一原始数据已被其他 Episode 占用",
                    {{"episode_id", strEpisodeId}, {"source_group_id", strSourceGroupId}});
            }
            if (!optClaim.has_value() && pWrites != nullptr) {
                pWrites->push_back(MetaState::rawPut(
                    MetaState::cfMeta(),
                    ctSourceClaimKey(ctx.m_strProject, strSourceGroupId),
                    dumpJson({{"project_id", ctx.m_strProject},
                              {"collection_task_id", strTaskId},
                              {"execution_order_id",
                               ctStringField(jsTarget, "execution_order_id")},
                              {"episode_id", strEpisodeId},
                              {"source_group_id", strSourceGroupId},
                              {"created_at", ctx.m_strCreatedAt}})));
            }
        }
        jsTarget["delivered"] = jsObservation["delivered"];
        jsTarget["qualification"] = jsObservation["qualification"];
        jsTarget["reason_codes"] = jsObservation["reason_codes"];
        jsTarget["artifact"] = jsObservation["artifact"];
        jsTarget["guards"] = jsObservation["guards"];
        jsTarget["observed_at"] = jsObservation["observed_at"];
        jsTarget["last_observation_attempt_at"] =
            jsObservation["last_observation_attempt_at"];
        jsTarget["observation_status"] = "verified";
        jsTarget["observation_error"] = Json(nullptr);
        if (jsObservation.contains("source_group_id")) {
            jsTarget["source_group_id"] = jsObservation["source_group_id"];
        }
        jsTarget["updated_at"] = ctx.m_strCreatedAt;
        return CtOutcome::success(Json::object());
    };
    const Json jsObservations = jsInput.value("observations", Json::array());
    if (!jsObservations.is_array()) {
        return CtOutcome::failure("invalid_request", "observations 必须是数组");
    }
    for (const Json &jsObservation : jsObservations) {
        if (!jsObservation.is_object()) {
            return CtOutcome::failure("invalid_request", "observations 条目必须是对象");
        }
        const std::string strEpisodeId = ctStringField(jsObservation, "episode_id");
        const auto iterIndex = mapIndex.find(strEpisodeId);
        if (iterIndex == mapIndex.end() || !setSeen.insert(strEpisodeId).second) {
            return CtOutcome::failure("version_conflict", "Episode 集合已变化，请重新读取");
        }
        Json &jsTarget = collections.m_vEpisodes[iterIndex->second];
        const Json *pOrder = fnFindOrder(ctStringField(jsTarget, "execution_order_id"));
        if (pOrder == nullptr) {
            return CtOutcome::failure("invalid_state", "Episode 绑定的执行单不存在");
        }
        if (!ctGuardsComplete(jsObservation.value("guards", Json::object())) ||
            !ctx.m_fnGuard ||
            !ctx.m_fnGuard(ctx.m_strProject,
                           jsObservation.value("guards", Json::object()))) {
            return CtOutcome::failure("evidence_changed", "重新核验的证据守卫已变化",
                                      {{"episode_id", strEpisodeId}});
        }
        CtOutcome applied = fnApplyOne(jsObservation, jsTarget);
        if (!applied.m_bOk) return applied;
    }
    const Json jsUnavailable = jsInput.value("unavailable", Json::array());
    if (!jsUnavailable.is_array()) {
        return CtOutcome::failure("invalid_request", "unavailable 必须是数组");
    }
    if (bRequireAllVerified && !jsUnavailable.empty()) {
        return CtOutcome::failure("evidence_unavailable", "存在不可核验的 Episode，暂不能结项");
    }
    for (const Json &jsEntry : jsUnavailable) {
        if (!jsEntry.is_object()) {
            return CtOutcome::failure("invalid_request", "unavailable 条目必须是对象");
        }
        const std::string strEpisodeId = ctStringField(jsEntry, "episode_id");
        const auto iterIndex = mapIndex.find(strEpisodeId);
        if (iterIndex == mapIndex.end() || !setSeen.insert(strEpisodeId).second) {
            return CtOutcome::failure("version_conflict", "Episode 集合已变化，请重新读取");
        }
        Json &jsTarget = collections.m_vEpisodes[iterIndex->second];
        if (bRequireAllVerified) {
            return CtOutcome::failure("evidence_unavailable",
                                      "存在不可核验的 Episode，暂不能结项");
        }
        jsTarget["observation_status"] = "unavailable";
        jsTarget["last_observation_attempt_at"] = ctx.m_strCreatedAt;
        jsTarget["observation_error"] = jsEntry.value("reason", Json(nullptr));
        jsTarget["updated_at"] = ctx.m_strCreatedAt;
    }
    if (setSeen.size() != setExpected.size()) {
        return CtOutcome::failure("version_conflict", "Episode 集合已变化，请重新读取");
    }
    return CtOutcome::success(Json::object());
}

// ---- 复采额度结算（cv42） ----
//
// 结算只处理提案计划分配的采集任务：标记与当前承诺行必须逐字匹配 plan_ref/
// proposal_digest，任务状态版本由命令携带做 CAS。取消/缺额结项与承诺递减、审计、
// 幂等结果同批落盘，任一步失败都不留下部分释放。

enum class CtPendingReturnScan { kNone, kSome, kError };

CtPendingReturnScan ctScanPendingReturns(MetaState &meta, const std::string &strProject,
                                         const std::string &strTaskId) {
    std::vector<Json> vPending;
    if (!ctScanRecords(meta, ctReturnPendingPrefix(strProject, strTaskId),
                       "collection pending return", kCtMaxPendingReturns, vPending)) {
        return CtPendingReturnScan::kError;
    }
    bool bUnresolved = false;
    for (const Json &jsPending : vPending) {
        if (ctStringField(jsPending, "project_id") != strProject ||
            ctStringField(jsPending, "collection_task_id") != strTaskId) {
            return CtPendingReturnScan::kError;
        }
        const std::string strTransferId =
            ctStringField(jsPending, "transfer_id");
        if (!ctValidTransferId(strTransferId)) return CtPendingReturnScan::kError;
        // pending 键在提升后仍不可变保留；存在同 transfer_id 的最终回流回执时
        // 该声明已经提升，不再算未决证据。最终记录损坏按扫描失败处理。
        const auto optFinalRaw = meta.getGeneric(
            MetaState::cfMeta(), ctReturnInKey(strProject, strTransferId));
        if (!optFinalRaw.has_value()) {
            bUnresolved = true;
            continue;
        }
        try {
            const Json jsFinal = parseJsonStrict(*optFinalRaw,
                                                "collection return transfer");
            if (!jsFinal.is_object() ||
                ctStringField(jsFinal, "project_id") != strProject ||
                ctStringField(jsFinal, "transfer_id") != strTransferId ||
                ctStringField(jsFinal, "collection_task_id") != strTaskId) {
                return CtPendingReturnScan::kError;
            }
        } catch (const std::exception &) {
            return CtPendingReturnScan::kError;
        }
    }
    return bUnresolved ? CtPendingReturnScan::kSome : CtPendingReturnScan::kNone;
}

// cancelled 必须来自持久化 cancel-request + cancel-confirm 回执，不能只凭执行单
// 正文里的自由文本 status/disposition 释放额度。
bool ctOrderCancelConfirmationPersisted(MetaState &meta, const std::string &strProject,
                                        const std::string &strTaskId,
                                        const Json &jsOrder) {
    if (ctStringField(jsOrder, "status") != "cancelled" ||
        ctStringField(jsOrder, "disposition") != "cancel_confirmed") {
        return false;
    }
    const std::string strOrderId = ctStringField(jsOrder, "execution_order_id");
    const std::string strRequestId = ctStringField(jsOrder, "cancel_request_id");
    const std::string strRecordId = ctStringField(jsOrder, "cancel_record_id");
    if (!ctValidTransferId(strRequestId) || strRecordId.empty()) return false;
    const auto optState = ctReadCancelState(meta, strProject, strTaskId, strOrderId);
    if (!optState.has_value() || ctStringField(*optState, "status") != "confirmed" ||
        ctStringField(*optState, "request_id") != strRequestId ||
        ctStringField(*optState, "cancel_record_id") != strRecordId) {
        return false;
    }
    const auto optConfirm = ctReadCancelConfirm(meta, strProject, strTaskId, strOrderId,
                                                strRequestId);
    if (!optConfirm.has_value() ||
        ctStringField(*optConfirm, "cancel_record_id") != strRecordId) {
        return false;
    }
    return true;
}

bool ctOrderSafelySettled(MetaState &meta, const std::string &strProject,
                          const std::string &strTaskId, const Json &jsOrder) {
    const std::string strStatus = ctStringField(jsOrder, "status");
    const std::string strDisposition = ctStringField(jsOrder, "disposition");
    if (strStatus == "closed" && strDisposition == "reported_done") return true;
    if (strStatus == "cancelled") {
        return ctOrderCancelConfirmationPersisted(meta, strProject, strTaskId, jsOrder);
    }
    return false;
}

CtOutcome ctValidateSettlementOrders(MetaState &meta, const std::string &strProject,
                                     const std::string &strTaskId,
                                     const std::vector<Json> &vOrders) {
    for (const Json &jsOrder : vOrders) {
        if (ctOrderSafelySettled(meta, strProject, strTaskId, jsOrder)) continue;
        const std::string strStatus = ctStringField(jsOrder, "status");
        const std::string strDisposition = ctStringField(jsOrder, "disposition");
        if (strStatus == "cancelled") {
            return CtOutcome::failure(
                "invalid_state",
                "执行单取消尚未确认，必须先取得持久化 cancel-confirmed 回执",
                {{"execution_order_id",
                  ctStringField(jsOrder, "execution_order_id")},
                 {"status", strStatus},
                 {"disposition", strDisposition},
                 {"cancel_request_id",
                  jsOrder.value("cancel_request_id", Json(nullptr))}});
        }
        return CtOutcome::failure(
            "invalid_state", "仍有未安全结束的执行单，不能结算复采额度",
            {{"execution_order_id",
              ctStringField(jsOrder, "execution_order_id")},
             {"status", strStatus},
             {"disposition", strDisposition.empty() ? Json(nullptr)
                                                    : Json(strDisposition)}});
    }
    return CtOutcome::success(Json::object());
}

// 统一结项执行单检查（HTTP 预检与 Raft apply 共用）：
// - 缺额结算（bSettlement）与所有带 recollection_allocation 的复采任务均要求每条执行单
//   通过 ctOrderSafelySettled（reported_done 或持久化 cancel-confirmed）；
// - 非复采任务在严格生命周期模型下同时阻断 open+cancel_unconfirmed 与未确认 cancelled。
CtOutcome ctValidateCloseOrders(MetaState &meta, const std::string &strProject,
                                 const std::string &strTaskId, const Json &jsState,
                                 const std::vector<Json> &vOrders, bool bSettlement,
                                 bool bLifecycleStrict,
                                 bool bStrictRecollectionClose) {
    if (bSettlement ||
        (bStrictRecollectionClose && jsState.contains("recollection_allocation"))) {
        return ctValidateSettlementOrders(meta, strProject, strTaskId, vOrders);
    }
    const std::set<std::string> setSupersededOrders = ctSupersededOrderIds(vOrders);
    for (const Json &jsOrder : vOrders) {
        const std::string strOrderId = ctStringField(jsOrder, "execution_order_id");
        const std::string strStatus = ctStringField(jsOrder, "status");
        const std::string strDisposition = ctStringField(jsOrder, "disposition");
        // 没有登记任何处置的 open 单一律阻止结项，历史旧单也不能被静默忽略。
        if (strStatus == "open" && strDisposition.empty()) {
            return CtOutcome::failure(
                "invalid_state", "仍有未处置的执行单（含历史/被替换的旧单）",
                {{"execution_order_id", strOrderId},
                 {"order_revision", ctOrderRevision(jsOrder)},
                 {"superseded", setSupersededOrders.contains(strOrderId)}});
        }
        // 严格生命周期下，cancel_unconfirmed 不管落在 open 还是 cancelled 上都不得充当已停止。
        if (bLifecycleStrict &&
            ((strStatus == "open" && strDisposition != "reported_done") ||
             (strStatus == "cancelled" && strDisposition != "cancel_confirmed"))) {
            return CtOutcome::failure(
                "invalid_state", "执行单取消尚未确认，需使用 cancel-confirm 回执",
                {{"execution_order_id", strOrderId},
                 {"order_revision", ctOrderRevision(jsOrder)},
                 {"superseded", setSupersededOrders.contains(strOrderId)},
                 {"disposition", strDisposition}});
        }
    }
    return CtOutcome::success(Json::object());
}

// 逐字核对任务不可变标记与当前承诺行；不要求计划仍为 confirmed/cancelled 的特定
// 状态，但任何缺失、损坏或不同版本都失败关闭。
CtOutcome ctLoadSettlementAllocation(MetaState &meta, const std::string &strProject,
                                     const Json &jsState, Json &jsMarker,
                                     Json &jsCommitment) {
    jsMarker = Json::object();
    jsCommitment = Json(nullptr);
    if (!jsState.contains("recollection_allocation")) {
        return ctRecollectionConflict("任务没有复采额度分配");
    }
    jsMarker = jsState["recollection_allocation"];
    if (!ctValidRecollectionMarker(jsMarker)) {
        return ctRecollectionConflict("任务复采额度标记损坏");
    }
    const std::string strTaskId = ctStringField(jsState, "task_id");
    const std::string strSceneId = ctStringField(jsState, "scene_id");
    Json jsRow;
    if (!readRecollectionCommitment(meta, strProject, strTaskId, strSceneId, jsRow)) {
        return ctRecollectionConflict("复采承诺记录不可读");
    }
    if (jsRow.is_null()) {
        return ctRecollectionConflict("任务标记的复采承诺记录缺失");
    }
    if (ctStringField(jsRow, "project_id") != strProject ||
        ctStringField(jsRow, "task_id") != strTaskId ||
        ctStringField(jsRow, "scene_id") != strSceneId ||
        !ctExactFixedRef(ctObjectField(jsRow, "plan_ref"),
                         ctObjectField(jsMarker, "plan_ref")) ||
        ctStringField(jsRow, "proposal_digest") !=
            ctStringField(jsMarker, "proposal_digest") ||
        ctUnsignedField(jsMarker, "target_count") >
            ctUnsignedField(jsRow, "allocated_count")) {
        return ctRecollectionConflict("任务复采额度与当前承诺不一致");
    }
    jsCommitment = std::move(jsRow);
    return CtOutcome::success(Json::object());
}

Json ctSettlementReleaseWrite(const std::string &strProject, const Json &jsCommitment,
                              uint64_t u64Release) {
    Json jsRow = jsCommitment;
    jsRow["allocated_count"] =
        ctUnsignedField(jsCommitment, "allocated_count") - u64Release;
    return {{"row", std::move(jsRow)},
            {"key", recollectionCommitmentKey(strProject,
                                              ctStringField(jsCommitment, "task_id"),
                                              ctStringField(jsCommitment, "scene_id"))}};
}

Json ctBuildSettlementRecord(const CtContext &ctx, const Json &jsState,
                             const Json &jsMarker, const std::string &strMode,
                             uint64_t u64Qualified, uint64_t u64Released,
                             const Json &jsClosure = Json::object()) {
    Json jsSettlement = {
        {"schema_version", 1},
        {"kind", "recollection_settlement"},
        {"project_id", ctx.m_strProject},
        {"collection_task_id", ctStringField(jsState, "collection_task_id")},
        {"plan_ref", jsMarker.value("plan_ref", Json::object())},
        {"proposal_digest", ctStringField(jsMarker, "proposal_digest")},
        {"target_count", ctUnsignedField(jsMarker, "target_count")},
        {"qualified_count", u64Qualified},
        {"released_count", u64Released},
        {"mode", strMode},
        {"created_at", ctx.m_strCreatedAt},
        {"created_by", ctx.m_strActor},
        {"state_version", ctUnsignedField(jsState, "state_version")}};
    if (!jsClosure.empty()) {
        jsSettlement["closure_id"] = ctStringField(jsClosure, "closure_id");
        jsSettlement["closure_seq"] = ctUnsignedField(jsClosure, "closure_seq");
    }
    return jsSettlement;
}

bool ctSettlementRecordValid(const Json &jsState, const Json &jsMarker,
                             const std::string &strProject,
                             std::string &strModeOut, uint64_t &u64ReleasedOut) {
    strModeOut.clear();
    u64ReleasedOut = 0;
    const auto iterSettlement = jsState.find("recollection_settlement");
    if (iterSettlement == jsState.end()) return true;
    if (!iterSettlement->is_object()) return false;
    const Json &jsSettlement = *iterSettlement;
    uint64_t u64Released = 0;
    if (ctUnsignedField(jsSettlement, "schema_version") != 1 ||
        ctStringField(jsSettlement, "kind") != "recollection_settlement" ||
        ctStringField(jsSettlement, "project_id") != strProject ||
        ctStringField(jsSettlement, "collection_task_id") !=
            ctStringField(jsState, "collection_task_id") ||
        !ctExactFixedRef(ctObjectField(jsSettlement, "plan_ref"),
                         ctObjectField(jsMarker, "plan_ref")) ||
        ctStringField(jsSettlement, "proposal_digest") !=
            ctStringField(jsMarker, "proposal_digest") ||
        ctUnsignedField(jsSettlement, "target_count") !=
            ctUnsignedField(jsMarker, "target_count") ||
        !ctJsonUnsigned(jsSettlement.value("released_count", Json()), u64Released) ||
        u64Released > ctUnsignedField(jsMarker, "target_count")) {
        return false;
    }
    const std::string strMode = ctStringField(jsSettlement, "mode");
    if (strMode != "cancel" && strMode != "partial_close" &&
        strMode != "full_close") {
        return false;
    }
    strModeOut = strMode;
    u64ReleasedOut = u64Released;
    return true;
}

CtOutcome ctHandleRefresh(CtContext &ctx, const Json &jsInput,
                          std::vector<MetaState::RawWrite> &vWrites) {
    Json jsState;
    CtCollections collections;
    CtOutcome loaded = ctLoadStateForWrite(ctx, jsInput, jsState, collections);
    if (!loaded.m_bOk) return loaded;
    if (ctStringField(jsState, "status") == "draft") {
        return CtOutcome::failure("invalid_state", "草稿任务没有可核验的证据");
    }
    // 取消后已固定的观察计数与信用不得被重算刷新改变；迟到事实只保留回执。
    if (ctTaskStatusCancelled(jsState)) {
        return CtOutcome::failure("task_cancelled",
                                  "任务已取消，不能刷新已固定的观察计数");
    }
    if (ctx.m_bV2) {
        // 修订作用域刷新：只复核当前修订的 Episode/执行单；旧修订历史保持原样。
        CtCollections active =
            ctFilterCollectionsForRevision(collections, ctx.m_u64ActiveRevision);
        CtOutcome applied =
            ctApplyObservations(ctx, jsState, active, jsInput, false, &vWrites);
        if (!applied.m_bOk) return applied;
        const std::string strTaskId = ctStringField(jsState, "collection_task_id");
        // 覆盖行必须由 Leader 在提交前重新 prepare 固定 raw/provenance/control/
        // derived 字节；apply 只校验这些确定性复核记录与守卫，不做 Blob I/O。
        std::vector<Json> vOverlays;
        if (!ctLoadAttributionOverlays(ctx.m_meta, ctx.m_strProject, strTaskId,
                                       vOverlays)) {
            return CtOutcome::failure("database_unavailable",
                                      "归属覆盖行读取不完整");
        }
        CtOverlayRecheckMap mapRechecks;
        CtOutcome parsedRechecks = ctParseOverlayRechecks(
            jsInput.value("attribution_overlay_rechecks", Json()), mapRechecks);
        if (!parsedRechecks.m_bOk) return parsedRechecks;
        const Json jsTaskRef =
            ctx.m_jsActiveRevisionBody.value("ref", Json());
        CtOutcome validatedRechecks = ctValidateOverlayRechecksAgainstOverlays(
            mapRechecks, vOverlays, jsTaskRef, ctx.m_strProject, ctx.m_fnGuard,
            false);
        if (!validatedRechecks.m_bOk) return validatedRechecks;
        const CtOverlayRecheckMap *pRechecks =
            mapRechecks.empty() ? nullptr : &mapRechecks;
        const Json jsCounts =
            ctComputeCountsForContext(ctx, jsState, active, pRechecks);
        jsState["qualified_count"] = ctUnsignedField(jsCounts, "qualified_count");
        jsState["target_met"] = ctUnsignedField(jsCounts, "qualified_count") >=
                                        ctUnsignedField(jsCounts, "target_count")
                                    ? uint64_t{1}
                                    : uint64_t{0};
        jsState["last_full_observed_at"] = ctx.m_strCreatedAt;
        jsState["observation_complete"] = jsInput.value("unavailable", Json::array()).empty();
        jsState["observation_status"] =
            jsInput.value("unavailable", Json::array()).empty() ? Json("complete")
                                                                : Json("partial");
        jsState["updated_at"] = ctx.m_strCreatedAt;
        jsState["state_version"] = ctUnsignedField(jsState, "state_version") + 1;
        for (const Json &jsEpisode : active.m_vEpisodes) {
            vWrites.push_back(MetaState::rawPut(
                MetaState::cfMeta(),
                ctEpisodeKey(ctx.m_strProject, strTaskId,
                             ctStringField(jsEpisode, "episode_id")),
                dumpJson(jsEpisode)));
        }
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(), ctStateKey(ctx.m_strProject, strTaskId), dumpJson(jsState)));
        ctAppendAudit(vWrites, ctx, strTaskId,
                      {{"counts", jsCounts},
                       {"revision", ctx.m_u64ActiveRevision},
                       {"attribution_rechecks", static_cast<uint64_t>(
                                                    mapRechecks.size())},
                       {"observation_complete",
                        jsState.value("observation_complete", Json(nullptr))},
                       {"state_version", ctUnsignedField(jsState, "state_version")}});
        return CtOutcome::success(ctBuildDetailWithOverlays(
            ctx.m_meta, jsState, active, ctx.m_u64ActiveRevision,
            ctx.m_jsActiveRevisionBody, "active",
            jsState.value("confirmed_at", Json(nullptr)), ctx.m_fnGuard, pRechecks));
    }
    CtOutcome applied =
        ctApplyObservations(ctx, jsState, collections, jsInput, false, &vWrites);
    if (!applied.m_bOk) return applied;
    const std::string strTaskId = ctStringField(jsState, "collection_task_id");
    const Json jsCounts = ctComputeCounts(jsState, collections.m_vOrders,
                                          collections.m_vEpisodes);
    jsState["qualified_count"] = ctUnsignedField(jsCounts, "qualified_count");
    jsState["target_met"] = ctUnsignedField(jsCounts, "qualified_count") >=
                                    ctUnsignedField(jsState, "target_count")
                                ? uint64_t{1}
                                : uint64_t{0};
    jsState["last_full_observed_at"] = ctx.m_strCreatedAt;
    jsState["observation_complete"] = jsInput.value("unavailable", Json::array()).empty();
    jsState["observation_status"] =
        jsInput.value("unavailable", Json::array()).empty() ? Json("complete") : Json("partial");
    jsState["updated_at"] = ctx.m_strCreatedAt;
    jsState["state_version"] = ctUnsignedField(jsState, "state_version") + 1;
    for (const Json &jsEpisode : collections.m_vEpisodes) {
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(),
            ctEpisodeKey(ctx.m_strProject, strTaskId,
                         ctStringField(jsEpisode, "episode_id")),
            dumpJson(jsEpisode)));
    }
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctStateKey(ctx.m_strProject, strTaskId), dumpJson(jsState)));
    ctAppendAudit(vWrites, ctx, strTaskId,
                  {{"counts", jsCounts},
                   {"observation_complete",
                    jsState.value("observation_complete", Json(nullptr))},
                   {"state_version", ctUnsignedField(jsState, "state_version")}});
    return CtOutcome::success(ctBuildDetailForContext(ctx, jsState, collections));
}

CtOutcome ctHandleClose(CtContext &ctx, const Json &jsInput,
                        std::vector<MetaState::RawWrite> &vWrites) {
    Json jsState;
    CtCollections collections;
    CtOutcome loaded = ctLoadStateForWrite(ctx, jsInput, jsState, collections);
    if (!loaded.m_bOk) return loaded;
    if (!ctTaskAcceptsDeliveryFacts(jsState)) {
        return CtOutcome::failure("invalid_state",
                                  "只有进行中或待验收的任务可以结项");
    }
    const bool bSettlement = ctx.m_bRecollectionSettlement;
    Json jsSettlementMarker;
    Json jsSettlementCommitment;
    uint64_t u64SettlementRelease = 0;
    if (bSettlement) {
        if (!ctBoolField(jsInput, "accept_shortfall")) {
            return CtOutcome::failure(
                "invalid_request", "复采缺额结项必须显式 accept_shortfall=true");
        }
        if (jsState.contains("recollection_settlement")) {
            return ctRecollectionConflict("任务复采额度已经结算，不能重复释放");
        }
        CtOutcome allocation = ctLoadSettlementAllocation(
            ctx.m_meta, ctx.m_strProject, jsState, jsSettlementMarker,
            jsSettlementCommitment);
        if (!allocation.m_bOk) return allocation;
        const CtPendingReturnScan ePending =
            ctScanPendingReturns(ctx.m_meta, ctx.m_strProject,
                                 ctStringField(jsState, "collection_task_id"));
        if (ePending == CtPendingReturnScan::kError) {
            return CtOutcome::failure("database_unavailable",
                                      "pending 回流记录不可读");
        }
        if (ePending == CtPendingReturnScan::kSome) {
            return CtOutcome::failure(
                "invalid_state", "存在尚未提升的 pending_reference 回流，不能结算");
        }
    }
    CtCollections activeCollections;
    CtCollections &activeRef = ctx.m_bV2 ? activeCollections : collections;
    if (ctx.m_bV2) {
        activeCollections = ctFilterCollectionsForRevision(collections,
                                                            ctx.m_u64ActiveRevision);
    }
    if (collections.m_vOrders.empty()) {
        return CtOutcome::failure("invalid_state", "任务没有执行单，不能结项");
    }
    // 结项闸门覆盖全部修订（含被替换/历史旧单），而不是只看当前修订；旧单必须用
    // 既有 dispose/cancel 工作流显式登记结束或确认取消，避免历史任务死锁。
    const bool bLifecycleStrict =
        ctx.m_bV2 || ctUnsignedField(jsState, "order_lifecycle_model") >= 2;
    CtOutcome orders = ctValidateCloseOrders(
        ctx.m_meta, ctx.m_strProject, ctStringField(jsState, "collection_task_id"),
        jsState, collections.m_vOrders, bSettlement, bLifecycleStrict,
        ctx.m_bStrictRecollectionClose);
    if (!orders.m_bOk) return orders;
    if (collections.m_vClosures.size() >= kCtMaxClosures) {
        return CtOutcome::failure("capacity_exceeded", "结项记录数量超过上限");
    }
    const std::string strReason = ctStringField(jsInput, "reason");
    if (!ctValidText(strReason, kCtMaxReasonBytes, true)) {
        return CtOutcome::failure("invalid_request", "结项原因必填");
    }
    CtOutcome applied =
        ctApplyObservations(ctx, jsState, activeRef, jsInput, true, &vWrites);
    if (!applied.m_bOk) return applied;
    const std::string strTaskId = ctStringField(jsState, "collection_task_id");
    const uint64_t u64EffectiveRevision = ctx.m_bV2 ? ctx.m_u64ActiveRevision
                                                    : ctActiveRevision(jsState);
    const Json jsEffectiveTaskRef = ctx.m_bV2
        ? ctx.m_jsActiveRevisionBody.value("ref", Json())
        : ctTaskRef(jsState);
    std::vector<Json> vOverlays;
    if (!ctLoadAttributionOverlays(ctx.m_meta, ctx.m_strProject, strTaskId,
                                   vOverlays)) {
        return CtOutcome::failure("database_unavailable",
                                  "归属覆盖行读取不完整");
    }
    // 结项前必须逐个重新 prepare 固定 raw/provenance/control/derived 字节；
    // Leader 已把复核记录随命令下发，apply 只做确定性校验，不做 Blob I/O。
    CtOverlayRecheckMap mapRechecks;
    CtOutcome parsedRechecks = ctParseOverlayRechecks(
        jsInput.value("attribution_overlay_rechecks", Json()), mapRechecks);
    if (!parsedRechecks.m_bOk) return parsedRechecks;
    CtOutcome validatedRechecks = ctValidateOverlayRechecksAgainstOverlays(
        mapRechecks, vOverlays, jsEffectiveTaskRef, ctx.m_strProject,
        ctx.m_fnGuard, true);
    if (!validatedRechecks.m_bOk) return validatedRechecks;
    const CtOverlayRecheckMap *pOverlayRechecks =
        mapRechecks.empty() ? nullptr : &mapRechecks;
    std::vector<Json> vEffectiveEpisodes = activeRef.m_vEpisodes;
    bool bAnyOverlayInvalid = false;
    if (!vOverlays.empty()) {
        vEffectiveEpisodes = ctEffectiveEpisodesForRevision(
            ctx.m_meta, jsState, activeRef, u64EffectiveRevision, jsEffectiveTaskRef,
            vOverlays, ctx.m_fnGuard, bAnyOverlayInvalid, pOverlayRechecks);
    }
    const uint64_t u64CloseTarget = ctx.m_bV2
        ? ctUnsignedField(ctx.m_jsActiveRevisionBody, "target_count", 0)
        : ctUnsignedField(jsState, "target_count");
    Json jsCounts = ctComputeCounts(jsState, activeRef.m_vOrders, vEffectiveEpisodes,
                                    u64EffectiveRevision, u64CloseTarget);
    const uint64_t u64Qualified = ctUnsignedField(jsCounts, "qualified_count");
    const bool bTargetMet = u64Qualified >= ctUnsignedField(jsCounts, "target_count");
    if (!bTargetMet && !bSettlement) {
        return CtOutcome::failure("target_not_met", "重新核验后仍未达到目标",
                                  {{"counts", jsCounts}});
    }
    if (bSettlement) {
        if (ctUnsignedField(jsSettlementMarker, "target_count") != u64CloseTarget) {
            return ctRecollectionConflict("任务目标与复采额度标记不一致");
        }
        if (ctUnsignedField(jsCounts, "pending_count") > 0 ||
            ctUnsignedField(jsCounts, "delivery_pending_count") > 0) {
            return CtOutcome::failure(
                "invalid_state", "仍有待处理或未交付的 Episode，不能缺额结项",
                {{"counts", jsCounts}});
        }
        if (!bTargetMet) {
            u64SettlementRelease = u64CloseTarget - u64Qualified;
        }
        if (u64SettlementRelease > ctUnsignedField(jsSettlementCommitment,
                                                   "allocated_count")) {
            return ctRecollectionConflict("释放额度超过当前承诺分配");
        }
    }
    const uint64_t u64ClosureSeq = ctUnsignedField(jsState, "closure_seq") + 1;
    const std::string strClosureId =
        sha256Hex(ctx.m_strProject + "|collection-task-closure|" + strTaskId + "|" +
                  std::to_string(u64ClosureSeq))
            .substr(0, 32);
    jsState["status"] = "completed";
    jsState["closure_seq"] = u64ClosureSeq;
    jsState["qualified_count"] = u64Qualified;
    jsState["target_met"] = bTargetMet ? uint64_t{1} : uint64_t{0};
    jsState["last_full_observed_at"] = ctx.m_strCreatedAt;
    jsState["observation_complete"] = true;
    jsState["observation_status"] = "complete";
    jsState["updated_at"] = ctx.m_strCreatedAt;
    jsState["state_version"] = ctUnsignedField(jsState, "state_version") + 1;
    const std::set<std::string> setSupersededOrders =
        ctSupersededOrderIds(collections.m_vOrders);
    Json jsRemaining = Json::array();
    for (const Json &jsOrder : collections.m_vOrders) {
        const std::string strOrderId = ctStringField(jsOrder, "execution_order_id");
        jsRemaining.push_back(
            {{"execution_order_id", strOrderId},
             {"order_revision", ctOrderRevision(jsOrder)},
             {"status", ctStringField(jsOrder, "status")},
             {"disposition", jsOrder.value("disposition", Json(nullptr))},
             {"reason", jsOrder.value("disposition_reason", Json(nullptr))},
             {"superseded", setSupersededOrders.contains(strOrderId)}});
    }
    // 逐 Episode 固定证据单独保存；结项小记录只带数量与摘要，列表/详情不会因多次结项
    // 反复物化全部历史证据。v2 只保存当前修订的固定证据；旧修订证据保持原记录。
    Json jsEpisodeEvidence = Json::array();
    for (const Json &jsEpisode : vEffectiveEpisodes) {
        jsEpisodeEvidence.push_back(ctEpisodeForDetail(jsEpisode));
    }
    Json jsClosureEvidence = {{"schema_version", 1},
                              {"project_id", ctx.m_strProject},
                              {"collection_task_id", strTaskId},
                              {"closure_seq", u64ClosureSeq},
                              {"episodes", jsEpisodeEvidence}};
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(),
        ctClosureEvidenceKey(ctx.m_strProject, strTaskId, u64ClosureSeq),
        dumpJson(jsClosureEvidence)));
    Json jsClosure = {
        {"closure_id", strClosureId},
        {"schema_version", 1},
        {"kind", "closure"},
        {"project_id", ctx.m_strProject},
        {"collection_task_id", strTaskId},
        {"revision", ctx.m_bV2 ? ctx.m_u64ActiveRevision : uint64_t{1}},
        {"closure_seq", u64ClosureSeq},
        {"task_ref", ctTaskRef(jsState)},
        {"reason", strReason},
        {"by", ctx.m_strActor},
        {"at", ctx.m_strCreatedAt},
        {"observed_at", ctx.m_strCreatedAt},
        {"counts", jsCounts},
        {"target_met", bTargetMet},
        {"attribution_overlay_recheck_failed", bAnyOverlayInvalid},
        {"state_version", ctUnsignedField(jsState, "state_version")},
        {"episode_evidence_count", static_cast<uint64_t>(jsEpisodeEvidence.size())},
        {"episode_evidence_sha256", sha256Hex(canonicalJson(jsEpisodeEvidence))},
        {"remaining_order_dispositions", jsRemaining}};
    if (bSettlement) {
        const Json jsSettlement = ctBuildSettlementRecord(
            ctx, jsState, jsSettlementMarker,
            bTargetMet ? "full_close" : "partial_close", u64Qualified,
            u64SettlementRelease, jsClosure);
        jsClosure["recollection_settlement"] = jsSettlement;
        jsState["recollection_settlement"] = jsSettlement;
    }
    if (bSettlement && u64SettlementRelease > 0) {
        const Json jsRelease = ctSettlementReleaseWrite(
            ctx.m_strProject, jsSettlementCommitment, u64SettlementRelease);
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(), ctStringField(jsRelease, "key"),
            dumpJson(jsRelease["row"])));
    }
    collections.m_vClosures.push_back(jsClosure);
    if (ctx.m_bV2) activeRef.m_vClosures.push_back(jsClosure);
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctClosureKey(ctx.m_strProject, strTaskId, u64ClosureSeq),
        dumpJson(jsClosure)));
    for (const Json &jsEpisode : activeRef.m_vEpisodes) {
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(),
            ctEpisodeKey(ctx.m_strProject, strTaskId,
                         ctStringField(jsEpisode, "episode_id")),
            dumpJson(jsEpisode)));
    }
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctStateKey(ctx.m_strProject, strTaskId), dumpJson(jsState)));
    ctAppendAudit(vWrites, ctx, strTaskId,
                  {{"closure_id", strClosureId},
                   {"closure_seq", u64ClosureSeq},
                   {"reason", strReason},
                   {"counts", jsCounts},
                   {"revision", ctx.m_bV2 ? ctx.m_u64ActiveRevision : uint64_t{1}},
                   {"target_met", bTargetMet},
                   {"recollection_released_count", u64SettlementRelease},
                   {"recollection_settlement_mode",
                    bSettlement ? Json(bTargetMet ? "full_close" : "partial_close")
                                : Json(nullptr)},
                   {"state_version", ctUnsignedField(jsState, "state_version")}});
    if (ctx.m_bV2) {
        return CtOutcome::success(ctBuildDetailWithOverlays(
            ctx.m_meta, jsState, activeRef, ctx.m_u64ActiveRevision,
            ctx.m_jsActiveRevisionBody, "active",
            jsState.value("confirmed_at", Json(nullptr)), ctx.m_fnGuard,
            pOverlayRechecks));
    }
    return CtOutcome::success(ctBuildDetailForContext(ctx, jsState, collections));
}

CtOutcome ctHandleReopen(CtContext &ctx, const Json &jsInput,
                         std::vector<MetaState::RawWrite> &vWrites) {
    Json jsState;
    CtCollections collections;
    CtOutcome loaded = ctLoadStateForWrite(ctx, jsInput, jsState, collections);
    if (!loaded.m_bOk) return loaded;
    if (ctStringField(jsState, "status") != "completed") {
        return CtOutcome::failure("invalid_state", "只有已结项任务可以重新开启");
    }
    if (jsState.contains("recollection_settlement")) {
        std::string strMode;
        uint64_t u64Released = 0;
        if (!ctSettlementRecordValid(jsState, jsState.value("recollection_allocation",
                                                            Json::object()),
                                     ctx.m_strProject, strMode, u64Released)) {
            return ctRecollectionConflict("任务复采结算记录损坏");
        }
        // 结算即终态：cancel/partial_close/full_close（含未释放额度的达标结项）都不得
        // 重开。若允许重开，后续登记/回流/反馈会在原计划仍生效时继续累积信用并突破目标。
        return CtOutcome::failure(
            "recollection_conflict", "task_settled",
            {{"reason", "task_settled"},
             {"mode", strMode},
             {"released_count", u64Released}});
    }
    CtOutcome recollection = ctCheckRecollectionOwner(
        ctx.m_meta, ctx.m_strProject, jsState, ctx.m_fnGuard,
        ctx.m_bStrictRecollectionClose);
    if (!recollection.m_bOk) return recollection;
    const std::string strReason = ctStringField(jsInput, "reason");
    if (!ctValidText(strReason, kCtMaxReasonBytes, true)) {
        return CtOutcome::failure("invalid_request", "重新开启原因必填");
    }
    jsState["status"] = "in_progress";
    jsState["updated_at"] = ctx.m_strCreatedAt;
    jsState["state_version"] = ctUnsignedField(jsState, "state_version") + 1;
    const std::string strTaskId = ctStringField(jsState, "collection_task_id");
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctStateKey(ctx.m_strProject, strTaskId), dumpJson(jsState)));
    ctAppendAudit(vWrites, ctx, strTaskId,
                  {{"reason", strReason},
                   {"state_version", ctUnsignedField(jsState, "state_version")},
                   {"preserved_closures", static_cast<uint64_t>(collections.m_vClosures.size())}});
    return CtOutcome::success(ctBuildDetailForContext(ctx, jsState, collections));
}

// ---- 完成生命周期（cv23） ----

CtOutcome ctHandlePendingAcceptance(CtContext &ctx, const Json &jsInput,
                                    std::vector<MetaState::RawWrite> &vWrites) {
    Json jsState;
    CtCollections collections;
    CtOutcome loaded = ctLoadStateForWrite(ctx, jsInput, jsState, collections);
    if (!loaded.m_bOk) return loaded;
    if (ctStringField(jsState, "status") != "in_progress") {
        return CtOutcome::failure("invalid_state",
                                  "只有进行中的任务可以登记待验收",
                                  {{"status", ctStringField(jsState, "status")}});
    }
    const std::string strReason = ctStringField(jsInput, "reason");
    if (!ctValidText(strReason, kCtMaxReasonBytes, true)) {
        return CtOutcome::failure("invalid_request", "待验收原因必填");
    }
    jsState["completion_lifecycle_model"] = uint64_t{1};
    jsState["status"] = "pending_acceptance";
    jsState["pending_acceptance_at"] = ctx.m_strCreatedAt;
    jsState["pending_acceptance_by"] = ctx.m_strActor;
    jsState["pending_acceptance_reason"] = strReason;
    jsState["updated_at"] = ctx.m_strCreatedAt;
    jsState["state_version"] = ctUnsignedField(jsState, "state_version") + 1;
    const std::string strTaskId = ctStringField(jsState, "collection_task_id");
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctStateKey(ctx.m_strProject, strTaskId), dumpJson(jsState)));
    ctAppendAudit(vWrites, ctx, strTaskId,
                  {{"status", "pending_acceptance"},
                   {"reason", strReason},
                   {"equipment_status_asserted", false},
                   {"state_version", ctUnsignedField(jsState, "state_version")}});
    return CtOutcome::success(ctBuildDetailForContext(ctx, jsState, collections));
}

CtOutcome ctHandleResume(CtContext &ctx, const Json &jsInput,
                         std::vector<MetaState::RawWrite> &vWrites) {
    Json jsState;
    CtCollections collections;
    CtOutcome loaded = ctLoadStateForWrite(ctx, jsInput, jsState, collections);
    if (!loaded.m_bOk) return loaded;
    if (!ctTaskStatusPendingAcceptance(jsState)) {
        return CtOutcome::failure("invalid_state", "只有待验收的任务可以恢复",
                                  {{"status", ctStringField(jsState, "status")}});
    }
    const std::string strReason = ctStringField(jsInput, "reason");
    if (!ctValidText(strReason, kCtMaxReasonBytes, true)) {
        return CtOutcome::failure("invalid_request", "恢复原因必填");
    }
    jsState["status"] = "in_progress";
    jsState["resumed_at"] = ctx.m_strCreatedAt;
    jsState["resumed_by"] = ctx.m_strActor;
    jsState["resume_reason"] = strReason;
    jsState["updated_at"] = ctx.m_strCreatedAt;
    jsState["state_version"] = ctUnsignedField(jsState, "state_version") + 1;
    const std::string strTaskId = ctStringField(jsState, "collection_task_id");
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctStateKey(ctx.m_strProject, strTaskId), dumpJson(jsState)));
    ctAppendAudit(vWrites, ctx, strTaskId,
                  {{"status", "in_progress"},
                   {"reason", strReason},
                   {"state_version", ctUnsignedField(jsState, "state_version")}});
    return CtOutcome::success(ctBuildDetailForContext(ctx, jsState, collections));
}

CtOutcome ctHandleCancel(CtContext &ctx, const Json &jsInput,
                         std::vector<MetaState::RawWrite> &vWrites) {
    Json jsState;
    CtCollections collections;
    CtOutcome loaded = ctLoadStateForWrite(ctx, jsInput, jsState, collections);
    if (!loaded.m_bOk) return loaded;
    if (!ctTaskAcceptsDeliveryFacts(jsState)) {
        return CtOutcome::failure("invalid_state",
                                  "只有进行中或待验收的任务可以取消",
                                  {{"status", ctStringField(jsState, "status")}});
    }
    const std::string strReason = ctStringField(jsInput, "reason");
    if (!ctValidText(strReason, kCtMaxReasonBytes, true)) {
        return CtOutcome::failure("invalid_request", "取消原因必填");
    }
    const std::string strTaskId = ctStringField(jsState, "collection_task_id");
    CtCollections active = ctx.m_bV2
        ? ctFilterCollectionsForRevision(collections, ctx.m_u64ActiveRevision)
        : collections;
    // 取消是终态：固定取消时的观察投影与历史，不用后续迟到事实或证据变化重算。
    const Json jsCounts = ctComputeCountsForContext(ctx, jsState, active);
    if (ctUnsignedField(jsCounts, "qualified_count") >=
        ctUnsignedField(jsCounts, "target_count")) {
        return CtOutcome::failure(
            "invalid_state", "已达标任务应通过结项完成，不能用取消代替",
            {{"counts", jsCounts}});
    }
    jsState["completion_lifecycle_model"] = uint64_t{1};
    jsState["status"] = "cancelled";
    jsState["cancelled_at"] = ctx.m_strCreatedAt;
    jsState["cancelled_by"] = ctx.m_strActor;
    jsState["cancel_reason"] = strReason;
    jsState["cancel_counts"] = jsCounts;
    jsState["cancel_observed_at"] = ctx.m_strCreatedAt;
    jsState["cancel_state_version"] =
        ctUnsignedField(jsState, "state_version") + 1;
    jsState["qualified_count"] = ctUnsignedField(jsCounts, "qualified_count");
    jsState["target_met"] = uint64_t{0};
    jsState["equipment_status_asserted"] = false;
    jsState["updated_at"] = ctx.m_strCreatedAt;
    jsState["state_version"] = ctUnsignedField(jsState, "state_version") + 1;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctStateKey(ctx.m_strProject, strTaskId), dumpJson(jsState)));
    ctAppendAudit(vWrites, ctx, strTaskId,
                  {{"status", "cancelled"},
                   {"reason", strReason},
                   {"counts", jsCounts},
                   {"equipment_status_asserted", false},
                   {"late_facts_credit", false},
                   {"state_version", ctUnsignedField(jsState, "state_version")}});
    return CtOutcome::success(ctBuildDetailForContext(ctx, jsState, collections));
}

// ---- 复采额度取消结算（cv42） ----
//
// 正常人工取消仍走 cv23；仅带复采额度标记的任务改走本处理器。取消只允许在所有
// 执行单已安全结束/持久化确认取消且没有合格或待处理交付时执行，并一次性释放
// 本任务全部未使用额度。confirmed 且无执行单/Episode 的任务可直接取消；已取消
// 但尚无结算记录的旧任务也允许在同一 CAS 下补做释放。
CtOutcome ctHandleRecollectionCancel(CtContext &ctx, const Json &jsInput,
                                     std::vector<MetaState::RawWrite> &vWrites) {
    Json jsState;
    CtCollections collections;
    CtOutcome loaded = ctLoadStateForWrite(ctx, jsInput, jsState, collections);
    if (!loaded.m_bOk) return loaded;
    const std::string strStatus = ctStringField(jsState, "status");
    const bool bRepairCancelled = strStatus == "cancelled";
    const bool bConfirmedWithoutDispatch = strStatus == "confirmed" &&
                                           collections.m_vOrders.empty() &&
                                           collections.m_vEpisodes.empty();
    if (!bRepairCancelled && !ctTaskAcceptsDeliveryFacts(jsState) &&
        !(ctx.m_bRecollectionSettlement && bConfirmedWithoutDispatch)) {
        return CtOutcome::failure("invalid_state",
                                  "只有进行中或待验收的任务可以取消",
                                  {{"status", strStatus}});
    }
    if (jsState.contains("recollection_settlement")) {
        return CtOutcome::failure("invalid_state", "任务复采额度已经结算",
                                  {{"status", strStatus}});
    }
    Json jsMarker;
    Json jsCommitment;
    CtOutcome allocation = ctLoadSettlementAllocation(
        ctx.m_meta, ctx.m_strProject, jsState, jsMarker, jsCommitment);
    if (!allocation.m_bOk) return allocation;
    const std::string strTaskId = ctStringField(jsState, "collection_task_id");
    const CtPendingReturnScan ePending =
        ctScanPendingReturns(ctx.m_meta, ctx.m_strProject, strTaskId);
    if (ePending == CtPendingReturnScan::kError) {
        return CtOutcome::failure("database_unavailable", "pending 回流记录不可读");
    }
    if (ePending == CtPendingReturnScan::kSome) {
        return CtOutcome::failure(
            "invalid_state", "存在尚未提升的 pending_reference 回流，不能取消");
    }
    CtOutcome orders = ctValidateSettlementOrders(
        ctx.m_meta, ctx.m_strProject, strTaskId, collections.m_vOrders);
    if (!orders.m_bOk) return orders;
    // 生效归属覆盖行可能形成当前信用；取消无法重新核验覆盖证据，要求改走缺额结项。
    std::vector<Json> vOverlays;
    if (!ctLoadAttributionOverlays(ctx.m_meta, ctx.m_strProject, strTaskId,
                                   vOverlays)) {
        return CtOutcome::failure("database_unavailable", "归属覆盖行读取不完整");
    }
    if (std::any_of(vOverlays.begin(), vOverlays.end(), [](const Json &jsOverlay) {
            return ctStringField(jsOverlay, "status") == "resolved";
        })) {
        return CtOutcome::failure(
            "invalid_state", "存在生效归属覆盖行，请使用缺额结项完成复核与结算");
    }
    // 取消不得静默丢弃仍可能入账的交付：已交付但未排除/拒绝，或保存后尚未交付，
    // 都必须先经重新核验的缺额结项或正常结项。
    for (const Json &jsEpisode : collections.m_vEpisodes) {
        const std::string strEpisodeId = ctStringField(jsEpisode, "episode_id");
        const bool bDelivered = ctBoolField(jsEpisode, "delivered");
        if (!bDelivered) {
            if (ctStringField(jsEpisode, "recording_status") == "saved") {
                return CtOutcome::failure(
                    "invalid_state", "存在已保存但未交付的 Episode，不能取消",
                    {{"episode_id", strEpisodeId},
                     {"status", "delivery_pending"}});
            }
            continue;
        }
        const std::string strQualification =
            ctStringField(jsEpisode, "qualification");
        if (strQualification != "rejected" && strQualification != "excluded") {
            return CtOutcome::failure(
                "invalid_state", "存在合格或待处理交付，不能取消",
                {{"episode_id", strEpisodeId},
                 {"status", "pending_delivery"},
                 {"qualification", strQualification}});
        }
    }
    const std::string strReason = ctStringField(jsInput, "reason");
    if (!ctValidText(strReason, kCtMaxReasonBytes, true)) {
        return CtOutcome::failure("invalid_request", "取消原因必填");
    }
    const uint64_t u64Target = ctUnsignedField(jsMarker, "target_count");
    if (u64Target > ctUnsignedField(jsCommitment, "allocated_count")) {
        return ctRecollectionConflict("释放额度超过当前承诺分配");
    }
    const uint64_t u64Qualified = ctUnsignedField(
        ctComputeCounts(jsState, collections.m_vOrders, collections.m_vEpisodes,
                        ctx.m_bV2 ? ctx.m_u64ActiveRevision : 0,
                        ctx.m_bV2
                            ? ctUnsignedField(ctx.m_jsActiveRevisionBody,
                                              "target_count", u64Target)
                            : u64Target),
        "qualified_count");
    if (!bRepairCancelled) {
        jsState["cancelled_at"] = ctx.m_strCreatedAt;
        jsState["cancelled_by"] = ctx.m_strActor;
    }
    jsState["completion_lifecycle_model"] = uint64_t{1};
    jsState["status"] = "cancelled";
    jsState["cancel_reason"] = strReason;
    jsState["cancel_counts"] =
        ctComputeCountsForContext(ctx, jsState, collections);
    jsState["cancel_observed_at"] = ctx.m_strCreatedAt;
    jsState["qualified_count"] = u64Qualified;
    jsState["target_met"] = uint64_t{0};
    jsState["equipment_status_asserted"] = false;
    jsState["updated_at"] = ctx.m_strCreatedAt;
    jsState["state_version"] = ctUnsignedField(jsState, "state_version") + 1;
    jsState["cancel_state_version"] =
        ctUnsignedField(jsState, "state_version");
    const Json jsSettlement = ctBuildSettlementRecord(
        ctx, jsState, jsMarker, "cancel", u64Qualified, u64Target);
    jsState["recollection_settlement"] = jsSettlement;
    if (u64Target > 0) {
        const Json jsRelease = ctSettlementReleaseWrite(
            ctx.m_strProject, jsCommitment, u64Target);
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(), ctStringField(jsRelease, "key"),
            dumpJson(jsRelease["row"])));
    }
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), ctStateKey(ctx.m_strProject, strTaskId), dumpJson(jsState)));
    ctAppendAudit(vWrites, ctx, strTaskId,
                  {{"status", "cancelled"},
                   {"reason", strReason},
                   {"counts", jsState["cancel_counts"]},
                   {"recollection_released_count", u64Target},
                   {"recollection_settlement_mode", "cancel"},
                   {"equipment_status_asserted", false},
                   {"late_facts_credit", false},
                   {"state_version", ctUnsignedField(jsState, "state_version")}});
    return CtOutcome::success(ctBuildDetailForContext(ctx, jsState, collections));
}

// ---- 观察导出快照（cv23 GET） ----
// 观察导出不写状态，但跨 Blob 读取的长 IO 必须能证明读到的仍是同一观察水位：
// 同时固定任务状态/修订、执行单报告投影（cv22 报告写不抬高 state_version）与逐
// Episode 的存储固定 pin/守卫，读后重读不一致即失败，不返回混合快照。
Json ctExportOrderSnapshot(const Json &jsOrder) {
    return {{"execution_order_id", ctStringField(jsOrder, "execution_order_id")},
            {"ref", ctOrderRef(jsOrder)},
            {"status", ctStringField(jsOrder, "status")},
            {"disposition", jsOrder.value("disposition", Json(nullptr))},
            {"report_record_id", jsOrder.value("report_record_id", Json(nullptr))},
            {"report_event_seq", jsOrder.value("report_event_seq", Json(nullptr))},
            {"reported_attempt_count",
             jsOrder.value("reported_attempt_count", Json(nullptr))},
            {"reported_saved_count",
             jsOrder.value("reported_saved_count", Json(nullptr))},
            {"coverage", jsOrder.value("coverage", Json(nullptr))},
            {"report_attempt_ids", jsOrder.value("report_attempt_ids", Json(nullptr))},
            {"updated_at", jsOrder.value("updated_at", Json(nullptr))}};
}

Json ctExportEpisodeSnapshot(const Json &jsEpisode) {
    return {{"episode_id", ctStringField(jsEpisode, "episode_id")},
            {"execution_order_id",
             ctStringField(jsEpisode, "execution_order_id")},
            {"artifact", jsEpisode.value("artifact", Json(nullptr))},
            {"guards", jsEpisode.value("guards", Json(nullptr))},
            {"observation_status",
             jsEpisode.value("observation_status", Json(nullptr))},
            {"source_group_id", jsEpisode.value("source_group_id", Json(nullptr))}};
}

std::string ctExportSourceDigest(const Json &jsState,
                                 const CtCollections &collections,
                                 uint64_t u64Revision) {
    Json jsOrders = Json::array();
    for (const Json &jsOrder : collections.m_vOrders) {
        if (ctOrderRevision(jsOrder) != u64Revision) continue;
        jsOrders.push_back(ctExportOrderSnapshot(jsOrder));
    }
    Json jsEpisodes = Json::array();
    for (const Json &jsEpisode : collections.m_vEpisodes) {
        if (ctEpisodeRevision(jsEpisode) != u64Revision) continue;
        jsEpisodes.push_back(ctExportEpisodeSnapshot(jsEpisode));
    }
    Json jsSnapshot = {
        {"state_version", ctUnsignedField(jsState, "state_version")},
        {"status", ctStringField(jsState, "status")},
        {"active_revision", u64Revision},
        {"task_ref", jsState.value("ref", Json(nullptr))},
        {"orders", jsOrders},
        {"episodes", jsEpisodes}};
    return sha256Hex(canonicalJson(jsSnapshot));
}

// 观察导出最后一步：在全部慢 Episode/覆盖行读取之后重新核对原始同源占用。
// 只读，不写 claim；与共享 ctApplyObservations 使用同一 claim 键和归属判定，
// 覆盖慢 IO 期间其他任务新建占用的情况。
CtOutcome ctRevalidateExportSourceClaims(MetaState &meta,
                                         const std::string &strProject,
                                         const std::string &strTaskId,
                                         const Json &jsEpisodes) {
    std::map<std::string, std::string> mapSources;
    for (const Json &jsEpisode : jsEpisodes) {
        if (!ctBoolField(jsEpisode, "delivered")) continue;
        const std::string strSource =
            ctStringField(jsEpisode, "source_group_id");
        if (strSource.empty()) continue;
        const std::string strEpisodeId =
            ctStringField(jsEpisode, "episode_id");
        const auto iter = mapSources.find(strSource);
        if (iter != mapSources.end() && iter->second != strEpisodeId) {
            return CtOutcome::failure(
                "duplicate_source", "同一原始数据在同一观察中由多个 Episode 占用",
                {{"episode_id", strEpisodeId},
                 {"source_group_id", strSource}});
        }
        mapSources[strSource] = strEpisodeId;
        const auto optRaw = meta.getGeneric(
            MetaState::cfMeta(), ctSourceClaimKey(strProject, strSource));
        if (!optRaw.has_value()) continue;
        Json jsClaim;
        try {
            jsClaim = parseJsonStrict(*optRaw, "collection source claim");
        } catch (const std::exception &) {
            return CtOutcome::failure("invalid_stored_record",
                                      "原始同源占用记录不可解析");
        }
        if (!jsClaim.is_object() ||
            ctStringField(jsClaim, "collection_task_id") != strTaskId ||
            ctStringField(jsClaim, "episode_id") != strEpisodeId) {
            return CtOutcome::failure(
                "duplicate_source", "同一原始数据已被其他 Episode 占用",
                {{"episode_id", strEpisodeId},
                 {"source_group_id", strSource}});
        }
    }
    return CtOutcome::success(Json::object());
}

// ---- 只读采集追溯（lineage 命名空间，经 collectionTaskRequest 派发） ----
//
// 这是历史 v23 记录的只读投影，不是通用血缘注册/回填：根是已确认（含确认后取消）
// 的 AL 计划修订，沿不可变 plan_ref -> task revision ref -> execution order ref /
// closure task_ref 精确边展开。不写任何键，不登记关系，也不读取当前证据字节。

// 以下三个键与 engine_active_learning.cpp 的 plan-state/plan/plan-event 布局保持一致；
// 追溯只读这些既有键，不新增或改写 AL 键空间。
std::string ctTracePlanStateKey(const std::string &strProject,
                                const std::string &strPlanId) {
    return "active-learning/plan-state/" + ctSeg(strProject) + "/" + ctSeg(strPlanId);
}
std::string ctTracePlanRevisionKey(const std::string &strProject,
                                   const std::string &strPlanId,
                                   uint64_t u64Revision) {
    return "active-learning/plan/" + ctSeg(strProject) + "/" + ctSeg(strPlanId) + "/" +
           ctPad20(u64Revision);
}
std::string ctTracePlanEventPrefix(const std::string &strProject,
                                   const std::string &strPlanId) {
    return "active-learning/plan-event/" + ctSeg(strProject) + "/" + ctSeg(strPlanId) + "/";
}

std::string ctTracePlanNodeId(const std::string &strPlanId, uint64_t u64Revision,
                              const std::string &strSha256) {
    return "plan_revision:" + strPlanId + ":" + std::to_string(u64Revision) + ":" +
           strSha256;
}
std::string ctTraceTaskNodeId(const Json &jsRef) {
    return "collection_task_revision:" + ctStringField(jsRef, "collection_task_id") + ":" +
           std::to_string(ctUnsignedField(jsRef, "revision")) + ":" +
           ctStringField(jsRef, "sha256");
}
std::string ctTraceOrderNodeId(const Json &jsRef) {
    return "execution_order:" + ctStringField(jsRef, "execution_order_id") + ":" +
           std::to_string(ctUnsignedField(jsRef, "revision")) + ":" +
           ctStringField(jsRef, "sha256");
}
std::string ctTraceClosureNodeId(const std::string &strClosureId) {
    return "collection_closure:" + strClosureId;
}

// 区分“确定不存在”和“存在但不可解析”：追溯路径对损坏记录必须失败关闭。
CtReadStatus ctTraceReadObject(const MetaStateReadSnapshot &snapshot,
                               const std::string &strKey, const char *szWhat,
                               Json &jsOut) {
    std::string strRaw;
    const MetaStateReadSnapshot::LookupStatus status =
        snapshot.get(MetaState::cfMeta(), strKey, strRaw);
    if (status == MetaStateReadSnapshot::LookupStatus::kAbsent) {
        return CtReadStatus::kAbsent;
    }
    if (status == MetaStateReadSnapshot::LookupStatus::kError) {
        return CtReadStatus::kError;
    }
    try {
        Json jsRecord = parseJsonStrict(strRaw, szWhat);
        if (!jsRecord.is_object()) return CtReadStatus::kError;
        jsOut = std::move(jsRecord);
        return CtReadStatus::kOk;
    } catch (const std::exception &) {
        return CtReadStatus::kError;
    }
}

// 同一快照上的有界前缀扫描；坏记录不能被静默跳过，否则会把残缺集合当成完整追溯。
bool ctTraceScanRecords(const MetaStateReadSnapshot &snapshot,
                        const std::string &strPrefix, const char *szWhat,
                        std::size_t nMaxEntries, std::vector<Json> &vOut) {
    vOut.clear();
    const MetaStateReadSnapshot::Page page = snapshot.scan(
        MetaState::cfMeta(), strPrefix, std::string(), nMaxEntries + 1);
    if (!page.m_bOk || page.m_bTruncated || page.m_vEntries.size() > nMaxEntries) {
        return false;
    }
    for (const MetaStateReadSnapshot::Entry &entry : page.m_vEntries) {
        try {
            Json jsRecord = parseJsonStrict(entry.m_strValue, szWhat);
            if (!jsRecord.is_object()) return false;
            vOut.push_back(std::move(jsRecord));
        } catch (const std::exception &) {
            return false;
        }
    }
    return true;
}

struct CtTracePlanPin {
    std::string m_strPlanId;
    uint64_t m_u64Revision = 0;
    std::string m_strSha256;
    std::string m_strRevisionStatus;
    std::string m_strConfirmedAt;
    uint64_t m_u64LatestConfirmed = 0;
    std::string m_strNodeId;
};

struct CtTracePlanLookup {
    bool m_bOk = false;
    std::string m_strCode;
    std::string m_strMessage;
    Json m_jsDetails = Json::object();
    CtTracePlanPin m_plan;
};

CtTracePlanLookup ctTraceLookupPlan(const MetaStateReadSnapshot &snapshot,
                                    const std::string &strProject,
                                    const std::string &strPlanId, uint64_t u64Revision) {
    const auto fnFail = [](const std::string &strCode, const std::string &strMessage,
                           Json jsDetails = Json::object()) {
        CtTracePlanLookup result;
        result.m_strCode = strCode;
        result.m_strMessage = strMessage;
        result.m_jsDetails = std::move(jsDetails);
        return result;
    };
    if (!ctValidText(strPlanId, kCtMaxIdBytes, false) || u64Revision == 0) {
        return fnFail("invalid_request", "plan_id/revision 无效");
    }
    Json jsPlan;
    const CtReadStatus eBody = ctTraceReadObject(
        snapshot, ctTracePlanRevisionKey(strProject, strPlanId, u64Revision),
        "active learning plan revision", jsPlan);
    if (eBody == CtReadStatus::kAbsent) {
        return fnFail("not_found", "计划修订不存在",
                      {{"plan_id", strPlanId}, {"revision", u64Revision}});
    }
    if (eBody == CtReadStatus::kError) {
        return fnFail("stored_current_invalid", "计划修订不可解析",
                      {{"plan_id", strPlanId}, {"revision", u64Revision}});
    }
    if (ctStringField(jsPlan, "project_id") != strProject ||
        ctStringField(jsPlan, "plan_id") != strPlanId ||
        ctUnsignedField(jsPlan, "revision") != u64Revision) {
        return fnFail("stored_current_invalid", "计划修订身份与固定引用不一致",
                      {{"plan_id", strPlanId}, {"revision", u64Revision}});
    }
    Json jsState;
    const CtReadStatus eState =
        ctTraceReadObject(snapshot, ctTracePlanStateKey(strProject, strPlanId),
                          "active learning plan state", jsState);
    if (eState == CtReadStatus::kAbsent || eState == CtReadStatus::kError) {
        return fnFail("stored_current_invalid", "计划状态不可读",
                      {{"plan_id", strPlanId}, {"revision", u64Revision}});
    }
    if (ctStringField(jsState, "project_id") != strProject ||
        ctStringField(jsState, "plan_id") != strPlanId) {
        return fnFail("stored_current_invalid", "计划状态归属不一致",
                      {{"plan_id", strPlanId}, {"revision", u64Revision}});
    }
    std::vector<Json> vEvents;
    if (!ctTraceScanRecords(snapshot, ctTracePlanEventPrefix(strProject, strPlanId),
                            "active learning plan event", kCtTraceMaxPlanEvents,
                            vEvents)) {
        return fnFail("stored_current_invalid", "计划事件读取不完整",
                      {{"plan_id", strPlanId}, {"revision", u64Revision}});
    }
    uint64_t u64LatestConfirmed = ctUnsignedField(jsState, "confirmed_revision");
    bool bConfirmed = false;
    std::string strConfirmedAt;
    for (const Json &jsRecord : vEvents) {
        const Json jsEvent = ctObjectField(jsRecord, "event");
        if (ctStringField(jsEvent, "type") != "confirmed") continue;
        const uint64_t u64EventRevision = ctUnsignedField(jsEvent, "revision");
        if (u64EventRevision == 0) {
            return fnFail("stored_current_invalid", "计划确认事件缺少有效修订",
                          {{"plan_id", strPlanId}});
        }
        u64LatestConfirmed = std::max(u64LatestConfirmed, u64EventRevision);
        if (u64EventRevision == u64Revision) {
            bConfirmed = true;
            strConfirmedAt = ctStringField(jsEvent, "at");
        }
    }
    // 只接受曾确认的版本：草稿/未确认修订不进入追溯。确认后取消仍可读；
    // 历史已确认、后来被更新版本取代的修订也保持可追溯。
    if (!bConfirmed) {
        return fnFail("revision_not_confirmed", "计划修订尚未确认",
                      {{"plan_id", strPlanId}, {"revision", u64Revision}});
    }
    if (!parseRfc3339(strConfirmedAt).has_value()) {
        return fnFail("stored_current_invalid", "计划确认事件缺少有效确认时刻",
                      {{"plan_id", strPlanId}, {"revision", u64Revision}});
    }
    const std::string strAggregate = ctStringField(jsState, "status");
    std::string strRevisionStatus;
    if (u64Revision != u64LatestConfirmed) {
        strRevisionStatus = "superseded";
    } else if (strAggregate == "cancelled") {
        strRevisionStatus = "cancelled";
    } else if (strAggregate == "confirmed" || strAggregate == "draft") {
        strRevisionStatus = "confirmed";
    } else {
        strRevisionStatus = "superseded";
    }
    CtTracePlanLookup result;
    result.m_bOk = true;
    result.m_strCode = "ok";
    result.m_plan.m_strPlanId = strPlanId;
    result.m_plan.m_u64Revision = u64Revision;
    result.m_plan.m_strSha256 = sha256Hex(canonicalJson(jsPlan));
    result.m_plan.m_strRevisionStatus = strRevisionStatus;
    result.m_plan.m_strConfirmedAt = strConfirmedAt;
    result.m_plan.m_u64LatestConfirmed = u64LatestConfirmed;
    result.m_plan.m_strNodeId = ctTracePlanNodeId(strPlanId, u64Revision,
                                                  result.m_plan.m_strSha256);
    return result;
}

enum class CtTraceTaskMatch { kSkip, kMatch, kError };

struct CtTraceTaskMatchResult {
    CtTraceTaskMatch m_eMatch = CtTraceTaskMatch::kSkip;
    std::string m_strCode;
    std::string m_strMessage;
    Json m_jsDetails = Json::object();
};

// 只按冻结来源的计划身份判断是否属于本次追溯；同 plan_id/revision 但不同摘要
// 属于损坏/串接，失败关闭，不能静默当成无关任务。
CtTraceTaskMatchResult ctTraceMatchTaskPlan(const Json &jsState,
                                            const CtTracePlanPin &plan) {
    CtTraceTaskMatchResult result;
    const Json jsSource = ctObjectField(jsState, "source");
    if (jsSource.empty() || ctStringField(jsSource, "kind") != "active_learning") {
        return result;
    }
    const Json jsPlanRef = ctObjectField(jsSource, "plan_ref");
    const std::string strPlanId = ctStringField(jsPlanRef, "plan_id");
    const uint64_t u64Revision = ctUnsignedField(jsPlanRef, "revision");
    const std::string strSha256 = ctStringField(jsPlanRef, "sha256");
    if (strPlanId.empty() || u64Revision == 0 || strSha256.empty()) {
        result.m_eMatch = CtTraceTaskMatch::kError;
        result.m_strCode = "stored_current_invalid";
        result.m_strMessage = "采集任务冻结来源缺少有效计划引用";
        return result;
    }
    if (strPlanId != plan.m_strPlanId || u64Revision != plan.m_u64Revision) {
        return result;
    }
    if (strSha256 != plan.m_strSha256) {
        result.m_eMatch = CtTraceTaskMatch::kError;
        result.m_strCode = "reference_mismatch";
        result.m_strMessage = "采集任务冻结的计划摘要与计划修订正文不一致";
        result.m_jsDetails = {{"plan_id", strPlanId},
                              {"revision", u64Revision},
                              {"expected_sha256", plan.m_strSha256},
                              {"actual_sha256", strSha256}};
        return result;
    }
    result.m_eMatch = CtTraceTaskMatch::kMatch;
    return result;
}

// 未迁移任务的 r1 只由任务状态合成；与 ctRevisionBodyForView 的 r1 规则一致，
// 但不经过会读取当前元数据的 helper。
Json ctTraceSynthesizeRevisionR1(const Json &jsState) {
    const Json jsRef = ctTaskRef(jsState);
    if (!jsRef.is_object()) return Json::object();
    Json jsBody = ctBuildRevisionBody(jsState, 1, "initial",
                                      ctStringField(jsState, "created_at"),
                                      ctStringField(jsState, "owner_id"), true);
    jsBody["ref"] = jsRef;
    return jsBody;
}

// 在同一个快照上读修订生命周期元数据；r1 缺失元数据时沿用既有读模型回退。
std::string ctTraceRevisionLifecycleStatus(const MetaStateReadSnapshot &snapshot,
                                           const Json &jsState,
                                           uint64_t u64Revision) {
    Json jsMeta;
    const CtReadStatus eMeta = ctTraceReadObject(
        snapshot,
        ctRevisionMetaKey(ctStringField(jsState, "project_id"),
                          ctStringField(jsState, "collection_task_id"), u64Revision),
        "collection task revision meta", jsMeta);
    if (eMeta == CtReadStatus::kError) return "unknown";
    if (eMeta == CtReadStatus::kOk) {
        if (ctStringField(jsMeta, "project_id") != ctStringField(jsState, "project_id") ||
            ctStringField(jsMeta, "collection_task_id") !=
                ctStringField(jsState, "collection_task_id") ||
            ctUnsignedField(jsMeta, "revision") != u64Revision) {
            return "unknown";
        }
        return ctStringField(jsMeta, "status");
    }
    if (u64Revision == 1) {
        return u64Revision == ctActiveRevision(jsState) ? "active" : "superseded";
    }
    return "unknown";
}

// 将一个匹配任务的不可变修订、执行单和结项投影追加到页内图。
CtOutcome ctTraceAppendTask(const MetaStateReadSnapshot &snapshot,
                            const std::string &strProject,
                            const CtTracePlanPin &plan, const Json &jsState,
                            const Json &jsSource, Json &jsNodes, Json &jsEdges,
                            std::size_t &nTaskRevisions, std::size_t &nOrders,
                            std::size_t &nClosures, std::size_t &nUnboundLegacyOrders) {
    const auto fnFail = [](const std::string &strCode, const std::string &strMessage,
                           Json jsDetails = Json::object()) {
        return CtOutcome::failure(strCode, strMessage, std::move(jsDetails));
    };
    const std::string strTaskId = ctStringField(jsState, "collection_task_id");
    if (!ctIsTaskId(strTaskId)) {
        return fnFail("stored_current_invalid", "采集任务身份无效");
    }
    std::vector<Json> vBodies;
    if (!ctTaskMigrated(jsState)) {
        if (!ctTaskRef(jsState).is_object()) {
            // 尚未确认的草稿没有固定任务修订，不属于历史追溯。
            return CtOutcome::success(Json::object());
        }
        Json jsBody = ctTraceSynthesizeRevisionR1(jsState);
        if (jsBody.empty()) {
            return fnFail("stored_current_invalid", "任务 r1 正文缺失",
                          {{"collection_task_id", strTaskId}});
        }
        vBodies.push_back(std::move(jsBody));
    } else {
        if (!ctTraceScanRecords(snapshot, ctRevisionBodyPrefix(strProject, strTaskId),
                                "collection task revision body", kCtMaxRevisions,
                                vBodies) ||
            vBodies.empty()) {
            return fnFail("stored_current_invalid", "任务修订正文读取不完整",
                          {{"collection_task_id", strTaskId}});
        }
    }
    std::sort(vBodies.begin(), vBodies.end(), [](const Json &jsLeft, const Json &jsRight) {
        return ctUnsignedField(jsLeft, "revision") <
               ctUnsignedField(jsRight, "revision");
    });
    std::map<std::string, std::string> mapRefNode;
    std::map<std::string, Json> mapRevisionBody;
    for (const Json &jsBody : vBodies) {
        const uint64_t u64Revision = ctUnsignedField(jsBody, "revision");
        const Json jsRef = jsBody.value("ref", Json());
        if (u64Revision == 0 || u64Revision > static_cast<uint64_t>(kCtMaxRevisions) ||
            !jsRef.is_object() ||
            ctStringField(jsBody, "project_id") != strProject ||
            ctStringField(jsBody, "collection_task_id") != strTaskId ||
            ctStringField(jsRef, "collection_task_id") != strTaskId ||
            ctUnsignedField(jsRef, "revision") != u64Revision ||
            !ctIsSha256(ctStringField(jsRef, "sha256"))) {
            return fnFail("stored_current_invalid", "任务修订正文身份不一致",
                          {{"collection_task_id", strTaskId}, {"revision", u64Revision}});
        }
        if (jsBody.value("source", Json()) != jsSource) {
            return fnFail("stored_current_invalid", "任务修订来源与任务冻结来源不一致",
                          {{"collection_task_id", strTaskId}, {"revision", u64Revision}});
        }
        if (u64Revision >= 2) {
            const Json jsExpected = ctBuildRevisionRefV2(jsBody);
            if (!ctExactFixedRef(jsRef, jsExpected)) {
                return fnFail("stored_current_invalid", "任务修订固定引用摘要不一致",
                              {{"collection_task_id", strTaskId},
                               {"revision", u64Revision}});
            }
        }
        if (!mapRefNode.emplace(canonicalJson(jsRef), ctTraceTaskNodeId(jsRef)).second) {
            return fnFail("stored_current_invalid", "任务修订固定引用重复",
                          {{"collection_task_id", strTaskId},
                           {"revision", u64Revision}});
        }
        if (!mapRevisionBody.emplace(std::to_string(u64Revision), jsBody).second) {
            return fnFail("stored_current_invalid", "任务修订号重复",
                          {{"collection_task_id", strTaskId},
                           {"revision", u64Revision}});
        }
    }
    const uint64_t u64ActiveRevision = ctActiveRevision(jsState);
    if (!mapRevisionBody.contains("1")) {
        return fnFail("stored_current_invalid", "任务缺少 r1 修订正文",
                      {{"collection_task_id", strTaskId}});
    }
    const auto iterActive = mapRevisionBody.find(std::to_string(u64ActiveRevision));
    if (iterActive == mapRevisionBody.end() ||
        !ctExactFixedRef(iterActive->second.value("ref", Json()), ctTaskRef(jsState))) {
        return fnFail("stored_current_invalid", "任务当前修订与状态固定引用不一致",
                      {{"collection_task_id", strTaskId},
                       {"active_revision", u64ActiveRevision}});
    }
    const Json jsLiveTask = {{"status", ctStringField(jsState, "status")},
                             {"state_version", ctUnsignedField(jsState, "state_version")},
                             {"active_revision", u64ActiveRevision},
                             {"updated_at", ctStringField(jsState, "updated_at")}};
    for (const Json &jsBody : vBodies) {
        const uint64_t u64Revision = ctUnsignedField(jsBody, "revision");
        const Json jsRef = jsBody["ref"];
        const std::string strLifecycle =
            ctTraceRevisionLifecycleStatus(snapshot, jsState, u64Revision);
        if (strLifecycle.empty() || strLifecycle == "unknown") {
            return fnFail("stored_current_invalid", "任务修订生命周期状态不可读",
                          {{"collection_task_id", strTaskId},
                           {"revision", u64Revision}});
        }
        const Json jsSourceBody = ctObjectField(jsBody, "source");
        const Json jsGroup = ctObjectField(jsSourceBody, "group");
        if (jsNodes.size() >= kCtTraceMaxPageNodes) {
            return fnFail("capacity_exceeded", "追溯页节点数超过上限");
        }
        jsNodes.push_back(
            Json{{"id", ctTraceTaskNodeId(jsRef)},
                 {"type", "collection_task_revision"},
                 {"projection", "frozen"},
                 {"lifecycle_projection", "live"},
                 {"collection_task_id", strTaskId},
                 {"revision", u64Revision},
                 {"sha256", ctStringField(jsRef, "sha256")},
                 {"ref", jsRef},
                 {"plan_ref", jsSourceBody.value("plan_ref", Json())},
                 {"plan_node", plan.m_strNodeId},
                 {"task_id", ctStringField(jsBody, "task_id")},
                 {"scene_id", ctStringField(jsBody, "scene_id")},
                 {"instruction", ctStringField(jsBody, "instruction")},
                 {"owner_id", ctStringField(jsBody, "owner_id")},
                 {"target_count", ctUnsignedField(jsBody, "target_count")},
                 {"reason", ctStringField(jsBody, "reason")},
                 {"source_group",
                  {{"task_id", ctStringField(jsGroup, "task_id")},
                   {"scene_id", ctStringField(jsGroup, "scene_id")},
                   {"recollection_target",
                    ctUnsignedField(jsGroup, "recollection_target")}}},
                 {"body_confirmed_at", jsBody.value("confirmed_at", Json(nullptr))},
                 {"revision_status", strLifecycle},
                 {"live_task", jsLiveTask}});
        jsEdges.push_back(Json{{"from", ctTraceTaskNodeId(jsRef)},
                               {"to", plan.m_strNodeId},
                               {"type", "requested_by_plan"}});
        ++nTaskRevisions;
    }

    std::vector<Json> vOrders;
    if (!ctTraceScanRecords(snapshot, ctOrderPrefix(strProject, strTaskId),
                            "collection task order", kCtMaxOrders, vOrders)) {
        return fnFail("stored_current_invalid", "执行单记录读取不完整",
                      {{"collection_task_id", strTaskId}});
    }
    std::sort(vOrders.begin(), vOrders.end(), [](const Json &jsLeft, const Json &jsRight) {
        const std::string strLeftAt = ctStringField(jsLeft, "created_at");
        const std::string strRightAt = ctStringField(jsRight, "created_at");
        if (strLeftAt != strRightAt) return strLeftAt < strRightAt;
        return ctStringField(jsLeft, "execution_order_id") <
               ctStringField(jsRight, "execution_order_id");
    });
    const std::set<std::string> setSuperseded = ctSupersededOrderIds(vOrders);
    std::map<std::string, Json> mapOrders;
    std::map<std::string, std::string> mapOrderNode;
    for (const Json &jsOrder : vOrders) {
        const std::string strOrderId = ctStringField(jsOrder, "execution_order_id");
        const Json jsOrderRef = ctOrderRef(jsOrder);
        if (!ctIsTaskId(strOrderId) ||
            ctStringField(jsOrder, "project_id") != strProject ||
            ctStringField(jsOrder, "collection_task_id") != strTaskId ||
            !jsOrderRef.is_object()) {
            return fnFail("stored_current_invalid", "执行单身份或固定引用不完整",
                          {{"collection_task_id", strTaskId},
                           {"execution_order_id", strOrderId}});
        }
        mapOrders[strOrderId] = jsOrder;
        mapOrderNode[strOrderId] = ctTraceOrderNodeId(jsOrderRef);
    }
    for (const Json &jsOrder : vOrders) {
        const std::string strOrderId = ctStringField(jsOrder, "execution_order_id");
        const Json jsOrderRef = ctOrderRef(jsOrder);
        std::string strTaskNode;
        std::string strBinding;
        if (jsOrder.contains("collection_task_ref")) {
            const Json &jsTaskRef = jsOrder["collection_task_ref"];
            if (!jsTaskRef.is_object()) {
                return fnFail("stored_current_invalid", "执行单任务绑定不是对象",
                              {{"execution_order_id", strOrderId}});
            }
            const auto iter = mapRefNode.find(canonicalJson(jsTaskRef));
            if (iter == mapRefNode.end()) {
                return fnFail("reference_mismatch", "执行单绑定的任务版本不在任务修订中",
                              {{"execution_order_id", strOrderId},
                               {"collection_task_ref", jsTaskRef}});
            }
            strTaskNode = iter->second;
            strBinding = "exact_task_ref";
        } else {
            // 旧 cv17 执行单没有 collection_task_ref，但固定 `ref.sha256` 已承诺创建时的
            // 任务引用摘要。只有在能用 r1 固定引用重算并逐字匹配该摘要时才视为可证明绑定；
            // 绝不使用当前任务引用回填。不能证明的保留为 unbound_legacy 并计入 gaps。
            const auto iterBody = mapRevisionBody.find("1");
            if (iterBody == mapRevisionBody.end()) {
                return fnFail("stored_current_invalid", "历史执行单缺少 r1 任务修订",
                              {{"execution_order_id", strOrderId}});
            }
            Json jsForDigest = jsOrder;
            jsForDigest["task_state_ref"] = {{"ref", iterBody->second["ref"]}};
            const std::string strLegacyDigest = ctOrderRequirementsDigest(jsForDigest);
            if (strLegacyDigest == ctStringField(jsOrderRef, "sha256")) {
                strTaskNode = mapRefNode.at(canonicalJson(iterBody->second["ref"]));
                strBinding = "proven_task_ref_digest";
            } else {
                strTaskNode.clear();
                strBinding = "unbound_legacy";
                ++nUnboundLegacyOrders;
            }
        }
        const std::string strSupersedes =
            ctStringField(jsOrder, "supersedes_order_id");
        if (!strSupersedes.empty() && !mapOrders.contains(strSupersedes)) {
            return fnFail("stored_current_invalid", "执行单替换链指向不存在的旧执行单",
                          {{"execution_order_id", strOrderId},
                           {"supersedes_order_id", strSupersedes}});
        }
        if (jsNodes.size() >= kCtTraceMaxPageNodes) {
            return fnFail("capacity_exceeded", "追溯页节点数超过上限");
        }
        jsNodes.push_back(
            Json{{"id", mapOrderNode.at(strOrderId)},
                 {"type", "execution_order"},
                 {"projection", "live"},
                 {"requirements_projection", "frozen"},
                 {"execution_order_id", strOrderId},
                 {"revision", ctUnsignedField(jsOrderRef, "revision")},
                 {"sha256", ctStringField(jsOrderRef, "sha256")},
                 {"ref", jsOrderRef},
                 {"collection_task_id", strTaskId},
                 {"collection_task_ref",
                  jsOrder.contains("collection_task_ref")
                      ? jsOrder["collection_task_ref"]
                      : Json(nullptr)},
                 {"task_node", strTaskNode.empty() ? Json(nullptr) : Json(strTaskNode)},
                 {"binding", strBinding},
                 {"requirements",
                  {{"operator_id", ctStringField(jsOrder, "operator_id")},
                   {"robot_id", ctStringField(jsOrder, "robot_id")},
                   {"allocated_count", ctUnsignedField(jsOrder, "allocated_count")},
                   {"planned_start_at", jsOrder.value("planned_start_at", Json(nullptr))},
                   {"planned_end_at", jsOrder.value("planned_end_at", Json(nullptr))},
                   {"created_at", ctStringField(jsOrder, "created_at")}}},
                 {"current",
                  {{"status", ctStringField(jsOrder, "status")},
                   {"disposition", jsOrder.value("disposition", Json(nullptr))},
                   {"disposition_reason", jsOrder.value("disposition_reason", Json(nullptr))},
                   {"disposed_at", jsOrder.value("disposed_at", Json(nullptr))},
                   {"disposed_by", jsOrder.value("disposed_by", Json(nullptr))},
                   {"superseded", setSuperseded.contains(strOrderId)}}},
                 {"supersedes_order_id",
                  strSupersedes.empty() ? Json(nullptr) : Json(strSupersedes)}});
        jsEdges.push_back(Json{{"from", mapOrderNode.at(strOrderId)},
                               {"to", strTaskNode},
                               {"type", "assigned_by_order"}});
        if (!strSupersedes.empty()) {
            jsEdges.push_back(Json{{"from", mapOrderNode.at(strOrderId)},
                                   {"to", mapOrderNode.at(strSupersedes)},
                                   {"type", "supersedes"}});
        }
        ++nOrders;
    }

    std::vector<Json> vClosures;
    if (!ctTraceScanRecords(snapshot, ctClosurePrefix(strProject, strTaskId),
                            "collection task closure", kCtMaxClosures, vClosures)) {
        return fnFail("stored_current_invalid", "结项记录读取不完整",
                      {{"collection_task_id", strTaskId}});
    }
    std::sort(vClosures.begin(), vClosures.end(), [](const Json &jsLeft, const Json &jsRight) {
        return ctUnsignedField(jsLeft, "closure_seq") <
               ctUnsignedField(jsRight, "closure_seq");
    });
    for (const Json &jsClosure : vClosures) {
        const std::string strClosureId = ctStringField(jsClosure, "closure_id");
        const uint64_t u64ClosureSeq = ctUnsignedField(jsClosure, "closure_seq");
        const Json jsTaskRef = jsClosure.value("task_ref", Json());
        if (!ctIsTaskId(strClosureId) || u64ClosureSeq == 0 ||
            ctStringField(jsClosure, "project_id") != strProject ||
            ctStringField(jsClosure, "collection_task_id") != strTaskId ||
            !jsTaskRef.is_object()) {
            return fnFail("stored_current_invalid", "结项记录身份或任务引用不完整",
                          {{"collection_task_id", strTaskId},
                           {"closure_id", strClosureId}});
        }
        const auto iterTaskNode = mapRefNode.find(canonicalJson(jsTaskRef));
        if (iterTaskNode == mapRefNode.end()) {
            return fnFail("reference_mismatch", "结项记录任务引用不在任务修订中",
                          {{"closure_id", strClosureId},
                           {"task_ref", jsTaskRef}});
        }
        const uint64_t u64ClosureRevision = ctUnsignedField(jsClosure, "revision");
        if (u64ClosureRevision != 0 &&
            u64ClosureRevision != ctUnsignedField(jsTaskRef, "revision")) {
            return fnFail("stored_current_invalid", "结项记录修订与任务引用不一致",
                          {{"closure_id", strClosureId}});
        }
        Json jsEvidence;
        const CtReadStatus eEvidence = ctTraceReadObject(
            snapshot, ctClosureEvidenceKey(strProject, strTaskId, u64ClosureSeq),
            "collection closure evidence", jsEvidence);
        if (eEvidence != CtReadStatus::kOk) {
            return fnFail("stored_current_invalid", "结项固定证据不可读",
                          {{"closure_id", strClosureId}});
        }
        const Json jsEpisodes = jsEvidence.value("episodes", Json::array());
        if (!jsEpisodes.is_array() ||
            sha256Hex(canonicalJson(jsEpisodes)) !=
                ctStringField(jsClosure, "episode_evidence_sha256")) {
            return fnFail("stored_current_invalid", "结项固定证据摘要不一致",
                          {{"closure_id", strClosureId}});
        }
        const Json jsDispositions =
            jsClosure.value("remaining_order_dispositions", Json::array());
        if (!jsDispositions.is_array()) {
            return fnFail("stored_current_invalid", "结项剩余执行单处置不是数组",
                          {{"closure_id", strClosureId}});
        }
        for (const Json &jsEntry : jsDispositions) {
            const std::string strOrderId =
                ctStringField(jsEntry, "execution_order_id");
            const auto iterOrder = mapOrders.find(strOrderId);
            if (iterOrder == mapOrders.end()) {
                return fnFail("reference_mismatch", "结项处置引用不存在的执行单",
                              {{"closure_id", strClosureId},
                               {"execution_order_id", strOrderId}});
            }
            if (ctUnsignedField(jsEntry, "order_revision") !=
                ctOrderRevision(iterOrder->second)) {
                return fnFail("stored_current_invalid", "结项处置执行单修订不一致",
                              {{"closure_id", strClosureId},
                               {"execution_order_id", strOrderId}});
            }
        }
        const auto iterClosureBody =
            mapRevisionBody.find(std::to_string(ctUnsignedField(jsTaskRef, "revision")));
        if (iterClosureBody == mapRevisionBody.end()) {
            return fnFail("stored_current_invalid", "结项引用缺少对应任务修订正文",
                          {{"closure_id", strClosureId}});
        }
        const Json &jsBody = iterClosureBody->second;
        const Json jsSourceBody = ctObjectField(jsBody, "source");
        const std::string strSourceSha =
            ctStringField(ctObjectField(jsSourceBody, "plan_ref"), "sha256");
        if (strSourceSha != plan.m_strSha256) {
            return fnFail("stored_current_invalid", "结项来源计划摘要不一致",
                          {{"closure_id", strClosureId}});
        }
        if (jsNodes.size() >= kCtTraceMaxPageNodes) {
            return fnFail("capacity_exceeded", "追溯页节点数超过上限");
        }
        jsNodes.push_back(
            Json{{"id", ctTraceClosureNodeId(strClosureId)},
                 {"type", "collection_closure"},
                 {"projection", "frozen"},
                 {"closure_id", strClosureId},
                 {"closure_seq", u64ClosureSeq},
                 {"collection_task_id", strTaskId},
                 {"task_ref", jsTaskRef},
                 {"task_node", iterTaskNode->second},
                 {"revision", ctUnsignedField(jsTaskRef, "revision")},
                 {"reason", jsClosure.value("reason", Json(nullptr))},
                 {"by", jsClosure.value("by", Json(nullptr))},
                 {"at", jsClosure.value("at", Json(nullptr))},
                 {"observed_at", jsClosure.value("observed_at", Json(nullptr))},
                 {"state_version", jsClosure.value("state_version", Json(nullptr))},
                 {"counts", jsClosure.value("counts", Json::object())},
                 {"target_met", jsClosure.value("target_met", Json(false))},
                 {"episode_evidence_count",
                  jsClosure.value("episode_evidence_count", Json(nullptr))},
                 {"episode_evidence_sha256",
                  jsClosure.value("episode_evidence_sha256", Json(nullptr))},
                 {"evidence_verified", true},
                 {"saved_dispositions", jsDispositions},
                 {"source_plan_sha256", strSourceSha},
                 {"source_digest", strSourceSha}});
        jsEdges.push_back(Json{{"from", ctTraceClosureNodeId(strClosureId)},
                               {"to", iterTaskNode->second},
                               {"type", "closed_with_acceptance"}});
        for (const Json &jsEntry : jsDispositions) {
            const std::string strOrderId =
                ctStringField(jsEntry, "execution_order_id");
            jsEdges.push_back(Json{{"from", ctTraceClosureNodeId(strClosureId)},
                                   {"to", mapOrderNode.at(strOrderId)},
                                   {"type", "closed_with_disposition"}});
        }
        ++nClosures;
    }
    return CtOutcome::success(Json::object());
}

std::string ctTraceBindingHash(const std::string &strValue) {
    return sha256Hex(strValue).substr(0, 32);
}

// 游标绑定项目、计划身份、修订号和计划正文摘要；after_key 原样参与，避免跨计划/
// 跨项目续页。游标内容为 base64url，仍受网关 512 字节上限约束。
std::string ctTraceEncodeCursor(const std::string &strProject,
                                const CtTracePlanPin &plan,
                                const std::string &strAfterKey) {
    const std::string strRaw =
        "ct1|" + ctTraceBindingHash(strProject) + "|" +
        ctTraceBindingHash(plan.m_strPlanId) + "|" +
        std::to_string(plan.m_u64Revision) + "|" +
        plan.m_strSha256.substr(0, 32) + "|" + strAfterKey;
    return base64UrlEncode(strRaw);
}

bool ctTraceDecodeCursor(const std::string &strCursor, const std::string &strProject,
                         const CtTracePlanPin &plan, std::string &strAfterKey) {
    std::string strRaw;
    if (!base64UrlDecode(strCursor, strRaw)) return false;
    std::size_t nPos = 0;
    const auto fnNext = [&](std::string &strOut) {
        const std::size_t nSep = strRaw.find('|', nPos);
        if (nSep == std::string::npos) return false;
        strOut = strRaw.substr(nPos, nSep - nPos);
        nPos = nSep + 1;
        return true;
    };
    std::string strMagic;
    std::string strProjectHash;
    std::string strPlanHash;
    std::string strRevision;
    std::string strPlanSha;
    if (!fnNext(strMagic) || !fnNext(strProjectHash) || !fnNext(strPlanHash) ||
        !fnNext(strRevision) || !fnNext(strPlanSha)) {
        return false;
    }
    if (strMagic != "ct1" || strProjectHash != ctTraceBindingHash(strProject) ||
        strPlanHash != ctTraceBindingHash(plan.m_strPlanId) ||
        strPlanSha != plan.m_strSha256.substr(0, 32)) {
        return false;
    }
    uint64_t u64Revision = 0;
    if (!ctJsonRevisionValue(Json(strRevision), u64Revision) ||
        u64Revision != plan.m_u64Revision) {
        return false;
    }
    strAfterKey = strRaw.substr(nPos);
    return true;
}

EngineResult ctCollectionTraceRead(MetaState &meta, const std::string &strProject,
                                   const Json &jsInput) {
    const std::string strPlanId = ctStringField(jsInput, "plan_id");
    uint64_t u64Revision = 0;
    if (!ctValidText(strPlanId, kCtMaxIdBytes, false) ||
        !ctJsonRevisionValue(jsInput.value("revision", Json()), u64Revision) ||
        u64Revision == 0) {
        return ctError(400, "invalid_request", "plan_id/revision 无效");
    }
    std::size_t nLimit = kCtTraceDefaultTasksPerPage;
    if (jsInput.contains("limit")) {
        uint64_t u64Limit = 0;
        if (!ctJsonUnsigned(jsInput["limit"], u64Limit) || u64Limit == 0 ||
            u64Limit > kCtTraceMaxTasksPerPage) {
            return ctError(400, "invalid_request", "limit 应为 1 到 50");
        }
        nLimit = static_cast<std::size_t>(u64Limit);
    }
    // 整页共用一个 RocksDB Snapshot：计划、任务状态、修订正文、执行单、结项和
    // 结项证据都在同一快照上读取。它不是跨 HTTP 请求的持续快照。
    MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
    if (!snapshot.valid()) {
        return ctError(503, "database_unavailable", "元数据一致读快照不可用");
    }
    const CtTracePlanLookup lookup =
        ctTraceLookupPlan(snapshot, strProject, strPlanId, u64Revision);
    if (!lookup.m_bOk) {
        return ctError(ctHttpStatus(lookup.m_strCode), lookup.m_strCode,
                       lookup.m_strMessage, lookup.m_jsDetails);
    }
    const CtTracePlanPin &plan = lookup.m_plan;
    const std::string strCursor = ctStringField(jsInput, "cursor");
    const std::string strStatePrefix = ctStatePrefix(strProject);
    std::string strAfterKey;
    if (!strCursor.empty() &&
        !ctTraceDecodeCursor(strCursor, strProject, plan, strAfterKey)) {
        return ctError(400, "invalid_request", "cursor 无效或与项目/计划不匹配");
    }
    if (!strAfterKey.empty() &&
        strAfterKey.compare(0, strStatePrefix.size(), strStatePrefix) != 0) {
        return ctError(400, "invalid_request", "cursor 无效");
    }
    Json jsNodes = Json::array();
    Json jsEdges = Json::array();
    jsNodes.push_back(
        Json{{"id", plan.m_strNodeId},
             {"type", "plan_revision"},
             {"projection", "frozen"},
             {"status_projection", "live"},
             {"plan_id", plan.m_strPlanId},
             {"revision", plan.m_u64Revision},
             {"sha256", plan.m_strSha256},
             {"source_digest", plan.m_strSha256},
             {"revision_status", plan.m_strRevisionStatus},
             {"cancelled_after_confirm",
              plan.m_strRevisionStatus == "cancelled"},
             {"confirmed", true},
             {"confirmed_at", plan.m_strConfirmedAt},
             {"latest_confirmed_revision", plan.m_u64LatestConfirmed}});
    const MetaStateReadSnapshot::Page page = snapshot.scan(
        MetaState::cfMeta(), strStatePrefix, strAfterKey, kCtTraceMaxScannedTasks + 1);
    if (!page.m_bOk) {
        return ctError(503, "database_unavailable", "采集任务追溯扫描失败");
    }
    bool bHasMore = false;
    bool bTruncated = false;
    std::size_t nScanned = 0;
    std::size_t nMatched = 0;
    std::size_t nTaskRevisions = 0;
    std::size_t nOrders = 0;
    std::size_t nClosures = 0;
    std::size_t nUnboundLegacyOrders = 0;
    std::string strLastKey;
    std::string strPreviousKey;
    std::string strCursorAfter;
    for (std::size_t nIndex = 0; nIndex < page.m_vEntries.size(); ++nIndex) {
        if (nScanned >= kCtTraceMaxScannedTasks) {
            bHasMore = true;
            bTruncated = true;
            strCursorAfter = strLastKey;
            break;
        }
        const MetaStateReadSnapshot::Entry &entry = page.m_vEntries[nIndex];
        Json jsState;
        try {
            jsState = parseJsonStrict(entry.m_strValue, "collection task state");
        } catch (const std::exception &) {
            return ctError(503, "database_unavailable", "采集任务记录读取不完整");
        }
        if (!jsState.is_object() ||
            ctStringField(jsState, "project_id") != strProject ||
            ctStringField(jsState, "collection_task_id").empty()) {
            return ctError(503, "database_unavailable", "采集任务记录读取不完整");
        }
        strLastKey = entry.m_strKey;
        ++nScanned;
        const CtTraceTaskMatchResult match = ctTraceMatchTaskPlan(jsState, plan);
        if (match.m_eMatch == CtTraceTaskMatch::kError) {
            return ctError(ctHttpStatus(match.m_strCode), match.m_strCode,
                           match.m_strMessage, match.m_jsDetails);
        }
        bool bConfirmedTask = false;
        if (match.m_eMatch == CtTraceTaskMatch::kMatch) {
            if (!ctTaskMigrated(jsState) && !ctTaskRef(jsState).is_object()) {
                // 计划来源存在但任务尚未确认：没有固定任务修订，跳过而不是伪造 r1。
                bConfirmedTask = false;
            } else {
                bConfirmedTask = true;
            }
        }
        if (!bConfirmedTask) {
            strPreviousKey = entry.m_strKey;
            continue;
        }
        // 页已填满后再遇到匹配任务：只用于判断 has_more，不放进本页。续扫游标停在该
        // 任务前一条原始键，下一页从它之后开始，正好重新读到这个匹配任务。
        if (nMatched >= nLimit) {
            bHasMore = true;
            strCursorAfter = strPreviousKey;
            break;
        }
        const Json jsSource = ctObjectField(jsState, "source");
        CtOutcome appended = ctTraceAppendTask(
            snapshot, strProject, plan, jsState, jsSource, jsNodes, jsEdges,
            nTaskRevisions, nOrders, nClosures, nUnboundLegacyOrders);
        if (!appended.m_bOk) {
            return ctError(ctHttpStatus(appended.m_strCode), appended.m_strCode,
                           appended.m_strMessage, appended.m_jsDetails);
        }
        ++nMatched;
        strPreviousKey = entry.m_strKey;
    }
    if (!bHasMore && page.m_bTruncated) {
        bHasMore = true;
        bTruncated = true;
        strCursorAfter = strLastKey;
    }
    // 原生一致性检查：整页读完后重新捕获一次快照，恢复代次变化说明读期间发生过
    // 整体快照安装；关闭中则新句柄无效。两种情况都不返回混合页。
    const MetaStateReadSnapshot snapshotAfter = meta.beginReadSnapshot();
    if (!snapshotAfter.valid() ||
        snapshotAfter.restoreEpoch() != snapshot.restoreEpoch()) {
        return ctError(503, "snapshot_changed",
                       "追溯读取期间元数据快照已被整体恢复或关闭");
    }
    if (bHasMore && strCursorAfter.empty()) {
        return ctError(503, "database_unavailable", "追溯游标缺少续扫位置");
    }
    Json jsCounts = {{"tasks", nMatched},
                     {"task_revisions", nTaskRevisions},
                     {"execution_orders", nOrders},
                     {"closures", nClosures},
                     {"unbound_legacy_orders", nUnboundLegacyOrders},
                     {"nodes", static_cast<uint64_t>(jsNodes.size())},
                     {"edges", static_cast<uint64_t>(jsEdges.size())}};
    Json jsResponse = {
        {"schema_version", 1},
        {"kind", "collection_trace"},
        {"root", plan.m_strNodeId},
        {"nodes", std::move(jsNodes)},
        {"edges", std::move(jsEdges)},
        {"pagination",
         {{"limit", nLimit},
          {"scanned_task_count", nScanned},
          {"matched_task_count", nMatched},
          {"has_more", bHasMore},
          {"next_cursor",
           bHasMore ? Json(ctTraceEncodeCursor(strProject, plan, strCursorAfter))
                    : Json(nullptr)},
          {"truncated", bTruncated},
          {"complete", !bHasMore},
          {"page_complete", !bHasMore},
          {"cursor_binds",
           Json::array({"project", "plan_id", "revision", "plan_sha256",
                        "after_key"})}}},
        {"limits",
         {{"max_tasks_per_page", kCtTraceMaxTasksPerPage},
          {"max_scanned_tasks", kCtTraceMaxScannedTasks},
          {"max_revisions_per_task", kCtMaxRevisions},
          {"max_orders_per_task", kCtMaxOrders},
          {"max_closures_per_task", kCtMaxClosures},
          {"max_plan_events", kCtTraceMaxPlanEvents},
          {"max_nodes_per_page", kCtTraceMaxPageNodes}}},
        {"counts", std::move(jsCounts)},
        {"gaps",
         {{"unbound_legacy_orders", nUnboundLegacyOrders},
          {"unbound_legacy_closures", uint64_t{0}},
          {"note", "旧执行单无 collection_task_ref 时仅在固定 ref 摘要可由 r1 引用重算证明时绑定，否则保留未绑定"}
          }},
        {"consistency",
         {{"mode", "rocksdb_snapshot"},
          {"snapshot_scope", "single_http_page"},
          {"cross_request_snapshot", false},
          {"cross_page_consistency", "not_guaranteed"},
          {"restore_epoch", snapshot.restoreEpoch()},
          {"commit_index", snapshot.commitIndex()},
          {"term", snapshot.term()}}},
        {"projections",
         {{"plan_revision_body", "frozen"},
          {"plan_revision_status", "live"},
          {"task_revision_requirements", "frozen"},
          {"task_revision_lifecycle", "live"},
          {"execution_order_requirements", "frozen"},
          {"execution_order_state", "live"},
          {"closure", "frozen"}}},
        {"training_usage", {{"status", "unknown"}, {"verified", false}}},
        {"read_only", true}};
    EngineResult result{200, std::move(jsResponse)};
    result.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
    return result;
}


}  // namespace

bool readOpenCollectionScopes(MetaState &meta, const std::string &strProject,
                              std::set<std::pair<std::string, std::string>> &setScopes,
                              const Json *pPlanRef, bool bStrictOrderScope) {
    constexpr std::size_t kTaskScanPageSize = 128;
    const std::string strPrefix = ctStatePrefix(strProject);
    std::string strCursor;
    while (true) {
        const MetaState::ScanPage page = meta.scanGenericWithKeysFrom(
            MetaState::cfMeta(), strPrefix, strCursor, kTaskScanPageSize);
        if (page.m_bError) return false;
        for (const MetaState::RawEntry &entry : page.m_vEntries) {
            Json jsState;
            try {
                jsState = parseJsonStrict(entry.m_strValue, "collection task state");
            } catch (const std::exception &) {
                return false;
            }
            if (!jsState.is_object() || ctStringField(jsState, "project_id") != strProject) {
                return false;
            }
            if (pPlanRef != nullptr &&
                !ctExactFixedRef(ctObjectField(ctObjectField(jsState,
                                                             "recollection_allocation"),
                                              "plan_ref"), *pPlanRef)) {
                strCursor = entry.m_strKey;
                continue;
            }
            const std::string strStatus = ctStringField(jsState, "status");
            if (strStatus == "draft" || (!bStrictOrderScope && strStatus == "completed")) {
                strCursor = entry.m_strKey;
                continue;
            }
            // cv>=49（及只读严格核对）：无论已结项还是已取消，只要存在未安全结清的
            // 执行单或 pending 回流，都不得释放该（任务, 场景）采集范围。
            // 历史 <=48 重放保持旧语义（忽略 completed；cancelled 只按可否请求取消判）。
            if (strStatus == "completed" || strStatus == "cancelled") {
                const std::string strCollectionTaskId =
                    ctStringField(jsState, "collection_task_id");
                if (strCollectionTaskId.empty()) return false;
                const CtPendingReturnScan ePending =
                    ctScanPendingReturns(meta, strProject, strCollectionTaskId);
                if (ePending == CtPendingReturnScan::kError) return false;
                if (ePending == CtPendingReturnScan::kNone) {
                    std::vector<Json> vOrders;
                    if (!ctScanRecords(meta,
                                       ctOrderPrefix(strProject, strCollectionTaskId),
                                       "collection task order", kCtMaxOrders, vOrders)) {
                        return false;
                    }
                    const bool bSettled = bStrictOrderScope
                        ? std::all_of(
                              vOrders.begin(), vOrders.end(), [&](const Json &jsOrder) {
                                  return ctOrderSafelySettled(meta, strProject,
                                                              strCollectionTaskId, jsOrder);
                              })
                        : std::none_of(
                              vOrders.begin(), vOrders.end(), [&](const Json &jsOrder) {
                                  return ctOrderCanRequestCancel(jsOrder);
                              });
                    if (bSettled) {
                        strCursor = entry.m_strKey;
                        continue;
                    }
                }
            }
            const std::string strTaskId = ctStringField(jsState, "task_id");
            const std::string strSceneId = ctStringField(jsState, "scene_id");
            if (strTaskId.empty() || strSceneId.empty()) return false;
            setScopes.emplace(strTaskId, strSceneId);
            strCursor = entry.m_strKey;
        }
        if (!page.m_bTruncated) break;
        if (page.m_vEntries.empty()) return false;
    }
    return true;
}

// ---- 计划取消前的采集结算核对（cv42） ----
//
// 只读扫描该项目下绑定精确 plan_ref 的采集任务。任何绑定该计划的活跃任务、未处置
// 执行单、pending 回流、待处理交付、没有最终反馈回执的合格批次，以及没有安全释放
// 的取消任务都视为未结清。扫描/记录损坏一律返回 false，由调用方失败关闭。
namespace {

bool ctSettlementCreditRecordMatches(MetaState &meta, const std::string &strProject,
                                     const std::string &strTaskId,
                                     const Json &jsPlanRef, const Json &jsClosure,
                                     const std::string &strBatchId,
                                     const std::vector<Json> &vExpectedEpisodes,
                                     const Json &jsReceipt, bool &bUnsettled) {
    uint64_t u64RecordSeq = 0;
    const uint64_t u64PlanRevision = ctUnsignedField(jsPlanRef, "revision");
    const std::string strPlanId = ctStringField(jsPlanRef, "plan_id");
    if (!ctJsonUnsigned(jsReceipt.value("record_seq", Json()), u64RecordSeq) ||
        u64RecordSeq == 0 || u64PlanRevision == 0 || strPlanId.empty()) {
        return false;
    }
    const std::string strRecordKey =
        "active-learning/record/" + ctSeg(strProject) + "/" + ctSeg(strPlanId) + "/" +
        ctPad20(u64PlanRevision) + "/" + ctPad20(u64RecordSeq);
    const auto optAlRecord = ctReadRecord(meta, strRecordKey, "active learning recollection record");
    if (!optAlRecord.has_value()) return false;
    const Json jsOrigin = optAlRecord->value("collection_feedback_origin", Json::object());
    const Json jsCredit = optAlRecord->value("credit", Json::object());
    const Json jsCredited = jsCredit.value("credited", Json::array());
    const Json jsPreparedRecord = optAlRecord->value("record", Json::object());
    const uint64_t u64TaskRevision = ctRevisionOfRef(
        jsClosure.value("task_ref", Json()), 1);
    if (ctStringField(*optAlRecord, "project_id") != strProject ||
        ctStringField(*optAlRecord, "plan_id") != strPlanId ||
        ctUnsignedField(*optAlRecord, "revision") != u64PlanRevision ||
        ctStringField(*optAlRecord, "kind") != "recollection" ||
        !ctBoolField(*optAlRecord, "counts_toward_target") ||
        ctStringField(jsOrigin, "collection_task_id") != strTaskId ||
        ctUnsignedField(jsOrigin, "collection_task_revision") != u64TaskRevision ||
        ctStringField(jsOrigin, "closure_id") != ctStringField(jsClosure, "closure_id") ||
        ctStringField(jsOrigin, "collection_batch_id") != strBatchId ||
        ctStringField(jsPreparedRecord, "result_id") !=
            ctStringField(jsReceipt, "result_id") ||
        ctUnsignedField(jsPreparedRecord, "revision") !=
            ctUnsignedField(jsReceipt, "result_revision") ||
        !jsCredited.is_array() ||
        !ctSameFixedArtifact(ctObjectField(jsPreparedRecord, "artifact"),
                             ctObjectField(jsReceipt, "artifact"))) {
        return false;
    }
    std::map<std::string, Json> mapCredited;
    for (const Json &jsEntry : jsCredited) {
        const std::string strEpisodeId = ctStringField(jsEntry, "episode_id");
        if (strEpisodeId.empty() || mapCredited.contains(strEpisodeId)) return false;
        mapCredited[strEpisodeId] = jsEntry;
    }
    if (mapCredited.size() != vExpectedEpisodes.size()) {
        bUnsettled = true;
        return true;
    }
    for (const Json &jsEpisode : vExpectedEpisodes) {
        const std::string strEpisodeId = ctStringField(jsEpisode, "episode_id");
        const auto iterCredit = mapCredited.find(strEpisodeId);
        if (iterCredit == mapCredited.end() ||
            ctStringField(iterCredit->second, "source_group_id") !=
                ctStringField(jsEpisode, "source_group_id") ||
            ctStringField(iterCredit->second, "collection_batch_id") != strBatchId ||
            ctStringField(iterCredit->second, "task_id") != ctStringField(jsEpisode, "task_id") ||
            ctStringField(iterCredit->second, "scene_id") != ctStringField(jsEpisode, "scene_id") ||
            ctStringField(iterCredit->second, "started_at") !=
                ctStringField(jsEpisode, "started_at") ||
            ctStringField(iterCredit->second, "result_id") != ctStringField(jsReceipt, "result_id") ||
            ctUnsignedField(iterCredit->second, "result_revision") !=
                ctUnsignedField(jsReceipt, "result_revision") ||
            !ctBoolField(iterCredit->second, "counts_toward_target")) {
            bUnsettled = true;
            return true;
        }
    }
    return true;
}

bool ctSettlementClosureReceiptsSettled(MetaState &meta, const std::string &strProject,
                                        const std::string &strTaskId,
                                        const Json &jsPlanRef, const Json &jsClosure,
                                        bool &bUnsettled) {
    const std::string strClosureId = ctStringField(jsClosure, "closure_id");
    const uint64_t u64ClosureSeq = ctUnsignedField(jsClosure, "closure_seq");
    if (!ctIsTaskId(strClosureId) || u64ClosureSeq == 0) return false;
    const auto optEvidence = ctReadRecord(
        meta, ctClosureEvidenceKey(strProject, strTaskId, u64ClosureSeq),
        "collection closure evidence");
    if (!optEvidence.has_value()) return false;
    const Json jsEpisodes = optEvidence->value("episodes", Json());
    if (!jsEpisodes.is_array() ||
        sha256Hex(canonicalJson(jsEpisodes)) !=
            ctStringField(jsClosure, "episode_evidence_sha256")) {
        return false;
    }
    const uint64_t u64Revision = ctRevisionOfRef(
        jsClosure.value("task_ref", Json()), 1);
    std::map<std::string, std::vector<Json>> mapQualifiedByBatch;
    for (const Json &jsEpisode : jsEpisodes) {
        if (!jsEpisode.is_object()) return false;
        const bool bDelivered = ctBoolField(jsEpisode, "delivered");
        if (!bDelivered) {
            if (ctStringField(jsEpisode, "recording_status") == "saved") {
                bUnsettled = true;
            }
            continue;
        }
        const std::string strQualification =
            ctStringField(jsEpisode, "qualification");
        if (strQualification == "rejected" || strQualification == "excluded") {
            continue;
        }
        if (strQualification != "qualified") {
            bUnsettled = true;
            continue;
        }
        const std::string strBatchId =
            ctStringField(jsEpisode, "collection_batch_id");
        if (strBatchId.empty()) {
            bUnsettled = true;
            continue;
        }
        mapQualifiedByBatch[strBatchId].push_back(jsEpisode);
    }
    for (const auto &[strBatchId, vExpectedEpisodes] : mapQualifiedByBatch) {
        const auto optReceipt = ctReadRecord(
            meta,
            ctPlanFeedbackReceiptKey(strProject, strTaskId, u64Revision,
                                     strClosureId, strBatchId),
            "collection plan feedback receipt");
        if (!optReceipt.has_value()) {
            bUnsettled = true;
            continue;
        }
        if (ctStringField(*optReceipt, "project_id") != strProject ||
            ctStringField(*optReceipt, "collection_task_id") != strTaskId ||
            ctStringField(*optReceipt, "closure_id") != strClosureId ||
            ctStringField(*optReceipt, "batch_id") != strBatchId ||
            ctStringField(*optReceipt, "status") != "accepted" ||
            !ctExactFixedRef(ctObjectField(*optReceipt, "plan_ref"), jsPlanRef)) {
            return false;
        }
        if (!ctSettlementCreditRecordMatches(meta, strProject, strTaskId,
                                             jsPlanRef, jsClosure, strBatchId,
                                             vExpectedEpisodes, *optReceipt,
                                             bUnsettled)) {
            return false;
        }
    }
    return true;
}

bool ctUnsettledTaskHasUnsafeDeliveries(const CtCollections &collections) {
    for (const Json &jsEpisode : collections.m_vEpisodes) {
        if (!ctBoolField(jsEpisode, "delivered")) {
            if (ctStringField(jsEpisode, "recording_status") == "saved") return true;
            continue;
        }
        const std::string strQualification =
            ctStringField(jsEpisode, "qualification");
        if (strQualification != "rejected" && strQualification != "excluded") {
            return true;
        }
    }
    return false;
}

bool ctUnsettledTaskScan(MetaState &meta, const std::string &strProject,
                         const Json &jsPlanRef, const Json &jsState,
                         bool &bUnsettled) {
    const std::string strTaskId = ctStringField(jsState, "collection_task_id");
    const std::string strStatus = ctStringField(jsState, "status");
    if (!ctIsTaskId(strTaskId)) return false;
    const Json jsMarker = jsState.value("recollection_allocation", Json());
    if (!ctValidRecollectionMarker(jsMarker) ||
        !ctExactFixedRef(ctObjectField(jsMarker, "plan_ref"), jsPlanRef)) {
        return false;
    }
    switch (ctScanPendingReturns(meta, strProject, strTaskId)) {
        case CtPendingReturnScan::kError:
            return false;
        case CtPendingReturnScan::kSome:
            bUnsettled = true;
            break;
        case CtPendingReturnScan::kNone:
            break;
    }
    if (strStatus == "draft") return false;
    if (strStatus == "confirmed" || strStatus == "in_progress" ||
        strStatus == "pending_acceptance") {
        bUnsettled = true;
        return true;
    }
    CtCollections collections;
    if (!ctLoadCollections(meta, strProject, strTaskId, collections)) return false;
    for (const Json &jsOrder : collections.m_vOrders) {
        if (!ctOrderSafelySettled(meta, strProject, strTaskId, jsOrder)) {
            bUnsettled = true;
        }
    }
    if (strStatus == "cancelled") {
        std::string strMode;
        uint64_t u64Released = 0;
        const bool bHasSettlement = jsState.contains("recollection_settlement");
        if (!ctSettlementRecordValid(jsState, jsMarker, strProject, strMode,
                                     u64Released)) {
            return false;
        }
        if (!bHasSettlement) {
            // 旧正常取消没有释放额度；必须由 cv42 结算修复后才能取消计划。
            bUnsettled = true;
        } else if (strMode != "cancel" ||
                   u64Released != ctUnsignedField(jsMarker, "target_count")) {
            return false;
        }
        if (ctUnsettledTaskHasUnsafeDeliveries(collections)) bUnsettled = true;
        return true;
    }
    if (strStatus != "completed") return false;
    std::string strMode;
    uint64_t u64Released = 0;
    if (!ctSettlementRecordValid(jsState, jsMarker, strProject, strMode,
                                 u64Released)) {
        return false;
    }
    if (jsState.contains("recollection_settlement") && strMode == "cancel") {
        return false;
    }
    if (ctUnsignedField(jsState, "target_met") == 0 &&
        !jsState.contains("recollection_settlement")) {
        return false;
    }
    if (collections.m_vClosures.empty()) return false;
    for (const Json &jsClosure : collections.m_vClosures) {
        if (!ctSettlementClosureReceiptsSettled(meta, strProject, strTaskId,
                                                jsPlanRef, jsClosure,
                                                bUnsettled)) {
            return false;
        }
    }
    return true;
}

}  // namespace

bool readUnsettledRecollectionTasks(MetaState &meta, const std::string &strProject,
                                    const Json &jsPlanRef, bool &bUnsettled) {
    bUnsettled = false;
    const std::string strPlanId = ctStringField(jsPlanRef, "plan_id");
    if (!ctValidText(strPlanId, kCtMaxIdBytes, false) ||
        ctUnsignedField(jsPlanRef, "revision") == 0 ||
        !ctIsSha256(ctStringField(jsPlanRef, "sha256"))) {
        return false;
    }
    const std::string strPrefix = ctStatePrefix(strProject);
    std::string strCursor;
    while (true) {
        const MetaState::ScanPage page = meta.scanGenericWithKeysFrom(
            MetaState::cfMeta(), strPrefix, strCursor, 128);
        if (page.m_bError) return false;
        for (const MetaState::RawEntry &entry : page.m_vEntries) {
            Json jsState;
            try {
                jsState = parseJsonStrict(entry.m_strValue, "collection task state");
            } catch (const std::exception &) {
                return false;
            }
            strCursor = entry.m_strKey;
            if (!jsState.is_object() || ctStringField(jsState, "project_id") != strProject) {
                return false;
            }
            if (!jsState.contains("recollection_allocation")) continue;
            const Json jsMarker = jsState.value("recollection_allocation", Json());
            if (!ctValidRecollectionMarker(jsMarker)) return false;
            if (!ctExactFixedRef(ctObjectField(jsMarker, "plan_ref"), jsPlanRef)) {
                continue;
            }
            if (!ctUnsettledTaskScan(meta, strProject, jsPlanRef, jsState, bUnsettled)) {
                return false;
            }
        }
        if (!page.m_bTruncated) return true;
        if (page.m_vEntries.empty()) return false;
    }
}

bool readRecollectionTaskSummary(MetaState &meta, const std::string &strProject,
                                const Json &jsPlanRef, Json &jsSummary) {
    jsSummary = Json::object();
    const std::string strPlanId = ctStringField(jsPlanRef, "plan_id");
    if (!ctValidText(strProject, kCtMaxIdBytes, false) ||
        !ctIsTaskId(strPlanId) || ctUnsignedField(jsPlanRef, "revision") == 0 ||
        !ctIsSha256(ctStringField(jsPlanRef, "sha256"))) {
        return false;
    }
    constexpr std::size_t kMaxSummaryItems = 128;
    Json jsItems = Json::array();
    std::uint64_t u64MatchingTasks = 0;
    std::uint64_t u64SettledTasks = 0;
    std::uint64_t u64UnsettledTasks = 0;
    bool bUnsettled = false;
    const std::string strPrefix = ctStatePrefix(strProject);
    std::string strCursor;
    while (true) {
        const MetaState::ScanPage page = meta.scanGenericWithKeysFrom(
            MetaState::cfMeta(), strPrefix, strCursor, 128);
        if (page.m_bError) return false;
        for (const MetaState::RawEntry &entry : page.m_vEntries) {
        Json jsState;
        try {
            jsState = parseJsonStrict(entry.m_strValue, "collection task state");
        } catch (const std::exception &) {
            return false;
        }
        strCursor = entry.m_strKey;
        if (!jsState.is_object() || ctStringField(jsState, "project_id") != strProject) return false;
        if (!jsState.contains("recollection_allocation")) continue;
        const Json jsMarker = jsState.value("recollection_allocation", Json());
        if (!ctValidRecollectionMarker(jsMarker)) return false;
        if (!ctExactFixedRef(ctObjectField(jsMarker, "plan_ref"), jsPlanRef)) continue;
        ++u64MatchingTasks;
        bUnsettled = false;
        if (!ctUnsettledTaskScan(meta, strProject, jsPlanRef, jsState, bUnsettled)) {
            return false;
        }
        if (bUnsettled) {
            ++u64UnsettledTasks;
        } else {
            ++u64SettledTasks;
        }
        if (jsItems.size() >= kMaxSummaryItems) continue;
        CtCollections collections;
        if (!ctLoadCollections(meta, strProject,
                               ctStringField(jsState, "collection_task_id"), collections)) {
            return false;
        }
        Json jsClosures = Json::array();
        for (const Json &jsClosure : collections.m_vClosures) {
            jsClosures.push_back({
                {"closure_id", ctStringField(jsClosure, "closure_id")},
                {"at", ctStringField(jsClosure, "at")},
                {"target_met", ctBoolField(jsClosure, "target_met")},
                {"counts", jsClosure.value("counts", Json::object())},
                {"recollection_settlement",
                 jsClosure.value("recollection_settlement", Json(nullptr))}});
        }
        jsItems.push_back({
            {"collection_task_id", ctStringField(jsState, "collection_task_id")},
            {"task_id", ctStringField(jsState, "task_id")},
            {"scene_id", ctStringField(jsState, "scene_id")},
            {"status", ctStringField(jsState, "status")},
            {"target_count", ctUnsignedField(jsMarker, "target_count")},
            {"allocation", jsMarker},
            {"settlement", jsState.value("recollection_settlement", Json(nullptr))},
            {"unsettled", bUnsettled},
            {"closures", std::move(jsClosures)}});
        }
        if (!page.m_bTruncated) break;
        if (page.m_vEntries.empty()) return false;
    }
    const bool bTruncated = u64MatchingTasks > kMaxSummaryItems;
    jsSummary = {
        {"status", "available"},
        {"plan_ref", jsPlanRef},
        {"task_count", u64MatchingTasks},
        {"settled_task_count", u64SettledTasks},
        {"unsettled_task_count", u64UnsettledTasks},
        {"items", std::move(jsItems)},
        {"truncated", bTruncated},
        {"max_items", static_cast<std::uint64_t>(kMaxSummaryItems)}};
    return true;
}

bool DistributedEngine::collectionTaskEnabled() {
    if (m_meta == nullptr || m_raft == nullptr) return false;
    if (!m_raft->isVoter()) return false;
    if (onCommandVersion() < cmd::kCollectionTaskCommandVersion) return false;
    const RaftNode::LineageAppendContext context = m_raft->lineageAppendContext();
    if (context.m_u64ConfPendingIndex != 0) return false;
    // Leader 必须按当前成员能力作答：已应用水位只证明历史曾达成 cv17，不证明当前
    // 上任 Leader 的 peer 表仍支持或已收敛；cv17 没有 cv8 那种“已激活”豁免，不能
    // 用本地水位替未知/低版本成员投票。Follower 没有 peer 能力表，保留已应用水位作为
    // 本地证明；真正的提交门控仍在 Leader 的 commandVersionAcceptedForSubmission。
    if (!m_raft->isLeader() &&
        m_meta->maxCommandVersion() >= cmd::kCollectionTaskCommandVersion) {
        return true;
    }
    return commandVersionAcceptedByPeers(cmd::kCollectionTaskCommandVersion);
}

bool DistributedEngine::collectionTaskRevisionsEnabled() {
    if (m_meta == nullptr || m_raft == nullptr) return false;
    if (!m_raft->isVoter()) return false;
    if (onCommandVersion() < cmd::kCollectionTaskV2CommandVersion) return false;
    const RaftNode::LineageAppendContext context = m_raft->lineageAppendContext();
    if (context.m_u64ConfPendingIndex != 0) return false;
    if (!m_raft->isLeader() &&
        m_meta->maxCommandVersion() >= cmd::kCollectionTaskV2CommandVersion) {
        return true;
    }
    return commandVersionAcceptedByPeers(cmd::kCollectionTaskV2CommandVersion);
}

bool DistributedEngine::collectionTaskPlanEnabled() {
    if (m_meta == nullptr || m_raft == nullptr) return false;
    if (!m_raft->isVoter()) return false;
    if (onCommandVersion() < cmd::kCollectionTaskPlanCommandVersion) return false;
    const RaftNode::LineageAppendContext context = m_raft->lineageAppendContext();
    if (context.m_u64ConfPendingIndex != 0) return false;
    if (!m_raft->isLeader() &&
        m_meta->maxCommandVersion() >= cmd::kCollectionTaskPlanCommandVersion) {
        return true;
    }
    return commandVersionAcceptedByPeers(cmd::kCollectionTaskPlanCommandVersion);
}

bool DistributedEngine::collectionTaskAttributionEnabled() {
    if (m_meta == nullptr || m_raft == nullptr) return false;
    if (!m_raft->isVoter()) return false;
    if (onCommandVersion() < cmd::kCollectionTaskAttributionCommandVersion) return false;
    const RaftNode::LineageAppendContext context = m_raft->lineageAppendContext();
    if (context.m_u64ConfPendingIndex != 0) return false;
    if (!m_raft->isLeader() &&
        m_meta->maxCommandVersion() >= cmd::kCollectionTaskAttributionCommandVersion) {
        return true;
    }
    return commandVersionAcceptedByPeers(cmd::kCollectionTaskAttributionCommandVersion);
}

bool DistributedEngine::collectionTaskAttributionV2Enabled() {
    if (m_meta == nullptr || m_raft == nullptr) return false;
    if (!m_raft->isVoter()) return false;
    if (onCommandVersion() < cmd::kCollectionTaskAttributionV2CommandVersion) return false;
    const RaftNode::LineageAppendContext context = m_raft->lineageAppendContext();
    if (context.m_u64ConfPendingIndex != 0) return false;
    if (!m_raft->isLeader() &&
        m_meta->maxCommandVersion() >=
            cmd::kCollectionTaskAttributionV2CommandVersion) {
        return true;
    }
    return commandVersionAcceptedByPeers(
        cmd::kCollectionTaskAttributionV2CommandVersion);
}

// ---- 唯一入口 ----

EngineResult DistributedEngine::collectionTaskRequest(
    const std::string &strProjectId, const std::string &strUserId,
    const std::string &strSessionDigest, const std::string &strOperation,
    const std::string &strIdempotencyKey, const Json &jsInput) {
    if (strProjectId.empty()) {
        return ctError(403, "project_required", "需要当前项目");
    }
    const std::string strCanonical = ctCanonicalOperation(strOperation);
    if (!ctReadOperations().contains(strCanonical) &&
        !ctWriteOperations().contains(strCanonical)) {
        return ctError(404, "not_found", "未知采集任务操作");
    }
    if (!jsInput.is_object()) {
        return ctError(400, "invalid_request", "请求正文必须是 JSON 对象");
    }
    if (!ensureFreshRead()) {
        return ctError(503, "database_unavailable", "元数据尚未跟上主节点，请重试");
    }
    const int64_t i64Now = epochMsNow();
    const auto fnRecollectionSettlementEnabled = [&]() -> bool {
        if (m_meta == nullptr || m_raft == nullptr || !m_raft->isVoter()) return false;
        // 复用 cv23 完成生命周期的门控，再叠加 cv42 的版本与在途成员检查。
        if (!collectionTaskCompletionV1Enabled()) return false;
        if (onCommandVersion() < cmd::kRecollectionSettlementCommandVersion) return false;
        const RaftNode::LineageAppendContext context = m_raft->lineageAppendContext();
        if (context.m_u64ConfPendingIndex != 0) return false;
        if (!m_raft->isLeader() &&
            m_meta->maxCommandVersion() >= cmd::kRecollectionSettlementCommandVersion) {
            return true;
        }
        return commandVersionAcceptedByPeers(
            cmd::kRecollectionSettlementCommandVersion);
    };
    const auto fnRecollectionStrictCloseEnabled = [&]() -> bool {
        if (!fnRecollectionSettlementEnabled()) return false;
        if (onCommandVersion() < cmd::kRecollectionStrictCloseCommandVersion) return false;
        const RaftNode::LineageAppendContext context = m_raft->lineageAppendContext();
        if (context.m_u64ConfPendingIndex != 0) return false;
        if (!m_raft->isLeader() &&
            m_meta->maxCommandVersion() >= cmd::kRecollectionStrictCloseCommandVersion) {
            return true;
        }
        return commandVersionAcceptedByPeers(
            cmd::kRecollectionStrictCloseCommandVersion);
    };
    const bool bWrite = ctWriteOperations().contains(strCanonical);
    const bool bCanManage =
        workflowActorAllowed(strProjectId, strUserId, strSessionDigest, "data.manage", i64Now);
    if (bWrite) {
        if (!bCanManage) {
            return ctError(403, "forbidden", "没有执行此操作的项目写权限");
        }
        if (strIdempotencyKey.empty()) {
            return ctError(400, "invalid_request", "缺少 Idempotency-Key");
        }
        try {
            validateIdempotencyKey(strIdempotencyKey);
        } catch (const Error &errorKey) {
            return ctError(400, "invalid_request", errorKey.what());
        }
    } else if (!bCanManage &&
               !workflowActorAllowed(strProjectId, strUserId, strSessionDigest, "data.read",
                                     i64Now)) {
        return ctError(403, "forbidden", "没有读取此项目数据的权限");
    }

    if (!bWrite) {
        if (strCanonical == "capability") {
            const bool bEnabled = collectionTaskEnabled();
            EngineResult result{
                200,
                {{"enabled", bEnabled},
                 // 出站/回流交接与 cv=17 同批交付；旧实现只提供 P0 人工任务时
                 // 这里必须为 false，Web 才不会展示必然 404 的交接入口。
                 {"handover_enabled", bEnabled},
                 {"revisions_enabled", collectionTaskRevisionsEnabled()},
                 {"order_lifecycle_enabled", collectionTaskRevisionsEnabled()},
                 {"plan_source_enabled", collectionTaskPlanEnabled()},
                 {"plan_feedback_enabled", collectionTaskPlanEnabled()},
                 {"attribution_enabled", collectionTaskAttributionEnabled()},
                 // 归属 resolve/credit 已接通 Leader 字节级复核 + cv21 降级拦截；
                 // 能力严格按命令版本/Raft 成员/conf 状态门控，不硬编码、不无条件开启。
                 {"attribution_resolve_enabled",
                  collectionTaskAttributionV2Enabled()},
                 // 增量能力：receipt_item 也可按服务端已核验证据 pin 纠正错误上报
                 // 任务/执行单；与 cv21 resolve 同一版本/Raft/conf 门控，旧服务不带此键。
                 {"attribution_receipt_resolve_enabled",
                  collectionTaskAttributionV2Enabled()},
                 // 执行单 reported_done 汇总（cv22）只在全部成员支持后开放；
                 // 未知/旧事件保持 null/unknown，不把声明当验收或训练结论。
                 {"order_report_enabled",
                  collectionTaskEnabled() && collectionTaskOrderReportV1Enabled()},
                 // 完成生命周期、pending 回流与观察导出（cv23）：显式返回 true/false，
                 // Web 只在 true 时展示入口；不依靠请求成功推断支持。
                 {"task_lifecycle_enabled",
                  collectionTaskEnabled() && collectionTaskCompletionV1Enabled()},
                 {"pending_returns_enabled",
                  collectionTaskEnabled() && collectionTaskCompletionV1Enabled()},
                 {"observation_export_enabled",
                  collectionTaskEnabled() && collectionTaskCompletionV1Enabled()},
                 // 复采结算（cv42）：取消/缺额结项与额度释放。沿用完成生命周期
                 // 门控并额外要求当前命令版本、在途成员与实际成员能力均支持 cv42。
                 {"recollection_settlement_enabled",
                  fnRecollectionSettlementEnabled()},
                 {"limits",
                  {{"max_return_episodes", static_cast<uint64_t>(kCtMaxReturnEpisodes)},
                   {"max_return_files", static_cast<uint64_t>(kCtMaxReturnFiles)},
                   {"max_execution_events",
                    static_cast<uint64_t>(kCtMaxExecutionEvents)},
                   {"max_transfer_id_bytes",
                    static_cast<uint64_t>(kCtMaxTransferIdBytes)},
                   {"max_revisions", static_cast<uint64_t>(kCtMaxRevisions)},
                   {"max_order_chain", static_cast<uint64_t>(kCtMaxOrders)}}}}};
            result.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
            return result;
        }
        if (strCanonical == "collection-trace") {
            return ctCollectionTraceRead(*m_meta, strProjectId, jsInput);
        }
        if (strCanonical == "handover-list" || strCanonical == "return-list") {
            const bool bReturn = strCanonical == "return-list";
            const std::string strTaskId = ctStringField(jsInput, "collection_task_id");
            const uint64_t u64Limit = jsInput.contains("limit")
                ? ctUnsignedField(jsInput, "limit") : kCtDefaultListLimit;
            if (u64Limit == 0 || u64Limit > kCtMaxListLimit) {
                return ctError(400, "invalid_request", "limit 必须在 1..200 之间");
            }
            const std::string strBinding = sha256Hex(
                strProjectId + "/" + strTaskId + "/" + strCanonical) + ":";
            unsigned nPhase = 0;
            std::string strAfterId;
            const std::string strCursor = ctStringField(jsInput, "cursor");
            if (!strCursor.empty()) {
                std::string strRaw;
                if (!base64UrlDecode(strCursor, strRaw) ||
                    !strRaw.starts_with(strBinding) || strRaw.size() <= strBinding.size()) {
                    return ctError(400, "invalid_request", "cursor 无效或与当前任务列表不匹配");
                }
                const char chPhase = strRaw[strBinding.size()];
                strAfterId = strRaw.substr(strBinding.size() + 1);
                if ((chPhase != '0' && !(bReturn && chPhase == '1')) ||
                    (!strAfterId.empty() && !ctValidTransferId(strAfterId))) {
                    return ctError(400, "invalid_request", "cursor 无效");
                }
                nPhase = chPhase == '0' ? 0U : 1U;
            }
            const auto snapshot = m_meta->beginReadSnapshot();
            std::string strValue;
            using Lookup = MetaStateReadSnapshot::LookupStatus;
            const auto eTask = snapshot.get(MetaState::cfMeta(),
                                            ctStateKey(strProjectId, strTaskId), strValue);
            if (eTask == Lookup::kAbsent) {
                return ctError(404, "not_found", "采集任务不存在");
            }
            const auto fnReadError = [] {
                return ctError(503, "database_unavailable", "交接记录读取不完整");
            };
            if (eTask != Lookup::kOk) return fnReadError();
            try {
                const Json jsTask = parseJsonStrict(strValue, "collection task state");
                if (!jsTask.is_object() ||
                    ctStringField(jsTask, "project_id") != strProjectId ||
                    ctStringField(jsTask, "collection_task_id") != strTaskId) {
                    return fnReadError();
                }
            } catch (const std::exception &) {
                return fnReadError();
            }
            const auto fnPage = [&](Json jsItems, bool bMore) {
                Json jsNext = bMore ? Json(base64UrlEncode(
                    strBinding + std::to_string(nPhase) + strAfterId)) : Json();
                EngineResult result{200, {{"items", std::move(jsItems)},
                                          {"next_cursor", std::move(jsNext)}}};
                result.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
                return result;
            };
            Json jsItems = Json::array();
            for (; nPhase <= (bReturn ? 1U : 0U); ++nPhase, strAfterId.clear()) {
                const bool bPending = nPhase == 1;
                const std::string strPrefix = bPending ? ctReturnPendingPrefix(strProjectId, strTaskId)
                    : ctTransferPrefix(strProjectId, bReturn);
                const auto page = snapshot.scan(MetaState::cfMeta(), strPrefix,
                    strAfterId.empty() ? std::string() : strPrefix + ctSeg(strAfterId), 256);
                if (!page.m_bOk) return fnReadError();
                for (const auto &entry : page.m_vEntries) {
                    if (jsItems.size() == u64Limit) return fnPage(std::move(jsItems), true);
                    try {
                        const Json jsRecord = parseJsonStrict(entry.m_strValue, "collection transfer");
                        const std::string strId = ctStringField(jsRecord, "transfer_id");
                        if (ctStringField(jsRecord, "project_id") != strProjectId ||
                            !ctValidTransferId(strId) || entry.m_strKey != strPrefix + ctSeg(strId)) {
                            return fnReadError();
                        }
                        strAfterId = strId;
                        if (ctStringField(jsRecord, "collection_task_id") != strTaskId) continue;
                        if (bPending) {
                            const auto eFinal = snapshot.get(MetaState::cfMeta(),
                                ctReturnInKey(strProjectId, strId), strValue);
                            if (eFinal == Lookup::kError) return fnReadError();
                            if (eFinal == Lookup::kOk) continue;
                        }
                        Json jsItem = {{"transfer_id", strId},
                                       {"manifest_sha256", ctStringField(jsRecord, "manifest_sha256")}};
                        if (bReturn) {
                            jsItem["status"] = bPending ? "pending_reference"
                                : ctStringField(jsRecord.value("response", Json::object()), "status");
                            jsItem["received_at"] = ctStringField(jsRecord, "received_at");
                        } else {
                            jsItem["execution_order_id"] = ctStringField(jsRecord, "execution_order_id");
                            jsItem["created_at"] = ctStringField(jsRecord, "created_at");
                        }
                        jsItems.push_back(std::move(jsItem));
                    } catch (const std::exception &) {
                        return fnReadError();
                    }
                }
                if (page.m_bTruncated) return fnPage(std::move(jsItems), true);
            }
            return fnPage(std::move(jsItems), false);
        }
        if (strCanonical == "handover-get" || strCanonical == "return-get") {
            const std::string strTaskId = ctStringField(jsInput, "collection_task_id");
            const std::string strTransferId = ctStringField(jsInput, "transfer_id");
            if (!ctValidTransferId(strTransferId)) {
                return ctError(400, "invalid_request", "transfer_id 无效");
            }
            if (!ctReadState(*m_meta, strProjectId, strTaskId).has_value()) {
                return ctError(404, "not_found", "采集任务不存在");
            }
            std::optional<Json> optRecord = strCanonical == "handover-get"
                ? ctReadHandoverOut(*m_meta, strProjectId, strTransferId)
                : ctReadReturnIn(*m_meta, strProjectId, strTransferId);
            // 最终回执优先；尚未提升的 pending_reference 声明按同一 transfer_id 读取，
            // 且仍以路径任务做归属核对。
            Json jsPendingBody;
            bool bPendingBody = false;
            if (!optRecord.has_value() && strCanonical == "return-get") {
                Json jsPending;
                const CtReadStatus ePending = ctReadRecordStatus(
                    *m_meta,
                    ctReturnPendingKey(strProjectId, strTaskId, strTransferId),
                    strProjectId, strTransferId, jsPending);
                if (ePending == CtReadStatus::kError) {
                    return ctError(503, "database_unavailable",
                                   "pending 回流记录不可读");
                }
                if (ePending == CtReadStatus::kOk) {
                    jsPendingBody = ctPendingReturnResponse(jsPending);
                    bPendingBody = true;
                }
            }
            // 交接记录在项目+方向上全局唯一；路径任务仅作为授权后的归属核对，
            // 不匹配时按不存在处理，避免借路径枚举其他任务。
            if (!bPendingBody &&
                (!optRecord.has_value() ||
                 ctStringField(*optRecord, "collection_task_id") != strTaskId)) {
                return ctError(404, "not_found", "交接记录不存在",
                               {{"transfer_id", strTransferId}});
            }
            Json jsBody;
            if (bPendingBody) {
                jsBody = jsPendingBody;
            } else {
                jsBody = optRecord->value("response", Json::object());
                if (!jsBody.is_object() || jsBody.empty()) {
                    jsBody = *optRecord;
                }
            }
            if (strCanonical == "return-get" &&
                ctStringField(jsBody, "status") != "pending_reference" &&
                !jsBody.contains("task_revision")) {
                // 旧 cv17 回执没有修订标签；读取时显式补成 r1，不改写历史记录。
                jsBody["task_revision"] =
                    ctRevisionOfRef(jsBody.value("collection_task_ref", Json()), 1);
                jsBody["revision_label"] = "legacy_default_r1";
            }
            EngineResult result{200, std::move(jsBody)};
            result.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
            return result;
        }
        if (strCanonical == "observation-export") {
            if (!collectionTaskCompletionV1Enabled()) {
                return ctError(503, "cluster_version_too_old",
                               "观察导出需要全部成员支持 cv23");
            }
            const std::string strTaskId = ctStringField(jsInput, "collection_task_id");
            const uint64_t u64Expected = ctUnsignedField(jsInput, "expected_state_version");
            if (u64Expected == 0) {
                return ctError(400, "invalid_request",
                               "expected_state_version 必须是正整数");
            }
            const auto optStateNow = ctReadState(*m_meta, strProjectId, strTaskId);
            if (!optStateNow.has_value()) {
                return ctError(404, "not_found", "采集任务不存在");
            }
            if (ctStringField(*optStateNow, "status") == "cancelled") {
                return ctError(409, "task_cancelled",
                               "任务已取消，观察投影已固定，不提供当前导出");
            }
            if (u64Expected != ctUnsignedField(*optStateNow, "state_version")) {
                return ctError(409, "version_conflict",
                               "任务状态版本已变化，请重新读取后再导出",
                               {{"expected_state_version", u64Expected},
                                {"state_version",
                                 ctUnsignedField(*optStateNow, "state_version")}});
            }
            CtCollections collections;
            if (!ctLoadCollections(*m_meta, strProjectId, strTaskId, collections)) {
                return ctError(503, "database_unavailable",
                               "采集任务记录读取不完整");
            }
            const bool bV2 = ctTaskMigrated(*optStateNow);
            const uint64_t u64Revision = ctActiveRevision(*optStateNow);
            const Json jsTaskRef = bV2
                ? ctRevisionBodyForView(*m_meta, *optStateNow, u64Revision)
                      .value("ref", Json())
                : ctTaskRef(*optStateNow);
            if (!jsTaskRef.is_object()) {
                return ctError(409, "invalid_state", "当前修订缺少固定引用");
            }
            const std::string strSourceDigest =
                ctExportSourceDigest(*optStateNow, collections, u64Revision);
            CtCollections active = bV2
                ? ctFilterCollectionsForRevision(collections, u64Revision)
                : collections;
            Json jsTaskView = *optStateNow;
            Json jsActiveBody = Json::object();
            if (bV2) {
                jsActiveBody = ctRevisionBodyForView(*m_meta, *optStateNow, u64Revision);
                if (jsActiveBody.empty()) {
                    return ctError(409, "invalid_state", "当前修订正文缺失");
                }
                jsTaskView = ctBuildTaskViewForReturn(*optStateNow, jsTaskRef,
                                                      jsActiveBody);
                jsTaskView["confirmed_at"] = ctEffectiveConfirmedAt(
                    *m_meta, *optStateNow, jsActiveBody, u64Revision,
                    ctRevisionLifecycleStatus(*m_meta, *optStateNow, u64Revision));
            }
            const auto fnFindOrder = [&](const std::string &strOrderId) -> const Json * {
                for (const Json &jsOrder : active.m_vOrders) {
                    if (ctStringField(jsOrder, "execution_order_id") == strOrderId) {
                        return &jsOrder;
                    }
                }
                return nullptr;
            };
            const std::string strObservedAt = nowRfc3339();
            Json jsEpisodeIds = Json::array();
            Json jsObservations = Json::array();
            Json jsFreshGuardList = Json::array();
            for (const Json &jsStored : active.m_vEpisodes) {
                const std::string strEpisodeId =
                    ctStringField(jsStored, "episode_id");
                const Json jsArtifact = jsStored.value("artifact", Json());
                if (!ctValidArtifactShape(jsArtifact)) {
                    return ctError(409, "evidence_unavailable",
                                   "Episode 缺少固定证据引用，不能导出完整观察",
                                   {{"episode_id", strEpisodeId}});
                }
                EngineResult prepared;
                try {
                    prepared = prepareActiveLearningEvidence(
                        strProjectId, "collection_episode", jsArtifact);
                } catch (const std::exception &) {
                    prepared = EngineResult{503, Json::object()};
                }
                if (prepared.m_nStatus != 200) {
                    const Json jsError =
                        prepared.m_jsBody.value("error", Json::object());
                    const std::string strCode = jsError.value(
                        "code", std::string("evidence_unavailable"));
                    return ctError(
                        ctRetryableFailure(prepared.m_nStatus, strCode) ? 503 : 409,
                        strCode, "Episode 证据暂时不可复核，不能导出观察",
                        {{"episode_id", strEpisodeId}});
                }
                const Json *pOrder =
                    fnFindOrder(ctStringField(jsStored, "execution_order_id"));
                if (pOrder == nullptr) {
                    return ctError(409, "invalid_state",
                                   "Episode 绑定的执行单不在当前修订");
                }
                Json jsOrderView = *pOrder;
                jsOrderView["ref"] = ctOrderRef(*pOrder);
                CtObservationResult observation = ctNormalizeObservation(
                    jsTaskView, jsOrderView, jsArtifact, prepared.m_jsBody,
                    strObservedAt);
                if (!observation.m_bOk) {
                    return ctError(
                        ctRetryableFailure(409, observation.m_strCode) ? 503 : 409,
                        observation.m_strCode,
                        "Episode 证据无法形成当前观察",
                        {{"episode_id", strEpisodeId}});
                }
                const Json jsObservation = observation.m_jsObservation;
                if (ctStringField(jsObservation, "episode_id") != strEpisodeId ||
                    !ctExactFixedRef(jsObservation.value("artifact", Json()),
                                     jsArtifact)) {
                    return ctError(409, "reference_mismatch",
                                   "重新核验的 Episode 固定引用已变化",
                                   {{"episode_id", strEpisodeId}});
                }
                jsEpisodeIds.push_back(strEpisodeId);
                jsObservations.push_back(jsObservation);
                jsFreshGuardList.push_back(
                    jsObservation.value("guards", Json::object()));
            }
            // 生效归属覆盖行用与 close/refresh 相同的 cv21 重读结果构造；只有确实
            // 无法重新核验的行才拒绝，合法覆盖行继续出现在观察导出中。
            std::vector<Json> vOverlays;
            if (!ctLoadAttributionOverlays(*m_meta, strProjectId, strTaskId,
                                           vOverlays)) {
                return ctError(503, "database_unavailable",
                               "归属覆盖行读取不完整");
            }
            CtOverlayRecheckMap mapRechecks;
            for (const Json &jsOverlay : vOverlays) {
                if (ctStringField(jsOverlay, "status") != "resolved" ||
                    !ctExactFixedRef(jsOverlay.value("credit_task_ref", Json()),
                                     jsTaskRef)) {
                    continue;
                }
                const Json jsActual = ctObjectField(jsOverlay, "actual");
                CtOverlayRecheck recheck;
                try {
                    EngineResult preparedOverlay = prepareActiveLearningEvidence(
                        strProjectId, "collection_episode",
                        jsActual.value("artifact", Json::object()));
                    if (preparedOverlay.m_nStatus == 200) {
                        recheck = ctOverlayRecheckFromPrepared(
                            jsOverlay, preparedOverlay.m_jsBody, strProjectId,
                            nowRfc3339(),
                            [this](const std::string &strGuardProject,
                                   const Json &jsGuards) {
                                return activeLearningEvidenceGuardsCurrent(
                                    strGuardProject, jsGuards);
                            });
                    } else {
                        const Json jsError = preparedOverlay.m_jsBody.value(
                            "error", Json::object());
                        recheck = ctOverlayRecheckUnavailable(
                            jsOverlay,
                            jsError.value("code",
                                          std::string("evidence_unavailable")),
                            nowRfc3339());
                    }
                } catch (const std::exception &) {
                    recheck = ctOverlayRecheckUnavailable(
                        jsOverlay, "evidence_unavailable", nowRfc3339());
                }
                if (!recheck.m_bVerified || !recheck.m_bGuardsCurrent) {
                    return ctError(409, "attribution_recheck_required",
                                   "生效归属覆盖行无法重新核验，不能导出观察",
                                   {{"record_id", recheck.m_strRecordId},
                                    {"code", recheck.m_strCode}});
                }
                mapRechecks[recheck.m_strRecordId] = recheck;
                jsFreshGuardList.push_back(recheck.m_jsGuards);
            }
            // 与 close 共用同一批稳定事实/同源占用复核：只更新内存副本，不写任何键。
            // 两条未交付行同时变为已交付或跨行抢占同一原始数据时会像结项一样失败。
            const std::string strObsOperation = strCanonical;
            const std::string strObsScopedKey;
            CtContext obsCtx{*m_meta, strProjectId,
                             strUserId, strObsOperation,
                             strObsScopedKey, strObservedAt, i64Now,
                             [this](const std::string &strGuardProject,
                                    const Json &jsGuards) {
                                 return activeLearningEvidenceGuardsCurrent(
                                     strGuardProject, jsGuards);
                             }};
            obsCtx.m_bV2 = bV2;
            obsCtx.m_bCompletionV1 = true;
            obsCtx.m_u64ActiveRevision = u64Revision;
            obsCtx.m_jsActiveRevisionBody = jsActiveBody;
            Json jsStateForObservation = *optStateNow;
            Json jsObservationInput = {{"episode_ids", jsEpisodeIds},
                                       {"observations", jsObservations},
                                       {"unavailable", Json::array()}};
            CtOutcome appliedObservations = ctApplyObservations(
                obsCtx, jsStateForObservation, active, jsObservationInput, true,
                nullptr);
            if (!appliedObservations.m_bOk) {
                return ctError(ctHttpStatus(appliedObservations.m_strCode),
                               appliedObservations.m_strCode,
                               appliedObservations.m_strMessage,
                               appliedObservations.m_jsDetails);
            }
            bool bAnyOverlayInvalid = false;
            const std::vector<Json> vEffectiveEpisodes =
                ctEffectiveEpisodesForRevision(
                    *m_meta, *optStateNow, active, u64Revision, jsTaskRef,
                    vOverlays,
                    [this](const std::string &strGuardProject,
                           const Json &jsGuards) {
                        return activeLearningEvidenceGuardsCurrent(
                            strGuardProject, jsGuards);
                    },
                    bAnyOverlayInvalid, mapRechecks.empty() ? nullptr : &mapRechecks);
            if (bAnyOverlayInvalid) {
                return ctError(409, "attribution_recheck_required",
                               "生效归属覆盖行无法重新核验，不能导出观察");
            }
            Json jsFreshEpisodes = Json::array();
            for (const Json &jsEpisode : vEffectiveEpisodes) {
                if (ctBoolField(jsEpisode, "attribution_overlay") &&
                    ctStringField(jsEpisode, "observation_status") != "verified") {
                    return ctError(409, "attribution_recheck_required",
                                   "生效归属覆盖行未通过复核",
                                   {{"episode_id",
                                     ctStringField(jsEpisode, "episode_id")}});
                }
                Json jsFresh = jsEpisode;
                jsFresh["updated_at"] = strObservedAt;
                jsFreshEpisodes.push_back(std::move(jsFresh));
            }
            // 慢 IO 后重读：任务状态版本、修订、执行单报告投影和 Episode 固定 pin/守卫
            // 任一变化都意味着混合快照，必须让客户端重读后重试。
            const auto optAfter = ctReadState(*m_meta, strProjectId, strTaskId);
            CtCollections collectionsAfter;
            if (!optAfter.has_value() ||
                !ctLoadCollections(*m_meta, strProjectId, strTaskId,
                                   collectionsAfter) ||
                ctUnsignedField(*optAfter, "state_version") != u64Expected ||
                ctActiveRevision(*optAfter) != u64Revision ||
                ctExportSourceDigest(*optAfter, collectionsAfter, u64Revision) !=
                    strSourceDigest) {
                return ctError(409, "evidence_changed",
                               "观察期间任务或执行单投影已变化，请重试");
            }
            // 慢 IO 后按组重读全部新观察/覆盖行守卫：当前 digest 只覆盖存储行，
            // 不能证明刚核验的字节仍是同一证据。
            for (const Json &jsGuards : jsFreshGuardList) {
                if (!ctGuardsComplete(jsGuards) ||
                    !activeLearningEvidenceGuardsCurrent(strProjectId, jsGuards)) {
                    return ctError(409, "evidence_changed",
                                   "观察期间证据守卫已变化，请重试");
                }
            }
            // 最后一次慢 IO 已完成：重新核对原始同源占用，覆盖期间其他任务新建的
            // claim；不声称跨无关操作的线性化，只保证返回前观察到同一占用边界。
            CtOutcome claims = ctRevalidateExportSourceClaims(
                *m_meta, strProjectId, strTaskId, jsFreshEpisodes);
            if (!claims.m_bOk) {
                return ctError(ctHttpStatus(claims.m_strCode), claims.m_strCode,
                               claims.m_strMessage, claims.m_jsDetails);
            }
            const uint64_t u64Target = bV2
                ? ctUnsignedField(
                      ctRevisionBodyForView(*m_meta, *optAfter, u64Revision),
                      "target_count")
                : ctUnsignedField(*optAfter, "target_count");
            const Json jsCounts = ctComputeCounts(
                *optAfter, active.m_vOrders, jsFreshEpisodes, u64Revision,
                u64Target);
            Json jsEpisodeOut = Json::array();
            for (const Json &jsEpisode : jsFreshEpisodes) {
                jsEpisodeOut.push_back(ctEpisodeForDetail(jsEpisode));
            }
            const std::string strEvidenceSha =
                sha256Hex(canonicalJson(jsEpisodeOut));
            EngineResult result{
                200,
                {{"schema_version", 1},
                 {"kind", "observation"},
                 {"collection_task_id", strTaskId},
                 {"collection_task_ref", jsTaskRef},
                 {"revision", u64Revision},
                 {"observed_at", strObservedAt},
                 {"state_version", u64Expected},
                 {"counts", jsCounts},
                 {"target_met",
                  ctUnsignedField(jsCounts, "qualified_count") >= u64Target},
                 {"episode_evidence_count",
                  static_cast<uint64_t>(jsEpisodeOut.size())},
                 {"episode_evidence_sha256", strEvidenceSha},
                 {"episodes", jsEpisodeOut},
                 {"observation_complete", true},
                 {"truncated", false},
                 {"has_more", false},
                 {"next_cursor", Json(nullptr)}}};
            result.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
            return result;
        }
        if (strCanonical == "list") {
            int nLimit = kCtDefaultListLimit;
            if (jsInput.contains("limit")) {
                uint64_t u64Limit = 0;
                if (!ctJsonUnsigned(jsInput["limit"], u64Limit) || u64Limit == 0 ||
                    u64Limit > kCtMaxListLimit) {
                    return ctError(400, "invalid_request", "limit 应为 1 到 200");
                }
                nLimit = static_cast<int>(u64Limit);
            }
            const std::string strCursor = ctStringField(jsInput, "cursor");
            const std::string strPrefix = ctStatePrefix(strProjectId);
            if (!strCursor.empty() && strCursor.compare(0, strPrefix.size(), strPrefix) != 0) {
                return ctError(400, "invalid_request", "cursor 无效");
            }
            // 有界扫描：只取 limit+1 条，多出的一条只用于判断是否还有下一页；
            // 迭代器错误必须显式失败，不能把读不全的集合当成完整列表。
            const MetaState::ScanPage page = m_meta->scanGenericWithKeysFrom(
                MetaState::cfMeta(), strPrefix, strCursor,
                static_cast<std::size_t>(nLimit) + 1);
            if (page.m_bError) {
                return ctError(503, "database_unavailable", "采集任务列表读取失败");
            }
            Json jsItems = Json::array();
            bool bMore = page.m_bTruncated;
            std::size_t nEntries = 0;
            std::string strLastKey;
            for (const MetaState::RawEntry &entry : page.m_vEntries) {
                if (nEntries >= static_cast<std::size_t>(nLimit)) {
                    bMore = true;
                    break;
                }
                Json jsState;
                try {
                    jsState = parseJsonStrict(entry.m_strValue, "collection task state");
                } catch (const std::exception &) {
                    return ctError(503, "database_unavailable", "采集任务记录读取不完整");
                }
                if (!jsState.is_object() ||
                    ctStringField(jsState, "project_id") != strProjectId ||
                    ctStringField(jsState, "collection_task_id").empty()) {
                    return ctError(503, "database_unavailable", "采集任务记录读取不完整");
                }
                jsItems.push_back(
                    {{"collection_task_id",
                      ctStringField(jsState, "collection_task_id")},
                     {"revision", uint64_t{1}},
                     {"ref", ctTaskRef(jsState)},
                     {"state_version", ctUnsignedField(jsState, "state_version")},
                     {"status", ctStringField(jsState, "status")},
                     {"task_id", ctStringField(jsState, "task_id")},
                     {"scene_id", ctStringField(jsState, "scene_id")},
                     {"instruction", ctStringField(jsState, "instruction")},
                     {"owner_id", ctStringField(jsState, "owner_id")},
                     {"target_count", ctUnsignedField(jsState, "target_count")},
                     {"counts",
                      {{"qualified_count",
                        ctUnsignedField(jsState, "qualified_count")}}},
                     {"target_met", ctUnsignedField(jsState, "target_met") != 0},
                     {"confirmed_at", jsState.value("confirmed_at", Json(nullptr))},
                     {"updated_at", ctStringField(jsState, "updated_at")}});
                strLastKey = entry.m_strKey;
                ++nEntries;
            }
            EngineResult result{
                200, {{"items", jsItems},
                      {"next_cursor", bMore ? Json(strLastKey) : Json(nullptr)}}};
            result.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
            return result;
        }
        const std::string strTaskId = ctStringField(jsInput, "collection_task_id");
        const auto optState = ctReadState(*m_meta, strProjectId, strTaskId);
        if (!optState.has_value()) {
            return ctError(404, "not_found", "采集任务不存在");
        }
        if (strCanonical == "revision-list") {
            Json jsItems = Json::array();
            const uint64_t u64Active = ctActiveRevision(*optState);
            if (!ctTaskMigrated(*optState)) {
                jsItems.push_back({{"revision", uint64_t{1}},
                                   {"status", "active"},
                                   {"ref", ctTaskRef(*optState)},
                                   {"change_reason", "initial"}});
            } else {
                std::vector<Json> vMetas;
                if (!ctScanRecords(*m_meta,
                                   ctRevisionMetaPrefix(strProjectId, strTaskId),
                                   "collection task revision meta", kCtMaxRevisions,
                                   vMetas)) {
                    return ctError(503, "database_unavailable", "修订元数据读取不完整");
                }
                bool bHasR1 = false;
                for (const Json &jsMeta : vMetas) {
                    if (ctStringField(jsMeta, "project_id") != strProjectId ||
                        ctStringField(jsMeta, "collection_task_id") != strTaskId) {
                        return ctError(503, "database_unavailable",
                                       "修订元数据归属不一致");
                    }
                    const uint64_t u64Revision = ctUnsignedField(jsMeta, "revision");
                    if (u64Revision == 0) continue;
                    if (u64Revision == 1) bHasR1 = true;
                    const Json jsBody = ctRevisionBodyForView(*m_meta, *optState,
                                                              u64Revision);
                    if (jsBody.empty()) continue;
                    jsItems.push_back({{"revision", u64Revision},
                                       {"status", ctStringField(jsMeta, "status")},
                                       {"ref", jsBody.value("ref", Json(nullptr))},
                                       {"change_reason",
                                        ctStringField(jsMeta, "change_reason")},
                                       {"created_at", ctStringField(jsMeta, "created_at")}});
                }
                if (!bHasR1) {
                    const Json jsBody = ctRevisionBodyForView(*m_meta, *optState, 1);
                    if (!jsBody.empty()) {
                        jsItems.push_back({{"revision", uint64_t{1}},
                                           {"status", u64Active == 1 ? "active"
                                                                      : "superseded"},
                                           {"ref", jsBody.value("ref", Json(nullptr))},
                                           {"change_reason", "initial"}});
                    }
                }
            }
            std::sort(jsItems.begin(), jsItems.end(),
                      [](const Json &jsLeft, const Json &jsRight) {
                          return ctUnsignedField(jsLeft, "revision") <
                                 ctUnsignedField(jsRight, "revision");
                      });
            EngineResult result{200,
                                {{"collection_task_id", strTaskId},
                                 {"active_revision", u64Active},
                                 {"items", jsItems}}};
            result.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
            return result;
        }
        if (strCanonical == "closure-export") {
            const std::string strClosureId = ctStringField(jsInput, "closure_id");
            if (!ctIsTaskId(strClosureId)) {
                return ctError(400, "invalid_request", "closure_id 无效");
            }
            CtCollections collections;
            if (!ctLoadCollections(*m_meta, strProjectId, strTaskId, collections)) {
                return ctError(503, "database_unavailable", "采集任务记录读取不完整");
            }
            const Json *pClosure = nullptr;
            for (const Json &jsClosure : collections.m_vClosures) {
                if (ctStringField(jsClosure, "closure_id") == strClosureId) {
                    pClosure = &jsClosure;
                    break;
                }
            }
            if (pClosure == nullptr) {
                return ctError(404, "not_found", "结项记录不存在");
            }
            const uint64_t u64ClosureSeq = ctUnsignedField(*pClosure, "closure_seq");
            if (u64ClosureSeq == 0) {
                return ctError(503, "database_unavailable", "结项摘要不完整");
            }
            const auto optEvidence = ctReadRecord(
                *m_meta,
                ctClosureEvidenceKey(strProjectId, strTaskId, u64ClosureSeq),
                "collection closure evidence");
            if (!optEvidence.has_value()) {
                return ctError(503, "database_unavailable", "结项固定证据不可读");
            }
            const Json jsEpisodes = optEvidence->value("episodes", Json::array());
            if (!jsEpisodes.is_array() ||
                sha256Hex(canonicalJson(jsEpisodes)) !=
                    ctStringField(*pClosure, "episode_evidence_sha256")) {
                return ctError(503, "database_unavailable", "结项固定证据摘要不一致");
            }
            EngineResult result{
                200,
                {{"schema_version", 1},
                 {"kind", "closure"},
                 {"closure_id", strClosureId},
                 {"collection_task_id", strTaskId},
                 {"collection_task_ref", pClosure->value("task_ref", Json(nullptr))},
                 {"revision", ctClosureRevision(*pClosure)},
                 {"closure_seq", u64ClosureSeq},
                 {"reason", pClosure->value("reason", Json(nullptr))},
                 {"by", pClosure->value("by", Json(nullptr))},
                 {"at", pClosure->value("at", Json(nullptr))},
                 {"observed_at", pClosure->value("observed_at", Json(nullptr))},
                 {"state_version", pClosure->value("state_version", Json(nullptr))},
                 {"counts", pClosure->value("counts", Json::object())},
                 {"target_met", pClosure->value("target_met", Json(false))},
                 {"episode_evidence_count",
                  pClosure->value("episode_evidence_count", Json(nullptr))},
                 {"episode_evidence_sha256",
                  pClosure->value("episode_evidence_sha256", Json(nullptr))},
                 {"episodes", jsEpisodes},
                 {"remaining_order_dispositions",
                  pClosure->value("remaining_order_dispositions", Json::array())}}};
            result.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
            return result;
        }
        if (strCanonical == "assignment-differences") {
            uint64_t u64Limit = 50;
            if (jsInput.contains("limit")) {
                if (!ctJsonUnsigned(jsInput["limit"], u64Limit) || u64Limit == 0 ||
                    u64Limit > 200) {
                    return ctError(400, "invalid_request", "limit 应为 1 到 200");
                }
            }
            CollectionAttributionListRequest request;
            request.m_strProjectId = strProjectId;
            request.m_strCollectionTaskId = strTaskId;
            request.m_strCursor = ctStringField(jsInput, "cursor");
            request.m_nLimit = static_cast<std::size_t>(u64Limit);
            request.m_strExpectedWatermark = ctStringField(jsInput, "expected_watermark");
            request.m_strAuthoritativeWatermark =
                std::to_string(ctUnsignedField(*optState, "state_version"));
            request.m_strIssuer = strUserId;
            const CollectionAttributionListPage page =
                listCollectionAttributionEvents(*m_meta, request);
            if (!page.m_bOk) {
                const std::string strCode = page.m_strCode.empty()
                    ? std::string("invalid_request")
                    : page.m_strCode;
                const int nStatus = strCode == "watermark_missing" ||
                                            strCode == "watermark_mismatch"
                                        ? 409
                                        : (strCode == "invalid_request" ? 400 : 503);
                return ctError(nStatus, strCode, page.m_strMessage);
            }
            EngineResult result{
                200,
                {{"items", page.m_vEvents},
                 {"next_cursor",
                  page.m_bHasMore ? Json(page.m_strNextCursor) : Json(nullptr)},
                 {"has_more", page.m_bHasMore},
                 {"authoritative_watermark", page.m_strAuthoritativeWatermark},
                 {"issuer", page.m_strIssuer}}};
            result.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
            return result;
        }
        if (strCanonical == "plan-feedback-template" ||
            strCanonical == "plan-feedback-get") {
            const std::string strClosureId = ctStringField(jsInput, "closure_id");
            const std::string strBatchId = ctStringField(jsInput, "batch_id");
            if (!ctIsTaskId(strClosureId) ||
                !ctValidText(strBatchId, kCtMaxEpisodeIdBytes, false)) {
                return ctError(400, "invalid_request", "closure_id/batch_id 无效");
            }
            CtCollections collections;
            if (!ctLoadCollections(*m_meta, strProjectId, strTaskId, collections)) {
                return ctError(503, "database_unavailable", "采集任务记录读取不完整");
            }
            const Json *pClosure = ctFindClosure(collections, strClosureId);
            if (pClosure == nullptr) {
                return ctError(404, "not_found", "结项记录不存在");
            }
            const uint64_t u64TaskRevision = ctRevisionOfRef(
                pClosure->value("task_ref", Json()), 1);
            if (strCanonical == "plan-feedback-get") {
                const auto optReceipt = ctReadRecord(
                    *m_meta,
                    ctPlanFeedbackReceiptKey(strProjectId, strTaskId, u64TaskRevision,
                                             strClosureId, strBatchId),
                    "collection plan feedback receipt");
                if (!optReceipt.has_value()) {
                    return ctError(404, "not_found", "计划反馈回执不存在");
                }
                EngineResult result{200, *optReceipt};
                result.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
                return result;
            }
            const uint64_t u64ClosureSeq = ctUnsignedField(*pClosure, "closure_seq");
            const auto optEvidence = ctReadRecord(
                *m_meta,
                ctClosureEvidenceKey(strProjectId, strTaskId, u64ClosureSeq),
                "collection closure evidence");
            if (!optEvidence.has_value()) {
                return ctError(503, "database_unavailable", "结项固定证据不可读");
            }
            const Json jsEpisodes = optEvidence->value("episodes", Json::array());
            const Json jsSource = ctSourceForClosure(*m_meta, *optState, *pClosure);
            if (jsSource.empty() ||
                !jsSource.value("plan_ref", Json()).is_object()) {
                return ctError(409, "source_missing", "采集任务没有冻结计划来源");
            }
            const Json jsGroup = ctObjectField(jsSource, "group");
            Json jsOrderRefs = Json::array();
            std::set<std::string> setOrderRefs;
            Json jsTemplateEpisodes = Json::array();
            for (const Json &jsEpisode : jsEpisodes) {
                if (ctStringField(jsEpisode, "qualification") != "qualified" ||
                    !ctBoolField(jsEpisode, "delivered") ||
                    ctStringField(jsEpisode, "collection_batch_id") != strBatchId ||
                    !ctValidArtifactShape(jsEpisode.value("artifact", Json()))) {
                    continue;
                }
                Json jsTemplateEpisode = {
                    {"episode_id", ctStringField(jsEpisode, "episode_id")},
                    {"recording_status", ctStringField(jsEpisode, "recording_status")},
                    {"operator_outcome", "success"},
                    {"qualification", "qualified"},
                    {"episode_evidence_ref", jsEpisode["artifact"]}};
                // 从固定 collection_episode 描述中提取 existing derived pin，保证
                // 标准 AL record 能被既有 inventory episode 资格复核。
                std::string strEvidenceBytes;
                EngineResult resEvidence = readActiveLearningArtifact(
                    strProjectId, jsEpisode["artifact"], strEvidenceBytes);
                if (resEvidence.m_nStatus == 200) {
                    try {
                        const Json jsDoc =
                            parseJsonStrict(strEvidenceBytes, "collection episode evidence");
                        const Json jsDerived = ctObjectField(jsDoc, "derived");
                        if (ctValidArtifactShape(jsDerived)) {
                            Json jsDerivedRef = {
                                {"package_id", ctStringField(jsDerived, "package_id")},
                                {"version", jsDerived.value("version", Json())},
                                {"manifest_digest",
                                 ctStringField(jsDerived, "manifest_digest")},
                                {"path", ctStringField(jsDerived, "path")},
                                {"sha256", ctStringField(jsDerived, "sha256")}};
                            uint64_t u64EpisodeIndex = 0;
                            if (ctJsonUnsigned(jsDerived.value("episode_index", Json()),
                                               u64EpisodeIndex)) {
                                jsDerivedRef["episode_index"] = u64EpisodeIndex;
                            }
                            jsTemplateEpisode["derived_ref"] = std::move(jsDerivedRef);
                        }
                    } catch (const std::exception &) {
                        // 模板仍可生成，但缺 derived_ref 时后续 AL 资格复核会失败关闭。
                    }
                }
                jsTemplateEpisodes.push_back(std::move(jsTemplateEpisode));
                for (const Json &jsOrder : collections.m_vOrders) {
                    if (ctStringField(jsOrder, "execution_order_id") ==
                        ctStringField(jsEpisode, "execution_order_id")) {
                        const Json jsOrderRef = ctOrderRef(jsOrder);
                        if (jsOrderRef.is_object() &&
                            setOrderRefs.insert(canonicalJson(jsOrderRef)).second) {
                            jsOrderRefs.push_back(jsOrderRef);
                        }
                        break;
                    }
                }
            }
            if (jsTemplateEpisodes.empty()) {
                return ctError(409, "invalid_evidence",
                               "该批次没有可生成反馈的合格 Episode");
            }
            const uint64_t u64Qualified =
                static_cast<uint64_t>(jsTemplateEpisodes.size());
            const uint64_t u64Target =
                ctUnsignedField(jsGroup, "recollection_target");
            const std::string strProducedAt =
                ctStringField(*pClosure, "observed_at").empty()
                    ? ctStringField(*pClosure, "at")
                    : ctStringField(*pClosure, "observed_at");
            Json jsArtifactRecord = {
                {"schema_version", 1},
                {"kind", "record"},
                {"result_id",
                 "ct-" + strClosureId + "-" +
                     sha256Hex(strBatchId).substr(0, 16)},
                {"revision", uint64_t{1}},
                {"plan_id", ctStringField(jsSource.value("plan_ref", Json()),
                                           "plan_id")},
                {"plan_revision", ctUnsignedField(jsSource.value("plan_ref", Json()),
                                                    "revision")},
                {"produced_by", "collection-task"},
                {"producer_version", "1"},
                {"produced_at", strProducedAt},
                {"task_id", ctStringField(jsGroup, "task_id")},
                {"scene_id", ctStringField(jsGroup, "scene_id")},
                {"collection_batch_id", strBatchId},
                {"collection_task_ref", pClosure->value("task_ref", Json())},
                {"execution_order_refs", jsOrderRefs},
                {"episodes", jsTemplateEpisodes},
                {"counts",
                 {{"attempts", u64Qualified},
                  {"saved", u64Qualified},
                  {"success", u64Qualified},
                  {"failure", uint64_t{0}},
                  {"ambiguous", uint64_t{0}},
                  {"declared_qualified", u64Qualified}}},
                {"target", u64Target},
                {"shortfall", u64Target > u64Qualified ? u64Target - u64Qualified : 0},
                {"target_met", u64Qualified >= u64Target},
                {"training_usage", {{"status", "unknown"}, {"verified", false}}},
                {"subsequent_feedback_refs", Json::array()}};
            EngineResult result{
                200,
                {{"collection_task_id", strTaskId},
                 {"closure_id", strClosureId},
                 {"batch_id", strBatchId},
                 {"collection_task_ref", pClosure->value("task_ref", Json())},
                 {"plan_ref", jsSource.value("plan_ref", Json())},
                 {"artifact", std::move(jsArtifactRecord)}}};
            result.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
            return result;
        }
        if (strCanonical == "order-revision-list") {
            const std::string strOrderId = ctStringField(jsInput, "execution_order_id");
            CtCollections collections;
            if (!ctLoadCollections(*m_meta, strProjectId, strTaskId, collections)) {
                return ctError(503, "database_unavailable", "采集任务记录读取不完整");
            }
            std::map<std::string, Json> mapOrders;
            std::map<std::string, std::vector<std::string>> mapChildren;
            for (const Json &jsOrder : collections.m_vOrders) {
                const std::string strId =
                    ctStringField(jsOrder, "execution_order_id");
                if (strId.empty()) continue;
                mapOrders[strId] = jsOrder;
                const std::string strSupersedes =
                    ctStringField(jsOrder, "supersedes_order_id");
                if (!strSupersedes.empty()) mapChildren[strSupersedes].push_back(strId);
            }
            if (!mapOrders.contains(strOrderId)) {
                return ctError(404, "not_found", "执行单不存在");
            }
            std::string strRootId = strOrderId;
            for (std::size_t nGuard = 0; nGuard < kCtMaxOrders; ++nGuard) {
                const auto iterOrder = mapOrders.find(strRootId);
                if (iterOrder == mapOrders.end()) break;
                const std::string strPrevious =
                    ctStringField(iterOrder->second, "supersedes_order_id");
                if (strPrevious.empty() || !mapOrders.contains(strPrevious)) break;
                strRootId = strPrevious;
            }
            std::vector<std::string> vChainIds;
            std::set<std::string> setVisited;
            std::vector<std::string> vStack = {strRootId};
            while (!vStack.empty() && vChainIds.size() <= kCtMaxOrders) {
                const std::string strCurrent = vStack.back();
                vStack.pop_back();
                if (!setVisited.insert(strCurrent).second) continue;
                vChainIds.push_back(strCurrent);
                const auto iterChildren = mapChildren.find(strCurrent);
                if (iterChildren != mapChildren.end()) {
                    for (const std::string &strChild : iterChildren->second) {
                        vStack.push_back(strChild);
                    }
                }
            }
            if (vChainIds.size() > kCtMaxOrders) {
                return ctError(503, "capacity_exceeded", "执行单替换链超过上限");
            }
            std::sort(vChainIds.begin(), vChainIds.end(),
                      [&](const std::string &strLeft, const std::string &strRight) {
                          const Json &jsLeft = mapOrders.at(strLeft);
                          const Json &jsRight = mapOrders.at(strRight);
                          const std::string strLeftAt =
                              ctStringField(jsLeft, "created_at");
                          const std::string strRightAt =
                              ctStringField(jsRight, "created_at");
                          if (strLeftAt != strRightAt) return strLeftAt < strRightAt;
                          return strLeft < strRight;
                      });
            const std::set<std::string> setSuperseded =
                ctSupersededOrderIds(collections.m_vOrders);
            Json jsItems = Json::array();
            for (const std::string &strId : vChainIds) {
                const Json &jsOrder = mapOrders.at(strId);
                Json jsItem = ctOrderForDetail(jsOrder);
                jsItem["task_revision"] = ctOrderRevision(jsOrder);
                jsItem["superseded"] = setSuperseded.contains(strId);
                if (jsOrder.contains("supersedes")) {
                    jsItem["supersedes"] = jsOrder["supersedes"];
                }
                if (jsOrder.contains("supersedes_order_id")) {
                    jsItem["supersedes_order_id"] = jsOrder["supersedes_order_id"];
                }
                if (jsOrder.contains("change_reason")) {
                    jsItem["change_reason"] = jsOrder["change_reason"];
                }
                Json jsCancelState;
                if (ctOrderHasCancelRequest(*m_meta, strProjectId, strTaskId, strId,
                                            &jsCancelState)) {
                    jsItem["cancel_status"] =
                        ctStringField(jsCancelState, "status");
                    jsItem["cancel_request_id"] =
                        ctStringField(jsCancelState, "request_id");
                } else {
                    jsItem["cancel_status"] = "none";
                }
                jsItems.push_back(std::move(jsItem));
            }
            EngineResult result{200,
                                {{"collection_task_id", strTaskId},
                                 {"execution_order_id", strOrderId},
                                 {"items", jsItems}}};
            result.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
            return result;
        }
        // get（可选 revision 视图）
        uint64_t u64ViewRevision = 0;
        if (jsInput.contains("revision")) {
            if (!ctJsonRevisionValue(jsInput["revision"], u64ViewRevision) ||
                u64ViewRevision == 0) {
                return ctError(400, "invalid_request", "revision 必须是正整数");
            }
        }
        CtCollections collections;
        if (!ctLoadCollections(*m_meta, strProjectId, strTaskId, collections)) {
            return ctError(503, "database_unavailable", "采集任务记录读取不完整");
        }
        Json jsDetail;
        const auto fnAttributionGuard = [this](const std::string &strGuardProject,
                                               const Json &jsGuards) {
            return activeLearningEvidenceGuardsCurrent(strGuardProject, jsGuards);
        };
        // GET 是只读路径：在服务节点重新 prepare 每个生效覆盖行的固定
        // raw/provenance/control/derived 字节，再据此计算当前 effective。
        const auto fnPrepareOverlay = [this](const std::string &strPrepareProject,
                                             const std::string &strKind,
                                             const Json &jsArtifact) {
            return prepareActiveLearningEvidence(strPrepareProject, strKind, jsArtifact);
        };
        if (u64ViewRevision > 0) {
            const Json jsBody = ctRevisionBodyForView(*m_meta, *optState, u64ViewRevision);
            if (jsBody.empty()) {
                return ctError(404, "not_found", "修订不存在");
            }
            const std::string strRevisionStatus =
                ctRevisionLifecycleStatus(*m_meta, *optState, u64ViewRevision);
            jsDetail = ctBuildDetailWithOverlays(
                *m_meta, *optState, collections, u64ViewRevision, jsBody,
                strRevisionStatus,
                ctEffectiveConfirmedAt(*m_meta, *optState, jsBody, u64ViewRevision,
                                       strRevisionStatus),
                fnAttributionGuard, nullptr, fnPrepareOverlay);
        } else if (ctTaskMigrated(*optState)) {
            const uint64_t u64Active = ctActiveRevision(*optState);
            const Json jsBody = ctRevisionBodyForView(*m_meta, *optState, u64Active);
            if (jsBody.empty()) {
                return ctError(503, "database_unavailable", "当前修订正文不可读");
            }
            jsDetail = ctBuildDetailWithOverlays(
                *m_meta, *optState, collections, u64Active, jsBody, "active",
                optState->value("confirmed_at", Json(nullptr)), fnAttributionGuard,
                nullptr, fnPrepareOverlay);
        } else {
            jsDetail = ctBuildDetailWithOverlays(*m_meta, *optState, collections, 0,
                                                 Json::object(), std::string(),
                                                 std::nullopt, fnAttributionGuard,
                                                 nullptr, fnPrepareOverlay);
        }
        EngineResult result{200, std::move(jsDetail)};
        result.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
        return result;
    }

    // ---- 写操作：幂等探测必须早于状态/证据预检 ----
    const std::string strResource = strCanonical == "create"
        ? std::string()
        : ctStringField(jsInput, "collection_task_id");
    const std::string strScopedKey =
        scopeIdempotencyKey("collection-task:" + strCanonical, strResource,
                            strIdempotencyKey);
    const std::string strFingerprint = idempotencyFingerprint(
        Json{{"project_id", strProjectId},
             {"actor_id", strUserId},
             {"operation", strCanonical},
             {"input", jsInput}});
    const int nSuccessStatus = strCanonical == "create" ? 201 : 200;
    {
        const Json jsReplayProbe = {{"idempotency_tenant", strProjectId},
                                    {"idempotency_key", strScopedKey},
                                    {"idempotency_fingerprint", strFingerprint}};
        if (idempotencyConflict(*m_meta, jsReplayProbe)) {
            return ctError(409, "idempotency_conflict", "同一编号的请求内容不同");
        }
        if (const auto optReplay = idempotentReplay(*m_meta, jsReplayProbe);
            optReplay.has_value()) {
            EngineResult result{nSuccessStatus, *optReplay};
            result.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
            return result;
        }
    }

    Json jsCommandInput = jsInput;
    const CtGuardFn fnGuard = [this](const std::string &strGuardProject,
                                     const Json &jsGuards) {
        return activeLearningEvidenceGuardsCurrent(strGuardProject, jsGuards);
    };
    const std::string strRequestCreatedAt = nowRfc3339();
    CtContext precheck{*m_meta, strProjectId, strUserId, strCanonical, strScopedKey,
                       strRequestCreatedAt, i64Now, fnGuard};
    const auto fnLoadState = [&]() -> std::optional<Json> {
        return ctReadState(*m_meta, strProjectId,
                           ctStringField(jsInput, "collection_task_id"));
    };
    const auto fnFail = [&](const CtOutcome &outcome) {
        return ctError(ctHttpStatus(outcome.m_strCode), outcome.m_strCode,
                       outcome.m_strMessage, outcome.m_jsDetails);
    };
    const auto fnVersionAndState = [&](const Json &jsState, const std::string &strAllowed,
                                       const std::string &strCode) -> std::optional<EngineResult> {
        CtOutcome outcome;
        if (!ctExpectedVersion(jsInput, jsState, outcome)) return fnFail(outcome);
        if (!strAllowed.empty() && ctStringField(jsState, "status") != strAllowed) {
            return fnFail(CtOutcome::failure(
                strCode, "任务状态不允许此操作",
                {{"status", ctStringField(jsState, "status")}}));
        }
        return std::nullopt;
    };
    // Leader 侧对每个生效归属覆盖行重新 prepare 固定 raw/provenance/control/
    // derived 字节；apply 只消费这些确定性记录，不做 Blob I/O。
    const auto fnBuildOverlayRechecks = [&](const std::string &strTaskId,
                                            const Json &jsTaskRef) -> Json {
        std::vector<Json> vOverlays;
        if (!ctLoadAttributionOverlays(*m_meta, strProjectId, strTaskId, vOverlays)) {
            return Json::array();
        }
        Json jsRechecks = Json::array();
        for (const Json &jsOverlay : vOverlays) {
            if (ctStringField(jsOverlay, "status") != "resolved" ||
                !ctExactFixedRef(jsOverlay.value("credit_task_ref", Json()),
                                 jsTaskRef)) {
                continue;
            }
            const Json jsActual = ctObjectField(jsOverlay, "actual");
            CtOverlayRecheck recheck;
            try {
                EngineResult prepared = prepareActiveLearningEvidence(
                    strProjectId, "collection_episode",
                    jsActual.value("artifact", Json::object()));
                if (prepared.m_nStatus == 200) {
                    recheck = ctOverlayRecheckFromPrepared(
                        jsOverlay, prepared.m_jsBody, strProjectId,
                        precheck.m_strCreatedAt, fnGuard);
                } else {
                    const Json jsError =
                        prepared.m_jsBody.value("error", Json::object());
                    recheck = ctOverlayRecheckUnavailable(
                        jsOverlay,
                        jsError.value("code", std::string("evidence_unavailable")),
                        precheck.m_strCreatedAt);
                }
            } catch (const std::exception &) {
                recheck = ctOverlayRecheckUnavailable(
                    jsOverlay, "evidence_unavailable", precheck.m_strCreatedAt);
            }
            jsRechecks.push_back(ctOverlayRecheckToJson(recheck));
        }
        return jsRechecks;
    };

    bool bUseV2 = false;
    bool bUsePlanOp = false;
    bool bUseAttributionOp = false;
    bool bUseAttributionV2Op = false;
    bool bUseOrderReportOp = false;
    bool bUseCompletionOp = false;
    bool bUseSettlementOp = false;
    bool bUseStrictRecollectionCv49 = false;
    const auto fnHasRecollectionScope = [&](const Json &jsState) -> bool {
        if (jsState.contains("recollection_allocation")) return true;
        Json jsRow;
        return !readRecollectionCommitment(*m_meta, strProjectId,
                                           ctStringField(jsState, "task_id"),
                                           ctStringField(jsState, "scene_id"), jsRow) ||
               !jsRow.is_null();
    };
    if (strCanonical == "create") {
        const std::string strTaskId =
            ctDeriveId(strProjectId, "create", strScopedKey);
        jsCommandInput["collection_task_id"] = strTaskId;
        if (jsInput.contains("source")) bUsePlanOp = true;
        if (fnRecollectionStrictCloseEnabled() &&
            (bUsePlanOp || fnHasRecollectionScope(jsInput))) {
            bUseStrictRecollectionCv49 = true;
        }
    } else if (strCanonical == "confirm") {
        const auto optState = fnLoadState();
        if (!optState.has_value()) {
            return ctError(404, "not_found", "采集任务不存在");
        }
        bUseV2 = ctTaskMigrated(*optState);
        if (const auto optFailure = fnVersionAndState(*optState, "draft", "invalid_state")) {
            return *optFailure;
        }
        if (fnRecollectionStrictCloseEnabled() &&
            (optState->contains("source") || fnHasRecollectionScope(*optState))) {
            bUseStrictRecollectionCv49 = true;
        }
    } else if (strCanonical == "assign") {
        const auto optState = fnLoadState();
        if (!optState.has_value()) {
            return ctError(404, "not_found", "采集任务不存在");
        }
        bUseV2 = ctTaskMigrated(*optState);
        CtOutcome versionOutcome;
        if (!ctExpectedVersion(jsInput, *optState, versionOutcome)) {
            return fnFail(versionOutcome);
        }
        const std::string strStatus = ctStringField(*optState, "status");
        if (strStatus != "confirmed" && strStatus != "in_progress") {
            return ctError(409, "invalid_state", "任务确认后才能分配执行单",
                           {{"status", strStatus}});
        }
        const std::string strTaskId = ctStringField(*optState, "collection_task_id");
        jsCommandInput["execution_order_id"] =
            ctDeriveId(strProjectId, "order|" + strTaskId, strScopedKey);
        if (fnRecollectionStrictCloseEnabled() && fnHasRecollectionScope(*optState)) {
            bUseStrictRecollectionCv49 = true;
        }
    } else if (strCanonical == "register") {
        const auto optState = fnLoadState();
        if (!optState.has_value()) {
            return ctError(404, "not_found", "采集任务不存在");
        }
        bUseV2 = ctTaskMigrated(*optState);
        CtOutcome versionOutcome;
        if (!ctExpectedVersion(jsInput, *optState, versionOutcome)) {
            return fnFail(versionOutcome);
        }
        if (!ctTaskAcceptsDeliveryFacts(*optState)) {
            return ctError(409, "invalid_state",
                           "只有进行中或待验收的任务可以登记 Episode");
        }
        CtCollections collections;
        const std::string strTaskId = ctStringField(*optState, "collection_task_id");
        if (!ctLoadCollections(*m_meta, strProjectId, strTaskId, collections)) {
            return ctError(503, "database_unavailable", "采集任务记录读取不完整");
        }
        const std::string strOrderId = ctStringField(jsInput, "execution_order_id");
        const Json *pOrder = nullptr;
        for (const Json &jsOrder : collections.m_vOrders) {
            if (ctStringField(jsOrder, "execution_order_id") == strOrderId) {
                pOrder = &jsOrder;
                break;
            }
        }
        if (pOrder == nullptr) {
            return ctError(404, "not_found", "执行单不属于此任务");
        }
        if (bUseV2 && ctOrderRevision(*pOrder) != ctActiveRevision(*optState)) {
            return ctError(409, "invalid_state", "执行单属于旧修订，不能登记到当前目标");
        }
        const Json jsArtifact = jsInput.value("artifact", Json::object());
        if (!ctValidArtifactShape(jsArtifact)) {
            return ctError(422, "invalid_artifact", "artifact 固定引用不完整");
        }
        EngineResult prepared;
        try {
            prepared = prepareActiveLearningEvidence(strProjectId, "collection_episode",
                                                     jsArtifact);
        } catch (const std::exception &) {
            return ctError(409, "evidence_unavailable", "Episode 证据暂时不可读");
        }
        if (prepared.m_nStatus != 200) {
            return ctError(409, "evidence_unavailable", "Episode 证据不可读");
        }
        CtObservationResult observation = ctNormalizeObservation(
            *optState, *pOrder, jsArtifact, prepared.m_jsBody, precheck.m_strCreatedAt);
        if (!observation.m_bOk) {
            return ctError(409, observation.m_strCode, observation.m_strMessage);
        }
        const Json jsGuards =
            observation.m_jsObservation.value("guards", Json::object());
        if (!ctGuardsComplete(jsGuards) || !fnGuard(strProjectId, jsGuards)) {
            return ctError(409, "evidence_changed", "Episode 证据守卫已变化或未完整");
        }
        jsCommandInput["prepared"] = {{"record",
                                       ctObjectField(prepared.m_jsBody, "record")},
                                      {"guards", jsGuards}};
    } else if (strCanonical == "refresh") {
        const auto optState = fnLoadState();
        if (!optState.has_value()) {
            return ctError(404, "not_found", "采集任务不存在");
        }
        bUseV2 = ctTaskMigrated(*optState);
        CtOutcome versionOutcome;
        if (!ctExpectedVersion(jsInput, *optState, versionOutcome)) {
            return fnFail(versionOutcome);
        }
        if (ctStringField(*optState, "status") == "draft") {
            return ctError(409, "invalid_state", "草稿任务没有可核验的证据");
        }
        CtCollections collections;
        const std::string strTaskId = ctStringField(*optState, "collection_task_id");
        if (!ctLoadCollections(*m_meta, strProjectId, strTaskId, collections)) {
            return ctError(503, "database_unavailable", "采集任务记录读取不完整");
        }
        const Json jsActiveTaskRef = ctTaskRef(*optState);
        if (bUseV2 &&
            ctHasActiveResolvedOverlay(*m_meta, strProjectId, strTaskId,
                                       jsActiveTaskRef)) {
            // 含生效覆盖行的 refresh 必须走 cv21，旧 cv18 节点会因版本门控 fail-stop，
            // 不能忽略 attribution_overlay_rechecks 直接提交。
            bUseAttributionV2Op = true;
            if (!collectionTaskAttributionV2Enabled()) {
                return ctError(
                    503, "cluster_version_too_old",
                    "归属覆盖行复核需要全部成员支持 cv21，暂不能刷新");
            }
        }
        CtCollections activeCollections;
        const CtCollections &active = bUseV2
            ? (activeCollections = ctFilterCollectionsForRevision(
                   collections, ctActiveRevision(*optState)))
            : collections;
        if (bUseV2) {
            jsCommandInput["attribution_overlay_rechecks"] =
                fnBuildOverlayRechecks(strTaskId, jsActiveTaskRef);
        }
        Json jsObservations = Json::array();
        Json jsUnavailable = Json::array();
        Json jsEpisodeIds = Json::array();
        for (const Json &jsEpisode : active.m_vEpisodes) {
            jsEpisodeIds.push_back(ctStringField(jsEpisode, "episode_id"));
            const Json *pOrder = nullptr;
            for (const Json &jsOrder : active.m_vOrders) {
                if (ctStringField(jsOrder, "execution_order_id") ==
                    ctStringField(jsEpisode, "execution_order_id")) {
                    pOrder = &jsOrder;
                    break;
                }
            }
            if (pOrder == nullptr) {
                jsUnavailable.push_back(
                    {{"episode_id", ctStringField(jsEpisode, "episode_id")},
                     {"reason", "execution_order_missing"}});
                continue;
            }
            EngineResult rechecked;
            try {
                rechecked = prepareActiveLearningEvidence(
                    strProjectId, "collection_episode",
                    jsEpisode.value("artifact", Json::object()));
            } catch (const std::exception &) {
                jsUnavailable.push_back(
                    {{"episode_id", ctStringField(jsEpisode, "episode_id")},
                     {"reason", "evidence_unavailable"}});
                continue;
            }
            if (rechecked.m_nStatus != 200) {
                jsUnavailable.push_back(
                    {{"episode_id", ctStringField(jsEpisode, "episode_id")},
                     {"reason", "evidence_unavailable"}});
                continue;
            }
            CtObservationResult observation = ctNormalizeObservation(
                *optState, *pOrder, jsEpisode.value("artifact", Json::object()),
                rechecked.m_jsBody, precheck.m_strCreatedAt);
            if (!observation.m_bOk) {
                jsUnavailable.push_back(
                    {{"episode_id", ctStringField(jsEpisode, "episode_id")},
                     {"reason", "evidence_changed"}});
                continue;
            }
            jsObservations.push_back(observation.m_jsObservation);
        }
        jsCommandInput["observations"] = jsObservations;
        jsCommandInput["unavailable"] = jsUnavailable;
        jsCommandInput["episode_ids"] = jsEpisodeIds;
    } else if (strCanonical == "dispose") {
        const auto optState = fnLoadState();
        if (!optState.has_value()) {
            return ctError(404, "not_found", "采集任务不存在");
        }
        bUseV2 = ctTaskMigrated(*optState);
        CtOutcome versionOutcome;
        if (!ctExpectedVersion(jsInput, *optState, versionOutcome)) {
            return fnFail(versionOutcome);
        }
        if (!ctTaskAcceptsDeliveryFacts(*optState)) {
            return ctError(409, "invalid_state",
                           "只有进行中或待验收的任务可以处置执行单");
        }
        const std::string strDisposition = ctStringField(jsInput, "disposition");
        if (strDisposition != "reported_done" && strDisposition != "cancel_unconfirmed") {
            return ctError(400, "invalid_request",
                           "disposition 必须是 reported_done/cancel_unconfirmed");
        }
        CtCollections collections;
        const std::string strTaskId = ctStringField(*optState, "collection_task_id");
        if (!ctLoadCollections(*m_meta, strProjectId, strTaskId, collections)) {
            return ctError(503, "database_unavailable", "采集任务记录读取不完整");
        }
        const std::string strOrderId = ctStringField(jsInput, "execution_order_id");
        const Json *pOrder = nullptr;
        for (const Json &jsOrder : collections.m_vOrders) {
            if (ctStringField(jsOrder, "execution_order_id") == strOrderId) {
                pOrder = &jsOrder;
                break;
            }
        }
        if (pOrder == nullptr) {
            return ctError(404, "not_found", "执行单不属于此任务");
        }
        if (ctStringField(*pOrder, "status") != "open") {
            return ctError(409, "invalid_state", "执行单已处置，不能重复处置");
        }
    } else if (strCanonical == "close") {
        const auto optState = fnLoadState();
        if (!optState.has_value()) {
            return ctError(404, "not_found", "采集任务不存在");
        }
        bUseV2 = ctTaskMigrated(*optState);
        const bool bAcceptShortfall = ctBoolField(jsInput, "accept_shortfall");
        if (bAcceptShortfall) {
            if (!fnRecollectionSettlementEnabled()) {
                return ctError(503, "cluster_version_too_old",
                               "复采缺额结项需要全部成员支持 cv42");
            }
            if (!optState->contains("recollection_allocation")) {
                return ctError(409, "recollection_conflict",
                               "缺额结项只适用于已分配复采额度的任务");
            }
            bUseSettlementOp = true;
        } else if (optState->contains("recollection_allocation")) {
            if (!fnRecollectionStrictCloseEnabled()) {
                return ctError(503, "cluster_version_too_old",
                               "复采任务严格结项核对需要全部成员支持 cv49");
            }
            bUseStrictRecollectionCv49 = true;
        }
        CtOutcome versionOutcome;
        if (!ctExpectedVersion(jsInput, *optState, versionOutcome)) {
            return fnFail(versionOutcome);
        }
        if (!ctTaskAcceptsDeliveryFacts(*optState)) {
            return ctError(409, "invalid_state",
                           "只有进行中或待验收的任务可以结项");
        }
        CtCollections collections;
        const std::string strTaskId = ctStringField(*optState, "collection_task_id");
        if (!ctLoadCollections(*m_meta, strProjectId, strTaskId, collections)) {
            return ctError(503, "database_unavailable", "采集任务记录读取不完整");
        }
        const Json jsActiveTaskRef = ctTaskRef(*optState);
        if (bUseV2 &&
            ctHasActiveResolvedOverlay(*m_meta, strProjectId, strTaskId,
                                       jsActiveTaskRef)) {
            // 含生效覆盖行的结项必须携带复核结果；cv42 缺额结项复用同一复核输入，
            // 旧 cv18/cv21 路径保持原有能力门控。
            if (!bUseSettlementOp) {
                bUseAttributionV2Op = true;
                if (!collectionTaskAttributionV2Enabled()) {
                    return ctError(
                        503, "cluster_version_too_old",
                        "归属覆盖行复核需要全部成员支持 cv21，暂不能结项");
                }
            }
        }
        CtCollections activeCollections;
        CtCollections &active = bUseV2 ? activeCollections : collections;
        const uint64_t u64ActiveRevision = ctActiveRevision(*optState);
        uint64_t u64ActiveTarget = ctUnsignedField(*optState, "target_count");
        if (bUseV2) {
            activeCollections = ctFilterCollectionsForRevision(collections,
                                                               u64ActiveRevision);
            const auto optBody = ctReadRevisionBody(*m_meta, strProjectId, strTaskId,
                                                    u64ActiveRevision);
            if (!optBody.has_value()) {
                return ctError(409, "invalid_state", "当前修订正文缺失");
            }
            u64ActiveTarget = ctUnsignedField(*optBody, "target_count");
        }
        if (collections.m_vOrders.empty()) {
            return ctError(409, "invalid_state", "任务没有执行单，不能结项");
        }
        const bool bLifecycleStrict =
            bUseV2 || ctUnsignedField(*optState, "order_lifecycle_model") >= 2;
        CtOutcome orders = ctValidateCloseOrders(
            *m_meta, strProjectId, strTaskId, *optState, collections.m_vOrders,
            bUseSettlementOp, bLifecycleStrict, bUseStrictRecollectionCv49);
        if (!orders.m_bOk) return fnFail(orders);
        if (bUseV2) {
            Json jsOverlayRechecks =
                fnBuildOverlayRechecks(strTaskId, jsActiveTaskRef);
            for (const Json &jsRecheck : jsOverlayRechecks) {
                if (ctStringField(jsRecheck, "status") != "verified") {
                    return ctError(
                        409, "evidence_unavailable",
                        "归属覆盖行的固定 raw/provenance/control/derived 字节复核失败",
                        {{"record_id", ctStringField(jsRecheck, "record_id")},
                         {"code", ctStringField(jsRecheck, "code")}});
                }
            }
            jsCommandInput["attribution_overlay_rechecks"] = jsOverlayRechecks;
        }
        Json jsObservations = Json::array();
        Json jsUnavailable = Json::array();
        Json jsEpisodeIds = Json::array();
        for (const Json &jsEpisode : active.m_vEpisodes) {
            jsEpisodeIds.push_back(ctStringField(jsEpisode, "episode_id"));
            const Json *pOrder = nullptr;
            for (const Json &jsOrder : active.m_vOrders) {
                if (ctStringField(jsOrder, "execution_order_id") ==
                    ctStringField(jsEpisode, "execution_order_id")) {
                    pOrder = &jsOrder;
                    break;
                }
            }
            if (pOrder == nullptr) {
                return ctError(409, "evidence_unavailable",
                               "Episode 绑定的执行单不存在");
            }
            EngineResult rechecked;
            try {
                rechecked = prepareActiveLearningEvidence(
                    strProjectId, "collection_episode",
                    jsEpisode.value("artifact", Json::object()));
            } catch (const std::exception &) {
                return ctError(409, "evidence_unavailable", "Episode 证据暂时不可读");
            }
            if (rechecked.m_nStatus != 200) {
                return ctError(409, "evidence_unavailable", "Episode 证据暂时不可读");
            }
            CtObservationResult observation = ctNormalizeObservation(
                *optState, *pOrder, jsEpisode.value("artifact", Json::object()),
                rechecked.m_jsBody, precheck.m_strCreatedAt);
            if (!observation.m_bOk) {
                return ctError(409, observation.m_strCode, observation.m_strMessage);
            }
            const Json jsGuards =
                observation.m_jsObservation.value("guards", Json::object());
            if (!ctGuardsComplete(jsGuards) || !fnGuard(strProjectId, jsGuards)) {
                return ctError(409, "evidence_changed",
                               "重新核验的证据守卫已变化，暂不能结项");
            }
            jsObservations.push_back(observation.m_jsObservation);
        }
        Json jsCounts = ctComputeCounts(*optState, active.m_vOrders, active.m_vEpisodes,
                                        bUseV2 ? u64ActiveRevision : 0,
                                        bUseV2 ? u64ActiveTarget : 0);
        if (ctUnsignedField(jsCounts, "qualified_count") <
            ctUnsignedField(jsCounts, "target_count")) {
            // 用重新核验后的观察重算，避免拿旧快照结项。
            Json jsStateCopy = *optState;
            CtCollections collectionsCopy = active;
            CtContext probe = precheck;
            Json jsProbeInput = {{"episode_ids", jsEpisodeIds},
                                 {"observations", jsObservations},
                                 {"unavailable", jsUnavailable}};
            CtOutcome applied = ctApplyObservations(probe, jsStateCopy, collectionsCopy,
                                                     jsProbeInput, true, nullptr);
            if (!applied.m_bOk) return fnFail(applied);
            jsCounts = ctComputeCounts(jsStateCopy, collectionsCopy.m_vOrders,
                                       collectionsCopy.m_vEpisodes,
                                       bUseV2 ? u64ActiveRevision : 0,
                                       bUseV2 ? u64ActiveTarget : 0);
            if (ctUnsignedField(jsCounts, "qualified_count") <
                    ctUnsignedField(jsCounts, "target_count") &&
                !bUseSettlementOp) {
                return ctError(409, "target_not_met", "重新核验后仍未达到目标",
                               {{"counts", jsCounts}});
            }
        }
        jsCommandInput["observations"] = jsObservations;
        jsCommandInput["unavailable"] = jsUnavailable;
        jsCommandInput["episode_ids"] = jsEpisodeIds;
    } else if (strCanonical == "reopen") {
        const auto optState = fnLoadState();
        if (!optState.has_value()) {
            return ctError(404, "not_found", "采集任务不存在");
        }
        bUseV2 = ctTaskMigrated(*optState);
        if (const auto optFailure =
                fnVersionAndState(*optState, "completed", "invalid_state")) {
            return *optFailure;
        }
        if (fnRecollectionStrictCloseEnabled() && fnHasRecollectionScope(*optState)) {
            bUseStrictRecollectionCv49 = true;
        }
    } else if (ctRevisionOperation(strCanonical)) {
        bUseV2 = true;
        const auto optState = fnLoadState();
        if (!optState.has_value()) {
            return ctError(404, "not_found", "采集任务不存在");
        }
        CtOutcome versionOutcome;
        if (!ctExpectedVersion(jsInput, *optState, versionOutcome)) {
            return fnFail(versionOutcome);
        }
        if (strCanonical == "revise") {
            if (ctStringField(*optState, "status") == "draft") {
                return ctError(409, "invalid_state", "草稿任务确认后才能建立修订");
            }
            if (!ctTaskRef(*optState).is_object()) {
                return ctError(409, "invalid_state", "任务固定引用不完整");
            }
        } else {
            if (!ctTaskMigrated(*optState)) {
                return ctError(409, "invalid_state", "任务尚未进入修订模型");
            }
            uint64_t u64Revision = 0;
            if (!ctJsonUnsigned(jsInput.value("revision", Json()), u64Revision) ||
                u64Revision == 0) {
                return ctError(400, "invalid_request", "revision 必须是正整数");
            }
            if (strCanonical == "activate") {
                const std::string strStatus = ctStringField(*optState, "status");
                if (strStatus != "confirmed" && strStatus != "in_progress") {
                    return ctError(409, "invalid_state",
                                   "只有确认或进行中的任务可以激活修订");
                }
                if (fnRecollectionStrictCloseEnabled() && fnHasRecollectionScope(*optState)) {
                    bUseStrictRecollectionCv49 = true;
                }
            }
        }
        jsCommandInput["collection_task_id"] =
            ctStringField(*optState, "collection_task_id");
    } else if (ctOrderLifecycleOperation(strCanonical)) {
        bUseV2 = true;
        const auto optState = fnLoadState();
        if (!optState.has_value()) {
            return ctError(404, "not_found", "采集任务不存在");
        }
        CtOutcome versionOutcome;
        if (!ctExpectedVersion(jsInput, *optState, versionOutcome)) {
            return fnFail(versionOutcome);
        }
        if (strCanonical == "order-revise") {
            if (ctStringField(*optState, "status") != "in_progress") {
                return ctError(409, "invalid_state",
                               "只有进行中的任务可以替换执行单");
            }
            if (fnRecollectionStrictCloseEnabled() && fnHasRecollectionScope(*optState)) {
                bUseStrictRecollectionCv49 = true;
            }
        } else {
            if (!ctTaskAcceptsDeliveryFacts(*optState)) {
                const std::string strStatus = ctStringField(*optState, "status");
                if (strStatus == "completed" || strStatus == "cancelled") {
                    if (!fnRecollectionStrictCloseEnabled()) {
                        return ctError(
                            503, "cluster_version_too_old",
                            "已完成/已取消任务的执行单取消恢复需要全部成员支持 cv49");
                    }
                    bUseStrictRecollectionCv49 = true;
                }
            }
            if (!ctTaskAcceptsOrderCancel(*optState, bUseStrictRecollectionCv49)) {
                return ctError(409, "invalid_state",
                               "当前任务状态不允许变更执行单取消状态");
            }
        }
        const std::string strTaskId = ctStringField(*optState, "collection_task_id");
        CtCollections collections;
        if (!ctLoadCollections(*m_meta, strProjectId, strTaskId, collections)) {
            return ctError(503, "database_unavailable", "采集任务记录读取不完整");
        }
        const std::string strOrderId = ctStringField(jsInput, "execution_order_id");
        const Json *pOrder = nullptr;
        for (const Json &jsOrder : collections.m_vOrders) {
            if (ctStringField(jsOrder, "execution_order_id") == strOrderId) {
                pOrder = &jsOrder;
                break;
            }
        }
        if (pOrder == nullptr) {
            return ctError(404, "not_found", "执行单不属于此任务");
        }
        if (!ctExactFixedRef(ctOrderRef(*pOrder),
                             jsInput.value("execution_order_ref", Json()))) {
            return ctError(409, "reference_mismatch", "执行单固定引用不匹配");
        }
        if (strCanonical == "cancel-request" &&
            !ctOrderCanRequestCancel(*pOrder)) {
            return ctError(409, "invalid_state", "执行单已处置，不能请求取消");
        }
        jsCommandInput["collection_task_id"] = strTaskId;
    } else if (strCanonical == "plan-feedback") {
        bUsePlanOp = true;
        const std::string strTaskId = ctStringField(jsInput, "collection_task_id");
        const std::string strClosureId = ctStringField(jsInput, "closure_id");
        const std::string strBatchId = ctStringField(jsInput, "batch_id");
        const Json jsArtifact = jsInput.value("artifact", Json::object());
        if (!ctIsTaskId(strClosureId) ||
            !ctValidText(strBatchId, kCtMaxEpisodeIdBytes, false) ||
            !ctValidArtifactShape(jsArtifact)) {
            return ctError(400, "invalid_request", "计划反馈字段无效");
        }
        const auto optState = fnLoadState();
        if (!optState.has_value()) {
            return ctError(404, "not_found", "采集任务不存在");
        }
        if (jsInput.contains("expected_state_version")) {
            CtOutcome versionOutcome;
            if (!ctExpectedVersion(jsInput, *optState, versionOutcome)) {
                return fnFail(versionOutcome);
            }
        }
        CtCollections collections;
        if (!ctLoadCollections(*m_meta, strProjectId, strTaskId, collections)) {
            return ctError(503, "database_unavailable", "采集任务记录读取不完整");
        }
        const Json *pClosure = ctFindClosure(collections, strClosureId);
        if (pClosure == nullptr) {
            return ctError(404, "not_found", "结项记录不存在");
        }
        const std::string strReason = ctStringField(jsInput, "reason");
        if (!ctValidText(strReason, kCtMaxReasonBytes, true)) {
            return ctError(400, "invalid_request", "计划反馈原因必填");
        }
        // 先按固定 CT 修订/闭包/批次查历史回执；同 pin+reason 的 replay 不读取
        // AL 证据、质检或 Blob，避免证据后来吊销/删除时改变已接收事实。
        const std::string strArtifactSha = ctStringField(jsArtifact, "sha256");
        const uint64_t u64TaskRevision = ctRevisionOfRef(
            pClosure->value("task_ref", Json()), 1);
        if (const auto optReceipt = ctReadRecord(
                *m_meta,
                ctPlanFeedbackReceiptKey(strProjectId, strTaskId, u64TaskRevision,
                                         strClosureId, strBatchId),
                "collection plan feedback receipt");
            optReceipt.has_value()) {
            if (ctStringField(*optReceipt, "artifact_sha256") == strArtifactSha &&
                ctSameFixedArtifact(optReceipt->value("artifact", Json()), jsArtifact) &&
                ctStringField(*optReceipt, "reason") == strReason) {
                EngineResult replay{200, *optReceipt};
                replay.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
                return replay;
            }
            return ctError(409, "record_conflict",
                           "同一固定 CT 版本/闭包/批次已有不同反馈内容");
        }
        const uint64_t u64ClosureSeq = ctUnsignedField(*pClosure, "closure_seq");
        const auto optEvidence = ctReadRecord(
            *m_meta, ctClosureEvidenceKey(strProjectId, strTaskId, u64ClosureSeq),
            "collection closure evidence");
        if (!optEvidence.has_value()) {
            return ctError(503, "database_unavailable", "结项固定证据不可读");
        }
        const Json jsEpisodes = optEvidence->value("episodes", Json::array());
        const Json jsSource = ctSourceForClosure(*m_meta, *optState, *pClosure);
        if (jsSource.empty()) {
            return ctError(409, "source_missing", "采集任务没有冻结计划来源");
        }
        EngineResult prepared;
        try {
            prepared = prepareActiveLearningEvidence(strProjectId, "record", jsArtifact);
        } catch (const std::exception &) {
            return ctError(503, "evidence_unavailable", "计划反馈证据暂时不可读");
        }
        if (prepared.m_nStatus != 200) {
            const Json jsError = prepared.m_jsBody.value("error", Json::object());
            return ctError(prepared.m_nStatus,
                           jsError.value("code", std::string("evidence_unavailable")),
                           jsError.value("message", std::string("计划反馈证据不可读")));
        }
        const Json jsRecord = ctObjectField(prepared.m_jsBody, "record");
        const Json jsGuards = ctObjectField(prepared.m_jsBody, "guards");
        if (!ctGuardsComplete(jsGuards) || !fnGuard(strProjectId, jsGuards)) {
            return ctError(409, "evidence_changed", "计划反馈证据守卫已变化");
        }
        if (!ctSameFixedArtifact(ctObjectField(jsRecord, "artifact"), jsArtifact)) {
            return ctError(409, "reference_mismatch",
                           "已准备记录 artifact 与请求固定引用不一致");
        }
        CtOutcome recordCheck = ctValidatePlanFeedbackRecord(
            jsSource, *pClosure, jsEpisodes, collections, strBatchId, jsRecord);
        if (!recordCheck.m_bOk) return fnFail(recordCheck);
        jsCommandInput["collection_task_id"] = strTaskId;
        jsCommandInput["closure_id"] = strClosureId;
        jsCommandInput["batch_id"] = strBatchId;
        jsCommandInput["reason"] = strReason;
        jsCommandInput["artifact"] = jsArtifact;
        jsCommandInput["prepared"] = {{"record", jsRecord}, {"guards", jsGuards}};
    } else if (strCanonical == "record-attribution-difference") {
        bUseAttributionOp = true;
        const std::string strTaskId = ctStringField(jsInput, "collection_task_id");
        const auto optState = fnLoadState();
        if (!optState.has_value()) {
            return ctError(404, "not_found", "采集任务不存在");
        }
        // CAS 在 apply 内、且仅在新建事件时检查；同 record_id+同内容 replay 必须
        // 在 expected_state_version 推进后仍能返回首条结果。
        jsCommandInput["collection_task_id"] = strTaskId;
    } else if (strCanonical == "record-attribution-correction") {
        bUseAttributionV2Op = true;
        const std::string strTaskId = ctStringField(jsInput, "collection_task_id");
        const std::string strRecordId = ctStringField(jsInput, "record_id");
        const std::string strSupersedes = ctStringField(jsInput, "supersedes_record_id");
        if (!ctValidAttributionRecordId(strRecordId) ||
            (!strSupersedes.empty() &&
             !ctValidAttributionRecordId(strSupersedes))) {
            return ctError(400, "invalid_request",
                           "record_id/supersedes_record_id 无效");
        }
        const auto optState = fnLoadState();
        if (!optState.has_value()) {
            return ctError(404, "not_found", "采集任务不存在");
        }
        CtCollections collections;
        if (!ctLoadCollections(*m_meta, strProjectId, strTaskId, collections)) {
            return ctError(503, "database_unavailable", "采集任务记录读取不完整");
        }
        CollectionAttributionSubjectIdentity subject;
        CtOutcome subjectOutcome = ctBuildAttributionSubject(
            *m_meta, strProjectId, strTaskId, collections,
            jsInput.value("subject", Json()), subject);
        if (!subjectOutcome.m_bOk) return fnFail(subjectOutcome);
        const CollectionAttributionReviewParse parsed =
            parseCollectionAttributionReview(jsInput.value("review", Json()));
        if (!parsed.m_bOk) {
            return ctError(400, parsed.m_strCode, parsed.m_strMessage);
        }
        // 同 record 身份重放：先查 durable event，命中后不得再读 QC/raw/guards。
        {
            Json jsReplayEvent;
            std::string strReplayCode;
            std::string strReplayMessage;
            const int nReplay = ctLookupAttributionEventReplay(
                *m_meta, strProjectId, strTaskId, strRecordId, strSupersedes,
                subject, parsed.m_review, jsReplayEvent, strReplayCode,
                strReplayMessage);
            if (nReplay == 2) {
                return ctError(ctHttpStatus(strReplayCode), strReplayCode,
                               strReplayMessage);
            }
            if (nReplay == 1) {
                EngineResult replay{
                    200,
                    {{"status", "replayed"},
                     {"affects_counts", false},
                     {"event", jsReplayEvent},
                     {"record_id", strRecordId},
                     {"content_sha256", collectionAttributionContentDigest(
                                             subject, parsed.m_review)},
                     {"state_version",
                      ctUnsignedField(*optState, "state_version")}}};
                replay.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
                return replay;
            }
        }
        if (parsed.m_review.m_eDecision == CollectionAttributionDecision::kResolve) {
            const bool bVerifiedReceiptSubject =
                subject.m_eKind == CollectionAttributionSubjectKind::kReceiptItem;
            CtAttributionSubjectEvidence evidence;
            CtOutcome evidenceOutcome = ctResolveAttributionSubjectEvidence(
                *m_meta, strProjectId, strTaskId, collections, subject, evidence);
            if (!evidenceOutcome.m_bOk) return fnFail(evidenceOutcome);
            // 自然模型：resolved=原始执行任务/执行单，credit=当前生效修订。
            if (!parsed.m_review.m_optResolvedTaskRef.has_value() ||
                !parsed.m_review.m_optResolvedOrderRef.has_value() ||
                !parsed.m_review.m_optCreditTaskRef.has_value()) {
                return ctError(
                    409, "attribution_resolve_not_enabled",
                    "resolve 必须给出 resolved_task_ref/resolved_order_ref/credit_task_ref");
            }
            const Json jsCurrentTaskRef = ctTaskRef(*optState);
            if (!bVerifiedReceiptSubject) {
                if (!ctExactFixedRef(
                        ctAttributionTaskRefJson(*parsed.m_review.m_optResolvedTaskRef),
                        evidence.m_jsReportedTaskRef) ||
                    !ctExactFixedRef(
                        ctAttributionOrderRefJson(*parsed.m_review.m_optResolvedOrderRef),
                        evidence.m_jsReportedOrderRef)) {
                    return ctError(
                        409, "attribution_resolve_not_enabled",
                        "resolved_task_ref/resolved_order_ref 必须等于原始执行任务/执行单");
                }
            }
            // credit 目标对两种 subject 都必须是当前生效修订：receipt 可以纠正错误
            // 上报的任务/执行单，但不能把 credit 记到历史或已丢弃的版本上。
            if (!jsCurrentTaskRef.is_object() ||
                !ctExactFixedRef(
                    ctAttributionTaskRefJson(*parsed.m_review.m_optCreditTaskRef),
                    jsCurrentTaskRef)) {
                return ctError(
                    409, "attribution_resolve_not_enabled",
                    "credit_task_ref 必须等于当前生效修订引用");
            }
            EngineResult prepared;
            try {
                prepared = prepareActiveLearningEvidence(
                    strProjectId, "collection_episode", evidence.m_jsEvidenceArtifact);
            } catch (const std::exception &) {
                return ctError(503, "evidence_unavailable", "归属证据暂时不可读");
            }
            if (prepared.m_nStatus != 200) {
                const Json jsError = prepared.m_jsBody.value("error", Json::object());
                return ctError(prepared.m_nStatus,
                               jsError.value("code",
                                             std::string("evidence_unavailable")),
                               jsError.value("message",
                                             std::string("归属证据不可读")));
            }
            const Json jsRecord = ctObjectField(prepared.m_jsBody, "record");
            const Json jsGuards = ctObjectField(prepared.m_jsBody, "guards");
            if (!ctGuardsComplete(jsGuards) || !fnGuard(strProjectId, jsGuards)) {
                return ctError(409, "evidence_changed", "归属证据守卫已变化");
            }
            if (!ctAttributionRecordCreditable(jsRecord)) {
                return ctError(
                    409, "evidence_not_qualified",
                    "归属证据未交付或当前未通过质检，不能生成 resolved credit",
                    {{"episode_id", ctStringField(jsRecord, "episode_id")},
                     {"recording_status",
                      ctStringField(jsRecord, "recording_status")},
                     {"delivered", ctBoolField(jsRecord, "delivered")},
                     {"qualification",
                      ctStringField(jsRecord, "qualification")}});
            }
            if (!ctSameFixedArtifact(ctObjectField(jsRecord, "artifact"),
                                     evidence.m_jsEvidenceArtifact) ||
                ctStringField(jsRecord, "episode_id") != subject.m_strEpisodeId) {
                return ctError(409, "reference_mismatch",
                               "归属证据与主体/固定引用不一致");
            }
            // 服务端只承认已核验证据自身固定的任务/执行单 pin。receipt_item 允许上报
            // 元数据错误，但 resolved 不能绕过该 pin；登记 Episode 仍要求与原始行一致。
            if (!ctExactFixedRef(
                    ctAttributionTaskRefJson(*parsed.m_review.m_optResolvedTaskRef),
                    jsRecord.value("collection_task_ref", Json())) ||
                !ctExactFixedRef(
                    ctAttributionOrderRefJson(*parsed.m_review.m_optResolvedOrderRef),
                    jsRecord.value("execution_order_ref", Json()))) {
                return ctError(
                    409,
                    bVerifiedReceiptSubject ? "support_pin_missing" : "reference_mismatch",
                    "resolved 引用与已核验证据固定 pin 不一致");
            }
            jsCommandInput["prepared"] = {{"record", jsRecord}, {"guards", jsGuards}};
        }
        jsCommandInput["collection_task_id"] = strTaskId;
    } else if (strCanonical == "pending-acceptance" ||
               strCanonical == "resume" || strCanonical == "cancel") {
        const auto optState = fnLoadState();
        if (!optState.has_value()) {
            return ctError(404, "not_found", "采集任务不存在");
        }
        if (strCanonical == "cancel" &&
            optState->contains("recollection_allocation")) {
            if (!fnRecollectionSettlementEnabled()) {
                return ctError(503, "cluster_version_too_old",
                               "复采取消结算需要全部成员支持 cv42");
            }
            if (const auto optFailure = fnVersionAndState(
                    *optState, std::string(), "version_conflict")) {
                return *optFailure;
            }
            bUseSettlementOp = true;
        } else {
            if (!collectionTaskCompletionV1Enabled()) {
                return ctError(503, "cluster_version_too_old",
                               "完成生命周期需要全部成员支持 cv23");
            }
            if (const auto optFailure = fnVersionAndState(
                    *optState, std::string(), "version_conflict")) {
                return *optFailure;
            }
            bUseCompletionOp = true;
        }
    } else if (strCanonical == "issue") {
        const std::string strTaskId = ctStringField(jsInput, "collection_task_id");
        const std::string strOrderId = ctStringField(jsInput, "execution_order_id");
        const std::string strTransferId = ctStringField(jsInput, "transfer_id");
        if (!ctValidTransferId(strTransferId)) {
            return ctError(400, "invalid_request", "transfer_id 无效");
        }
        const auto optState = fnLoadState();
        if (!optState.has_value()) {
            return ctError(404, "not_found", "采集任务不存在");
        }
        bUseV2 = ctTaskMigrated(*optState);
        const auto optExisting =
            ctReadHandoverOut(*m_meta, strProjectId, strTransferId);
        if (optExisting.has_value()) {
            if (ctStringField(*optExisting, "collection_task_id") != strTaskId ||
                ctStringField(*optExisting, "execution_order_id") != strOrderId) {
                return ctError(409, "transfer_conflict",
                               "同一 transfer_id 已绑定其他任务/执行单");
            }
            EngineResult replay{200, optExisting->value("response", Json::object())};
            replay.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
            return replay;
        }
        CtOutcome versionOutcome;
        if (!ctExpectedVersion(jsInput, *optState, versionOutcome)) {
            return fnFail(versionOutcome);
        }
        if (ctStringField(*optState, "status") != "in_progress") {
            return ctError(409, "invalid_state", "只有进行中的任务可以签发交接");
        }
        CtCollections collections;
        if (!ctLoadCollections(*m_meta, strProjectId, strTaskId, collections)) {
            return ctError(503, "database_unavailable", "采集任务记录读取不完整");
        }
        const Json *pOrder = nullptr;
        for (const Json &jsOrder : collections.m_vOrders) {
            if (ctStringField(jsOrder, "execution_order_id") == strOrderId) {
                pOrder = &jsOrder;
                break;
            }
        }
        if (pOrder == nullptr) {
            return ctError(404, "not_found", "执行单不属于此任务");
        }
        if (bUseV2 && ctOrderRevision(*pOrder) != ctActiveRevision(*optState)) {
            return ctError(409, "invalid_state", "执行单属于旧修订，不能签发当前交接");
        }
        if (ctStringField(*pOrder, "status") != "open" ||
            !ctStringField(*pOrder, "disposition").empty()) {
            return ctError(409, "invalid_state", "执行单已处置，不能签发交接");
        }
        jsCommandInput["collection_task_id"] = strTaskId;
        jsCommandInput["execution_order_id"] = strOrderId;
        jsCommandInput["transfer_id"] = strTransferId;
        if (fnRecollectionStrictCloseEnabled() && fnHasRecollectionScope(*optState)) {
            bUseStrictRecollectionCv49 = true;
        }
    } else if (strCanonical == "return-import") {
        const std::string strTaskId = ctStringField(jsInput, "collection_task_id");
        const Json jsArtifact = jsInput.value("artifact", Json::object());
        if (!ctValidArtifactShape(jsArtifact)) {
            return ctError(400, "invalid_request", "artifact 固定引用不完整");
        }
        if (ctStringField(jsArtifact, "path") != "manifest.json") {
            return ctError(422, "manifest_invalid",
                           "回流清单固定引用必须指向 manifest.json");
        }
        const auto optState = fnLoadState();
        if (!optState.has_value()) {
            return ctError(404, "not_found", "采集任务不存在");
        }
        // 任务一旦进入执行单生命周期模型，回流必须走 v2，才能接收带
        // cancel_request_id 的 cancel_received 事件；旧 v1 事件仍按普通事实保存。
        bUseV2 = ctTaskMigrated(*optState) ||
                 ctUnsignedField(*optState, "order_lifecycle_model") >= 2;
        std::string strManifestBytes;
        EngineResult resManifest =
            readActiveLearningArtifact(strProjectId, jsArtifact, strManifestBytes);
        if (resManifest.m_nStatus != 200) {
            const Json jsError = resManifest.m_jsBody.value("error", Json::object());
            return ctError(resManifest.m_nStatus,
                           jsError.value("code", std::string("evidence_unavailable")),
                           jsError.value("message", std::string("回流清单不可读取")));
        }
        const std::string strManifestSha = sha256Hex(strManifestBytes);
        if (strManifestSha != ctStringField(jsArtifact, "sha256")) {
            return ctError(422, "checksum_mismatch", "回流清单字节摘要不一致");
        }
        Json jsManifestIn;
        try {
            jsManifestIn = parseJsonStrict(strManifestBytes, "collection return manifest");
        } catch (const std::exception &) {
            return ctError(422, "manifest_invalid", "回流清单不是有效 JSON");
        }
        const std::string strTransferId = ctStringField(jsManifestIn, "transfer_id");
        if (!ctValidTransferId(strTransferId)) {
            return ctError(400, "invalid_request", "回流清单 transfer_id 无效");
        }
        // reported_done 的 collector 汇总字段只能经 cv22 命令落盘；旧 cv17/18
        // 回流遇到这些字段必须 fail-stop，不能静默丢弃后提交。
        for (const Json &jsEvent :
             jsManifestIn.value("execution_events", Json::array())) {
            if (!jsEvent.is_object()) continue;
            if (jsEvent.contains("reported_attempt_count") ||
                jsEvent.contains("reported_saved_count") ||
                jsEvent.contains("coverage") || jsEvent.contains("attempt_ids") ||
                jsEvent.contains("supersedes_report_id")) {
                bUseOrderReportOp = true;
                break;
            }
        }
        if (bUseOrderReportOp && !collectionTaskOrderReportV1Enabled()) {
            return ctError(
                503, "cluster_version_too_old",
                "执行单人工报告需要全部成员支持 cv22，暂不能接收");
        }
        const auto optExisting =
            ctReadReturnIn(*m_meta, strProjectId, strTransferId);
        if (optExisting.has_value()) {
            if (ctStringField(*optExisting, "collection_task_id") != strTaskId ||
                ctStringField(*optExisting, "manifest_sha256") != strManifestSha) {
                return ctError(409, "transfer_conflict",
                               "同一 transfer_id 已绑定其他任务或不同清单 SHA");
            }
            EngineResult replay{
                200,
                ctLabelReturnResponse(optExisting->value("response", Json::object()))};
            replay.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
            return replay;
        }
        CtCollections collections;
        if (!ctLoadCollections(*m_meta, strProjectId, strTaskId, collections)) {
            return ctError(503, "database_unavailable", "采集任务记录读取不完整");
        }
        const Json jsOrderRefIn = jsManifestIn.value("execution_order_ref", Json::object());
        const std::string strOrderId = ctStringField(jsOrderRefIn, "execution_order_id");
        const Json *pOrder = nullptr;
        for (const Json &jsOrder : collections.m_vOrders) {
            if (ctStringField(jsOrder, "execution_order_id") == strOrderId) {
                pOrder = &jsOrder;
                break;
            }
        }
        if (pOrder == nullptr) {
            return ctError(409, "reference_mismatch",
                           "回流清单的执行单不属于此任务");
        }
        const std::string strOutboundTransferId =
            ctStringField(jsManifestIn, "outbound_transfer_id");
        Json jsOutboundRecord;
        const CtReadStatus eOutboundStatus = ctReadRecordStatus(
            *m_meta, ctHandoverOutKey(strProjectId, strOutboundTransferId),
            strProjectId, strOutboundTransferId, jsOutboundRecord);
        if (eOutboundStatus == CtReadStatus::kError) {
            return ctError(503, "database_unavailable",
                           "出站交接记录不可读，不能判定为缺失");
        }
        const bool bOutboundPresent = eOutboundStatus == CtReadStatus::kOk;
        // 项目内 transfer_id 唯一：pending 与最终回执共用同一项目级身份。
        Json jsPendingProbe;
        const CtReadStatus ePendingProbe = ctReadRecordStatus(
            *m_meta, ctReturnPendingOwnerKey(strProjectId, strTransferId),
            strProjectId, strTransferId, jsPendingProbe);
        if (ePendingProbe == CtReadStatus::kError) {
            return ctError(503, "database_unavailable",
                           "pending 回流归属记录不可读");
        }
        const bool bPendingIdentityExists =
            ePendingProbe == CtReadStatus::kOk;
        if (bPendingIdentityExists) {
            if (ctStringField(jsPendingProbe, "collection_task_id") != strTaskId) {
                return ctError(409, "transfer_conflict",
                               "同一 transfer_id 已属于其他任务");
            }
            bUseCompletionOp = true;
        } else if (!bOutboundPresent &&
                   collectionTaskCompletionV1Enabled()) {
            // 只有在出站记录被证明不存在时才选择 cv23 暂存；读错误已在上方失败。
            bUseCompletionOp = true;
        }
        if (bUseCompletionOp && !collectionTaskCompletionV1Enabled()) {
            return ctError(503, "cluster_version_too_old",
                           "pending 回流需要全部成员支持 cv23");
        }
        if (!bOutboundPresent && !bUseCompletionOp) {
            return ctError(409, "reference_mismatch",
                           "回流清单引用的已签发交接不存在");
        }
        // 已标记完成生命周期的任务，常规回流也走 cv23。
        if (ctTaskCompletionMarked(*optState)) {
            bUseCompletionOp = true;
            if (!collectionTaskCompletionV1Enabled()) {
                return ctError(503, "cluster_version_too_old",
                               "任务已进入完成生命周期，但集群尚未全部支持 cv23");
            }
        }
        const bool bReturnPendingMode = !bOutboundPresent;
        // 出站交接存在时以签发封套为准（保留历史 r1 迟到数据）；只有缺失时用
        // pending 分支的任务/执行单绑定引用。
        const Json jsBoundTaskRef = bOutboundPresent
            ? ctObjectField(jsOutboundRecord, "collection_task_ref")
            : (pOrder->contains("collection_task_ref")
                   ? pOrder->value("collection_task_ref", Json())
                   : ctTaskRef(*optState));
        const Json jsBoundOrderRef = bOutboundPresent
            ? ctObjectField(jsOutboundRecord, "execution_order_ref")
            : ctOrderRef(*pOrder);
        if (!ctExactFixedRef(
                jsManifestIn.value("collection_task_ref", Json()),
                jsBoundTaskRef)) {
            return ctError(409, "reference_mismatch",
                           "回流清单的任务固定引用与执行单绑定不符");
        }
        const Json jsReturnRevisionBody =
            ctRevisionBodyForRef(*m_meta, *optState, jsBoundTaskRef);
        if (jsReturnRevisionBody.empty()) {
            return ctError(409, "reference_mismatch", "回流引用的任务修订正文缺失");
        }
        const uint64_t u64ReturnTaskRevision =
            ctRevisionOfRef(jsBoundTaskRef, 1);
        Json jsReturnTaskView =
            ctBuildTaskViewForReturn(*optState, jsBoundTaskRef, jsReturnRevisionBody);
        jsReturnTaskView["confirmed_at"] = ctEffectiveConfirmedAt(
            *m_meta, *optState, jsReturnRevisionBody, u64ReturnTaskRevision,
            ctRevisionLifecycleStatus(*m_meta, *optState, u64ReturnTaskRevision));
        Json jsReturnOrderView = *pOrder;
        jsReturnOrderView["ref"] = jsBoundOrderRef;
        Json jsManifest;
        CtOutcome validated = ctValidateReturnManifest(
            jsManifestIn, jsReturnTaskView, jsReturnOrderView, jsOutboundRecord,
            bOutboundPresent, jsManifest, bUseV2, bUseOrderReportOp);
        if (!validated.m_bOk) return fnFail(validated);
        if (bOutboundPresent) {
            const Json jsOutboundTaskRef =
                ctObjectField(jsOutboundRecord, "collection_task_ref");
            const Json jsOutboundOrderRef =
                ctObjectField(jsOutboundRecord, "execution_order_ref");
            if (ctStringField(jsOutboundTaskRef, "collection_task_id") != strTaskId ||
                ctStringField(jsOutboundOrderRef, "execution_order_id") !=
                    ctStringField(*pOrder, "execution_order_id") ||
                !ctExactFixedRef(ctOrderRef(*pOrder), jsOutboundOrderRef) ||
                !ctExactFixedRef(jsOutboundTaskRef, jsBoundTaskRef)) {
                return ctError(409, "reference_mismatch",
                               "回流引用的固定任务/执行单与目标不符");
            }
        }
        const auto fnReadArtifact = [this, &strProjectId](const Json &jsRef,
                                                          std::string &strBytes) {
            return readActiveLearningArtifact(strProjectId, jsRef, strBytes);
        };
        CtOutcome closure = ctVerifyReturnPackage(
            *m_meta, strProjectId, jsArtifact, jsManifest, strManifestSha,
            fnReadArtifact);
        if (!closure.m_bOk) return fnFail(closure);
        // 逐文件固定校验：首版只接受 JSON 描述文件，实际读取并核对大小与 SHA；
        // 原始轨迹等二进制仍由 Episode 固定引用与既有证据校验器负责。
        for (const Json &jsFile : jsManifest.value("files", Json::array())) {
            const Json jsFileArtifact = {
                {"package_id", ctStringField(jsArtifact, "package_id")},
                {"version", jsArtifact.value("version", Json())},
                {"manifest_digest", ctStringField(jsArtifact, "manifest_digest")},
                {"path", ctStringField(jsFile, "path")},
                {"sha256", ctStringField(jsFile, "sha256")}};
            std::string strFileBytes;
            EngineResult resFile =
                readActiveLearningArtifact(strProjectId, jsFileArtifact, strFileBytes);
            if (resFile.m_nStatus != 200) {
                const Json jsError = resFile.m_jsBody.value("error", Json::object());
                return ctError(resFile.m_nStatus,
                               jsError.value("code", std::string("evidence_unavailable")),
                               jsError.value("message", std::string("回流文件不可读取")));
            }
            if (resFile.m_jsBody.value("size_bytes", uint64_t{0}) !=
                    ctUnsignedField(jsFile, "size_bytes") ||
                resFile.m_jsBody.value("sha256", std::string()) !=
                    ctStringField(jsFile, "sha256")) {
                return ctError(422, "checksum_mismatch",
                               "回流文件大小或摘要与声明不一致",
                               {{"path", ctStringField(jsFile, "path")}});
            }
        }
        if (bReturnPendingMode) {
            // pending_reference 只暂存紧凑五字段 pin 与清单摘要；逐 Episode 证据与
            // reported_done 事实在出站交接到达后的显式重试中才核验。
            jsCommandInput["collection_task_id"] = strTaskId;
            jsCommandInput["artifact"] = jsArtifact;
            jsCommandInput["transfer_id"] = strTransferId;
            jsCommandInput["manifest_sha256"] = strManifestSha;
            jsCommandInput["manifest"] = jsManifest;
            jsCommandInput["items"] = Json::array();
            jsCommandInput["execution_events"] = Json::array();
            jsCommandInput["pending_mode"] = true;
        } else {
        Json jsItems = Json::array();
        for (const Json &jsEpisode : jsManifest.value("episodes", Json::array())) {
            const std::string strEpisodeId = ctStringField(jsEpisode, "episode_id");
            const Json jsEpisodeArtifact = {
                {"package_id", ctStringField(jsArtifact, "package_id")},
                {"version", jsArtifact.value("version", Json())},
                {"manifest_digest", ctStringField(jsArtifact, "manifest_digest")},
                {"path", ctStringField(jsEpisode, "path")},
                {"sha256", ctStringField(jsEpisode, "sha256")}};
            EngineResult prepared;
            try {
                prepared = prepareActiveLearningEvidence(
                    strProjectId, "collection_episode", jsEpisodeArtifact);
            } catch (const std::exception &) {
                prepared = EngineResult{503, Json::object()};
            }
            if (prepared.m_nStatus != 200) {
                const Json jsError = prepared.m_jsBody.value("error", Json::object());
                const std::string strCode =
                    jsError.value("code", std::string("evidence_unavailable"));
                if (ctRetryableFailure(prepared.m_nStatus, strCode)) {
                    return ctError(prepared.m_nStatus == 503 ? 503 : 409, strCode,
                                   "Episode 证据暂时不可复核，请用同一请求重试");
                }
                jsItems.push_back(
                    {{"episode_id", strEpisodeId}, {"ok", false},
                     {"artifact", jsEpisodeArtifact},
                     {"code", strCode},
                     {"message",
                      jsError.value("message", std::string("Episode 证据不可读"))}});
                continue;
            }
            CtObservationResult observation = ctNormalizeObservation(
                jsReturnTaskView, jsReturnOrderView, jsEpisodeArtifact,
                prepared.m_jsBody, precheck.m_strCreatedAt);
            if (!observation.m_bOk) {
                if (ctRetryableFailure(409, observation.m_strCode)) {
                    return ctError(409, observation.m_strCode,
                                   "Episode 证据暂时不可复核，请用同一请求重试");
                }
                jsItems.push_back(
                    {{"episode_id", strEpisodeId}, {"ok", false},
                     {"artifact", jsEpisodeArtifact},
                     {"code", observation.m_strCode},
                     {"message", observation.m_strMessage}});
                continue;
            }
            if (ctStringField(observation.m_jsObservation, "episode_id") != strEpisodeId ||
                observation.m_jsObservation.value("artifact", Json::object())
                        .value("sha256", std::string()) !=
                    ctStringField(jsEpisode, "sha256") ||
                observation.m_jsObservation.value("artifact", Json::object())
                        .value("path", std::string()) !=
                    ctStringField(jsEpisode, "path")) {
                jsItems.push_back(
                    {{"episode_id", strEpisodeId}, {"ok", false},
                     {"artifact", jsEpisodeArtifact},
                     {"code", "invalid_evidence"},
                     {"message", "Episode 文件身份与清单声明不一致"}});
                continue;
            }
            const Json jsGuards =
                observation.m_jsObservation.value("guards", Json::object());
            if (!ctGuardsComplete(jsGuards) || !fnGuard(strProjectId, jsGuards)) {
                return ctError(409, "evidence_changed",
                               "Episode 证据守卫已变化，请用同一请求重试");
            }
            jsItems.push_back({{"episode_id", strEpisodeId}, {"ok", true},
                               {"artifact", jsEpisodeArtifact},
                               {"observation", observation.m_jsObservation}});
        }
        jsCommandInput["collection_task_id"] = strTaskId;
        jsCommandInput["artifact"] = jsArtifact;
        jsCommandInput["transfer_id"] = strTransferId;
        jsCommandInput["manifest_sha256"] = strManifestSha;
        jsCommandInput["manifest"] = jsManifest;
        jsCommandInput["items"] = jsItems;
        jsCommandInput["execution_events"] =
            jsManifest.value("execution_events", Json::array());
        }
    }

    // 已标记完成生命周期的任务：所有常规写入改走 cv23，旧 cv17/18/22 命令在 apply
    // 侧被拒绝，避免延迟到达的旧语义绕过 pending/取消闸门。
    if (!bUseCompletionOp && !bUseSettlementOp && strCanonical != "create" &&
        strCanonical != "plan-feedback" &&
        strCanonical != "record-attribution-difference" &&
        strCanonical != "record-attribution-correction") {
        const auto optMarkedState = fnLoadState();
        if (optMarkedState.has_value() &&
            ctTaskCompletionMarked(*optMarkedState)) {
            if (!collectionTaskCompletionV1Enabled()) {
                return ctError(503, "cluster_version_too_old",
                               "任务已进入完成生命周期，但集群尚未全部支持 cv23");
            }
            bUseCompletionOp = true;
        }
    }
    const uint64_t u64CmdCv = bUseStrictRecollectionCv49
        ? cmd::kRecollectionStrictCloseCommandVersion
        : (bUseSettlementOp
               ? cmd::kRecollectionSettlementCommandVersion
               : (bUseCompletionOp
                      ? cmd::kCollectionTaskCompletionCommandVersion
                      : (bUseOrderReportOp
                             ? cmd::kCollectionTaskOrderReportCommandVersion
                             : (bUseAttributionV2Op
                                    ? cmd::kCollectionTaskAttributionV2CommandVersion
                                    : (bUseAttributionOp
                                           ? cmd::kCollectionTaskAttributionCommandVersion
                                           : (bUsePlanOp
                                                  ? cmd::kCollectionTaskPlanCommandVersion
                                                  : (bUseV2
                                                         ? cmd::kCollectionTaskV2CommandVersion
                                                         : cmd::kCollectionTaskCommandVersion)))))));
    Json jsCmd = {
        {"op", bUseSettlementOp
                   ? cmd::kCollectionTaskRecollectionSettlementV1
                   : (bUseCompletionOp
                   ? cmd::kCollectionTaskCompletionV1
                   : (bUseOrderReportOp
                   ? cmd::kCollectionTaskOrderReportV1
                   : (bUseAttributionV2Op
                          ? cmd::kCollectionTaskAttributionV2
                          : (bUseAttributionOp
                                 ? cmd::kCollectionTaskAttributionV1
                                 : (bUsePlanOp
                                        ? cmd::kCollectionTaskPlanV1
                                        : (bUseV2 ? cmd::kCollectionTaskV2
                                                  : cmd::kCollectionTaskV1))))))},
        {"cv", u64CmdCv},
                  {"operation", strCanonical},
                  {"project_id", strProjectId},
                  {"actor_id", strUserId},
                  {"session_digest", strSessionDigest},
                  {"permission", "data.manage"},
                  {"now_ms", i64Now},
                  {"created_at", precheck.m_strCreatedAt},
                  {"idempotency_tenant", strProjectId},
                  {"idempotency_key", strScopedKey},
                  {"idempotency_fingerprint", strFingerprint},
                  {"idempotency_status", nSuccessStatus},
                  {"idempotency_created_at_ms", i64Now},
                  {"input", jsCommandInput}};
    std::optional<std::string> optResult;
    try {
        optResult = commit(dumpJson(jsCmd));
    } catch (const std::exception &) {
        return ctError(503, "database_unavailable",
                       "操作尚未确认，请使用相同请求编号重试");
    }
    if (!optResult.has_value()) {
        return ctError(503, "database_unavailable",
                       "操作尚未确认，请使用相同请求编号重试");
    }
    try {
        const Json jsApplied = parseJsonStrict(*optResult, "collection task result");
        if (!ctBoolField(jsApplied, "ok")) {
            const std::string strCode = ctStringField(jsApplied, "code").empty()
                ? std::string("invalid_state")
                : ctStringField(jsApplied, "code");
            return ctError(ctHttpStatus(strCode), strCode,
                           ctStringField(jsApplied, "message").empty()
                               ? std::string("操作失败")
                               : ctStringField(jsApplied, "message"),
                           jsApplied.value("response", Json::object()));
        }
        EngineResult result{nSuccessStatus, jsApplied.value("response", Json::object())};
        result.m_vHeaders.emplace_back("Cache-Control", "private, no-store");
        return result;
    } catch (const std::exception &) {
        return ctError(503, "database_unavailable", "操作结果不可确认，请重试");
    }
}

// ---- apply ----

std::string DistributedEngine::applyCollectionTaskCommand(const Json &jsCmd) {
    if (m_meta == nullptr) return applyStorageFailureResult("状态机不可用");
    if (stringOrEmpty(jsCmd, "op") != cmd::kCollectionTaskV1) {
        return applyResult(false, "invalid_request", "命令类型不匹配", Json::object());
    }
    const std::string strProject = stringOrEmpty(jsCmd, "project_id");
    const std::string strActor = stringOrEmpty(jsCmd, "actor_id");
    const std::string strSession = stringOrEmpty(jsCmd, "session_digest");
    const std::string strOperation = ctCanonicalOperation(stringOrEmpty(jsCmd, "operation"));
    const int64_t i64Now = ctIntField(jsCmd, "now_ms");
    if (strProject.empty() || strActor.empty() ||
        !ctWriteOperations().contains(strOperation)) {
        return applyResult(false, "invalid_request", "命令缺少项目/操作者/操作",
                           Json::object());
    }
    if (strOperation == "pending-acceptance" || strOperation == "resume" ||
        strOperation == "cancel") {
        return applyResult(false, "invalid_request",
                           "完成生命周期操作只允许 collection_task_completion_v1",
                           Json::object());
    }
    if (!workflowActorAllowed(strProject, strActor, strSession, "data.manage", i64Now)) {
        return applyResult(false, "forbidden", "权限或登录状态已改变", Json::object());
    }
    if (idempotencyConflict(*m_meta, jsCmd)) {
        return applyResult(false, "idempotency_conflict", "同一编号的请求内容不同",
                           Json::object());
    }
    if (const auto optReplay = idempotentReplay(*m_meta, jsCmd); optReplay.has_value()) {
        return applyResult(true, "ok", "", *optReplay);
    }
    const Json jsInput = jsCmd.value("input", Json::object());
    if (!jsInput.is_object()) {
        return applyResult(false, "invalid_request", "input 必须是对象", Json::object());
    }
    if (strOperation == "plan-feedback") {
        return applyResult(false, "invalid_request",
                           "plan-feedback 只允许 collection_task_plan_v1", Json::object());
    }
    // per-task v2 迁移闸门：旧 cv17 非幂等变更不得再改写已进入修订模型的任务。
    // 幂等重放已在上面返回；这里只拦截真正的新变更。
    if (strOperation != "create") {
        const auto optState = ctReadState(*m_meta, strProject,
                                          stringOrEmpty(jsInput, "collection_task_id"));
        if (optState.has_value() && ctTaskCompletionMarked(*optState)) {
            return applyResult(
                false, "completion_lifecycle_required",
                "任务已进入完成生命周期，写入必须使用 collection_task_completion_v1",
                Json::object());
        }
        if (optState.has_value() && ctTaskMigrated(*optState)) {
            return applyResult(false, "task_migrated",
                               "任务已进入修订模型，请使用 collection_task_v2",
                               Json::object());
        }
    }
    const std::string strCreatedAt = stringOrEmpty(jsCmd, "created_at");
    const std::string strScopedKey = stringOrEmpty(jsCmd, "idempotency_key");
    if (strCreatedAt.empty() || strCreatedAt.size() > 64 || strScopedKey.empty()) {
        return applyResult(false, "invalid_request", "命令缺少时间或幂等标识",
                           Json::object());
    }
    CtContext ctx{*m_meta,
                  strProject,
                  strActor,
                  strOperation,
                  strScopedKey,
                  strCreatedAt,
                  i64Now,
                  [this](const std::string &strGuardProject, const Json &jsGuards) {
                      return activeLearningEvidenceGuardsCurrent(strGuardProject, jsGuards);
                  }};
    ctx.m_bStrictRecollectionClose =
        commandVersionOf(jsCmd) >= cmd::kRecollectionStrictCloseCommandVersion;
    std::vector<MetaState::RawWrite> vWrites;
    CtOutcome outcome;
    if (strOperation == "create") {
        outcome = ctHandleCreate(ctx, jsInput, vWrites);
    } else if (strOperation == "confirm") {
        outcome = ctHandleConfirm(ctx, jsInput, vWrites);
    } else if (strOperation == "assign") {
        outcome = ctHandleAssign(ctx, jsInput, vWrites);
    } else if (strOperation == "register") {
        outcome = ctHandleRegister(ctx, jsInput, vWrites);
    } else if (strOperation == "refresh") {
        outcome = ctHandleRefresh(ctx, jsInput, vWrites);
    } else if (strOperation == "dispose") {
        outcome = ctHandleDispose(ctx, jsInput, vWrites);
    } else if (strOperation == "close") {
        outcome = ctHandleClose(ctx, jsInput, vWrites);
    } else if (strOperation == "reopen") {
        outcome = ctHandleReopen(ctx, jsInput, vWrites);
    } else if (strOperation == "issue") {
        outcome = ctHandleIssue(ctx, jsInput, vWrites);
    } else if (strOperation == "return-import") {
        outcome = ctHandleReturnImport(ctx, jsInput, vWrites);
    } else {
        return applyResult(false, "invalid_request", "未知采集任务操作", Json::object());
    }
    if (!outcome.m_bOk) {
        return applyResult(false, outcome.m_strCode, outcome.m_strMessage,
                           outcome.m_jsDetails);
    }
    appendIdempotencyWrite(vWrites, jsCmd, dumpJson(outcome.m_jsResponse));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("采集任务状态保存失败");
    }
    return applyResult(true, "ok", "", outcome.m_jsResponse);
}

std::string DistributedEngine::applyCollectionTaskV2Command(const Json &jsCmd) {
    if (m_meta == nullptr) return applyStorageFailureResult("状态机不可用");
    const std::string strCommandOp = stringOrEmpty(jsCmd, "op");
    const bool bCompletion = strCommandOp == cmd::kCollectionTaskCompletionV1;
    const bool bSettlement =
        strCommandOp == cmd::kCollectionTaskRecollectionSettlementV1;
    if (strCommandOp != cmd::kCollectionTaskV2 && !bCompletion && !bSettlement) {
        return applyResult(false, "invalid_request", "命令类型不匹配", Json::object());
    }
    const std::string strProject = stringOrEmpty(jsCmd, "project_id");
    const std::string strActor = stringOrEmpty(jsCmd, "actor_id");
    const std::string strSession = stringOrEmpty(jsCmd, "session_digest");
    const std::string strOperation = ctCanonicalOperation(stringOrEmpty(jsCmd, "operation"));
    const int64_t i64Now = ctIntField(jsCmd, "now_ms");
    if (strProject.empty() || strActor.empty() ||
        !ctWriteOperations().contains(strOperation)) {
        return applyResult(false, "invalid_request", "命令缺少项目/操作者/操作",
                           Json::object());
    }
    if (bSettlement && strOperation != "close" && strOperation != "cancel") {
        return applyResult(false, "invalid_request",
                           "复采结算命令只允许 close/cancel", Json::object());
    }
    if (strOperation == "create") {
        return applyResult(false, "invalid_request",
                           "创建仍使用 collection_task_v1", Json::object());
    }
    if (!bCompletion && !bSettlement &&
        (strOperation == "pending-acceptance" || strOperation == "resume" ||
         strOperation == "cancel")) {
        return applyResult(false, "invalid_request",
                           "完成生命周期操作只允许 collection_task_completion_v1",
                           Json::object());
    }
    if (strOperation == "plan-feedback") {
        return applyResult(false, "invalid_request",
                           "plan-feedback 只允许 collection_task_plan_v1", Json::object());
    }
    if (!workflowActorAllowed(strProject, strActor, strSession, "data.manage", i64Now)) {
        return applyResult(false, "forbidden", "权限或登录状态已改变", Json::object());
    }
    if (idempotencyConflict(*m_meta, jsCmd)) {
        return applyResult(false, "idempotency_conflict", "同一编号的请求内容不同",
                           Json::object());
    }
    if (const auto optReplay = idempotentReplay(*m_meta, jsCmd); optReplay.has_value()) {
        return applyResult(true, "ok", "", *optReplay);
    }
    const Json jsInput = jsCmd.value("input", Json::object());
    if (!jsInput.is_object()) {
        return applyResult(false, "invalid_request", "input 必须是对象", Json::object());
    }
    if (!bCompletion && !bSettlement) {
        const auto optLegacyState = ctReadState(
            *m_meta, strProject,
            stringOrEmpty(jsInput, "collection_task_id"));
        if (optLegacyState.has_value() &&
            ctTaskCompletionMarked(*optLegacyState)) {
            return applyResult(
                false, "completion_lifecycle_required",
                "任务已进入完成生命周期，写入必须使用 collection_task_completion_v1",
                Json::object());
        }
    }
    const std::string strCreatedAt = stringOrEmpty(jsCmd, "created_at");
    const std::string strScopedKey = stringOrEmpty(jsCmd, "idempotency_key");
    if (strCreatedAt.empty() || strCreatedAt.size() > 64 || strScopedKey.empty()) {
        return applyResult(false, "invalid_request", "命令缺少时间或幂等标识",
                           Json::object());
    }
    CtContext ctx{*m_meta,
                  strProject,
                  strActor,
                  strOperation,
                  strScopedKey,
                  strCreatedAt,
                  i64Now,
                  [this](const std::string &strGuardProject, const Json &jsGuards) {
                      return activeLearningEvidenceGuardsCurrent(strGuardProject, jsGuards);
                  }};
    ctx.m_bCompletionV1 = bCompletion;
    // cv23 以前驱 cv22 为门控；回流清单的 reported_done 汇总可在完成生命周期命令中
    // 正常校验，旧 cv18 仍保持不支持。
    ctx.m_bOrderReportV1 = bCompletion;
    ctx.m_bRecollectionSettlement = bSettlement;
    ctx.m_bStrictRecollectionClose =
        commandVersionOf(jsCmd) >= cmd::kRecollectionStrictCloseCommandVersion;
    const auto optState = ctReadState(*m_meta, strProject,
                                      stringOrEmpty(jsInput, "collection_task_id"));
    const bool bMigrated = optState.has_value() && ctTaskMigrated(*optState);
    const bool bOrderLifecycleModel =
        optState.has_value() && ctUnsignedField(*optState, "order_lifecycle_model") >= 2;
    ctx.m_bV2Command = true;
    ctx.m_bV2 = bMigrated || ctRevisionOperation(strOperation);
    if (!ctRevisionOperation(strOperation) && !ctOrderLifecycleOperation(strOperation)) {
        if (!optState.has_value()) {
            return applyResult(false, "not_found", "采集任务不存在", Json::object());
        }
        if (!bCompletion && !bSettlement && !bMigrated &&
            !(strOperation == "return-import" && bOrderLifecycleModel)) {
            return applyResult(false, "task_not_migrated",
                               "任务尚未进入修订模型", Json::object());
        }
        ctx.m_bV2 = bMigrated;
        ctx.m_u64ActiveRevision = ctActiveRevision(*optState);
        if (bMigrated) {
            const Json jsBody = ctRevisionBodyForView(*m_meta, *optState,
                                                      ctx.m_u64ActiveRevision);
            if (jsBody.empty()) {
                return applyResult(false, "invalid_state", "当前修订正文缺失",
                                   Json::object());
            }
            ctx.m_jsActiveRevisionBody = jsBody;
        }
    } else if (optState.has_value()) {
        ctx.m_u64ActiveRevision = ctActiveRevision(*optState);
        if (ctTaskMigrated(*optState)) {
            ctx.m_jsActiveRevisionBody = ctRevisionBodyForView(
                *m_meta, *optState, ctx.m_u64ActiveRevision);
        }
    }
    // 旧 cv18 命令若忽略 attribution_overlay_rechecks，会让生效覆盖行绕过固定字节
    // 复核直接结项/刷新。只要任务存在当前生效 resolved overlay，就必须 fail-stop，
    // 由 cv21 `collection_task_attribution_v2` 携带复核记录重新提交。
    if (!bCompletion && !bSettlement &&
        (strOperation == "refresh" || strOperation == "close") &&
        optState.has_value() && ctTaskMigrated(*optState) &&
        ctHasActiveResolvedOverlay(
            *m_meta, strProject, stringOrEmpty(jsInput, "collection_task_id"),
            ctTaskRef(*optState))) {
        return applyResult(
            false, "attribution_recheck_required",
            "含生效归属覆盖行的 refresh/close 必须使用 cv21 复核命令",
            {{"operation", strOperation}});
    }
    std::vector<MetaState::RawWrite> vWrites;
    CtOutcome outcome;
    if (strOperation == "confirm") {
        outcome = ctHandleConfirm(ctx, jsInput, vWrites);
    } else if (strOperation == "assign") {
        outcome = ctHandleAssign(ctx, jsInput, vWrites);
    } else if (strOperation == "register") {
        outcome = ctHandleRegister(ctx, jsInput, vWrites);
    } else if (strOperation == "refresh") {
        outcome = ctHandleRefresh(ctx, jsInput, vWrites);
    } else if (strOperation == "dispose") {
        outcome = ctHandleDispose(ctx, jsInput, vWrites);
    } else if (strOperation == "close") {
        outcome = ctHandleClose(ctx, jsInput, vWrites);
    } else if (strOperation == "reopen") {
        outcome = ctHandleReopen(ctx, jsInput, vWrites);
    } else if (strOperation == "issue") {
        outcome = ctHandleIssue(ctx, jsInput, vWrites);
    } else if (strOperation == "return-import") {
        outcome = ctHandleReturnImport(ctx, jsInput, vWrites);
    } else if (strOperation == "revise") {
        outcome = ctHandleRevise(ctx, jsInput, vWrites);
    } else if (strOperation == "activate") {
        outcome = ctHandleActivate(ctx, jsInput, vWrites);
    } else if (strOperation == "discard-revision") {
        outcome = ctHandleDiscardRevision(ctx, jsInput, vWrites);
    } else if (strOperation == "order-revise") {
        outcome = ctHandleOrderRevise(ctx, jsInput, vWrites);
    } else if (strOperation == "cancel-request") {
        outcome = ctHandleCancelRequest(ctx, jsInput, vWrites);
    } else if (strOperation == "cancel-confirm") {
        outcome = ctHandleCancelConfirm(ctx, jsInput, vWrites);
    } else if (strOperation == "pending-acceptance") {
        outcome = ctHandlePendingAcceptance(ctx, jsInput, vWrites);
    } else if (strOperation == "resume") {
        outcome = ctHandleResume(ctx, jsInput, vWrites);
    } else if (strOperation == "cancel") {
        outcome = bSettlement ? ctHandleRecollectionCancel(ctx, jsInput, vWrites)
                              : ctHandleCancel(ctx, jsInput, vWrites);
    } else {
        return applyResult(false, "invalid_request", "未知采集任务操作", Json::object());
    }
    if (!outcome.m_bOk) {
        return applyResult(false, outcome.m_strCode, outcome.m_strMessage,
                           outcome.m_jsDetails);
    }
    appendIdempotencyWrite(vWrites, jsCmd, dumpJson(outcome.m_jsResponse));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("采集任务状态保存失败");
    }
    return applyResult(true, "ok", "", outcome.m_jsResponse);
}

std::string DistributedEngine::applyCollectionTaskCompletionV1Command(
    const Json &jsCmd) {
    if (m_meta == nullptr) return applyStorageFailureResult("状态机不可用");
    if (stringOrEmpty(jsCmd, "op") != cmd::kCollectionTaskCompletionV1) {
        return applyResult(false, "invalid_request", "命令类型不匹配", Json::object());
    }
    // 与 cv18 共用写路径：权限/CAS/幂等/守卫/写入批次只有一份实现；完成生命周期
    // 的新子操作在共享 dispatch 中追加，未标记任务的 cv18 语义不受影响。
    return applyCollectionTaskV2Command(jsCmd);
}

std::string DistributedEngine::applyCollectionTaskPlanCommand(const Json &jsCmd) {
    if (m_meta == nullptr) return applyStorageFailureResult("状态机不可用");
    if (stringOrEmpty(jsCmd, "op") != cmd::kCollectionTaskPlanV1) {
        return applyResult(false, "invalid_request", "命令类型不匹配", Json::object());
    }
    const std::string strProject = stringOrEmpty(jsCmd, "project_id");
    const std::string strActor = stringOrEmpty(jsCmd, "actor_id");
    const std::string strSession = stringOrEmpty(jsCmd, "session_digest");
    const std::string strOperation = ctCanonicalOperation(stringOrEmpty(jsCmd, "operation"));
    const int64_t i64Now = ctIntField(jsCmd, "now_ms");
    if (strProject.empty() || strActor.empty() ||
        (strOperation != "create" && strOperation != "plan-feedback")) {
        return applyResult(false, "invalid_request", "命令缺少项目/操作者/操作",
                           Json::object());
    }
    if (!workflowActorAllowed(strProject, strActor, strSession, "data.manage", i64Now)) {
        return applyResult(false, "forbidden", "权限或登录状态已改变", Json::object());
    }
    if (idempotencyConflict(*m_meta, jsCmd)) {
        return applyResult(false, "idempotency_conflict", "同一编号的请求内容不同",
                           Json::object());
    }
    if (const auto optReplay = idempotentReplay(*m_meta, jsCmd); optReplay.has_value()) {
        return applyResult(true, "ok", "", *optReplay);
    }
    const Json jsInput = jsCmd.value("input", Json::object());
    if (!jsInput.is_object()) {
        return applyResult(false, "invalid_request", "input 必须是对象", Json::object());
    }
    const std::string strCreatedAt = stringOrEmpty(jsCmd, "created_at");
    const std::string strScopedKey = stringOrEmpty(jsCmd, "idempotency_key");
    if (strCreatedAt.empty() || strCreatedAt.size() > 64 || strScopedKey.empty()) {
        return applyResult(false, "invalid_request", "命令缺少时间或幂等标识",
                           Json::object());
    }
    CtContext ctx{*m_meta,
                  strProject,
                  strActor,
                  strOperation,
                  strScopedKey,
                  strCreatedAt,
                  i64Now,
                  [this](const std::string &strGuardProject, const Json &jsGuards) {
                      return activeLearningEvidenceGuardsCurrent(strGuardProject, jsGuards);
                  }};
    ctx.m_bPlanCommand = true;
    ctx.m_bStrictRecollectionClose =
        commandVersionOf(jsCmd) >= cmd::kRecollectionStrictCloseCommandVersion;
    if (strOperation == "plan-feedback") {
        const auto optState = ctReadState(*m_meta, strProject,
                                          stringOrEmpty(jsInput, "collection_task_id"));
        if (!optState.has_value()) {
            return applyResult(false, "not_found", "采集任务不存在", Json::object());
        }
        ctx.m_bV2 = ctTaskMigrated(*optState);
    }
    std::vector<MetaState::RawWrite> vWrites;
    CtOutcome outcome;
    if (strOperation == "create") {
        outcome = ctHandleCreate(ctx, jsInput, vWrites);
    } else if (strOperation == "plan-feedback") {
        outcome = ctHandlePlanFeedback(ctx, jsInput, vWrites);
    } else {
        return applyResult(false, "invalid_request", "未知采集任务操作", Json::object());
    }
    if (!outcome.m_bOk) {
        return applyResult(false, outcome.m_strCode, outcome.m_strMessage,
                           outcome.m_jsDetails);
    }
    appendIdempotencyWrite(vWrites, jsCmd, dumpJson(outcome.m_jsResponse));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("采集任务状态保存失败");
    }
    return applyResult(true, "ok", "", outcome.m_jsResponse);
}

std::string DistributedEngine::applyCollectionTaskAttributionCommand(const Json &jsCmd) {
    if (m_meta == nullptr) return applyStorageFailureResult("状态机不可用");
    if (stringOrEmpty(jsCmd, "op") != cmd::kCollectionTaskAttributionV1) {
        return applyResult(false, "invalid_request", "命令类型不匹配", Json::object());
    }
    const std::string strProject = stringOrEmpty(jsCmd, "project_id");
    const std::string strActor = stringOrEmpty(jsCmd, "actor_id");
    const std::string strSession = stringOrEmpty(jsCmd, "session_digest");
    const std::string strOperation = ctCanonicalOperation(stringOrEmpty(jsCmd, "operation"));
    const int64_t i64Now = ctIntField(jsCmd, "now_ms");
    if (strProject.empty() || strActor.empty() ||
        strOperation != "record-attribution-difference") {
        return applyResult(false, "invalid_request", "命令缺少项目/操作者/操作",
                           Json::object());
    }
    if (!workflowActorAllowed(strProject, strActor, strSession, "data.manage", i64Now)) {
        return applyResult(false, "forbidden", "权限或登录状态已改变", Json::object());
    }
    if (idempotencyConflict(*m_meta, jsCmd)) {
        return applyResult(false, "idempotency_conflict", "同一编号的请求内容不同",
                           Json::object());
    }
    if (const auto optReplay = idempotentReplay(*m_meta, jsCmd); optReplay.has_value()) {
        return applyResult(true, "ok", "", *optReplay);
    }
    const Json jsInput = jsCmd.value("input", Json::object());
    if (!jsInput.is_object()) {
        return applyResult(false, "invalid_request", "input 必须是对象", Json::object());
    }
    const std::string strCreatedAt = stringOrEmpty(jsCmd, "created_at");
    const std::string strScopedKey = stringOrEmpty(jsCmd, "idempotency_key");
    if (strCreatedAt.empty() || strCreatedAt.size() > 64 || strScopedKey.empty()) {
        return applyResult(false, "invalid_request", "命令缺少时间或幂等标识",
                           Json::object());
    }
    CtContext ctx{*m_meta,
                  strProject,
                  strActor,
                  strOperation,
                  strScopedKey,
                  strCreatedAt,
                  i64Now,
                  [this](const std::string &strGuardProject, const Json &jsGuards) {
                      return activeLearningEvidenceGuardsCurrent(strGuardProject, jsGuards);
                  }};
    std::vector<MetaState::RawWrite> vWrites;
    CtOutcome outcome = ctHandleRecordAttributionDifference(ctx, jsInput, vWrites);
    if (!outcome.m_bOk) {
        return applyResult(false, outcome.m_strCode, outcome.m_strMessage,
                           outcome.m_jsDetails);
    }
    appendIdempotencyWrite(vWrites, jsCmd, dumpJson(outcome.m_jsResponse));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("采集任务状态保存失败");
    }
    return applyResult(true, "ok", "", outcome.m_jsResponse);
}

std::string DistributedEngine::applyCollectionTaskAttributionV2Command(const Json &jsCmd) {
    if (m_meta == nullptr) return applyStorageFailureResult("状态机不可用");
    if (stringOrEmpty(jsCmd, "op") != cmd::kCollectionTaskAttributionV2) {
        return applyResult(false, "invalid_request", "命令类型不匹配", Json::object());
    }
    const std::string strProject = stringOrEmpty(jsCmd, "project_id");
    const std::string strActor = stringOrEmpty(jsCmd, "actor_id");
    const std::string strSession = stringOrEmpty(jsCmd, "session_digest");
    const std::string strOperation = ctCanonicalOperation(stringOrEmpty(jsCmd, "operation"));
    const int64_t i64Now = ctIntField(jsCmd, "now_ms");
    const bool bRefresh = strOperation == "refresh";
    const bool bClose = strOperation == "close";
    const bool bCorrection = strOperation == "record-attribution-correction";
    if (strProject.empty() || strActor.empty() ||
        (!bCorrection && !bRefresh && !bClose)) {
        return applyResult(false, "invalid_request", "命令缺少项目/操作者/操作",
                           Json::object());
    }
    if (!workflowActorAllowed(strProject, strActor, strSession, "data.manage", i64Now)) {
        return applyResult(false, "forbidden", "权限或登录状态已改变", Json::object());
    }
    if (idempotencyConflict(*m_meta, jsCmd)) {
        return applyResult(false, "idempotency_conflict", "同一编号的请求内容不同",
                           Json::object());
    }
    if (const auto optReplay = idempotentReplay(*m_meta, jsCmd); optReplay.has_value()) {
        return applyResult(true, "ok", "", *optReplay);
    }
    const Json jsInput = jsCmd.value("input", Json::object());
    if (!jsInput.is_object()) {
        return applyResult(false, "invalid_request", "input 必须是对象", Json::object());
    }
    const std::string strCreatedAt = stringOrEmpty(jsCmd, "created_at");
    const std::string strScopedKey = stringOrEmpty(jsCmd, "idempotency_key");
    if (strCreatedAt.empty() || strCreatedAt.size() > 64 || strScopedKey.empty()) {
        return applyResult(false, "invalid_request", "命令缺少时间或幂等标识",
                           Json::object());
    }
    CtContext ctx{*m_meta,
                  strProject,
                  strActor,
                  strOperation,
                  strScopedKey,
                  strCreatedAt,
                  i64Now,
                  [this](const std::string &strGuardProject, const Json &jsGuards) {
                      return activeLearningEvidenceGuardsCurrent(strGuardProject, jsGuards);
                  }};
    // cv21 的 refresh/close/correction 都只作用于当前生效修订；补齐修订上下文，
    // 保证计数/目标与详情同口径。
    ctx.m_bStrictRecollectionClose =
        commandVersionOf(jsCmd) >= cmd::kRecollectionStrictCloseCommandVersion;
    const auto optState =
        ctReadState(*m_meta, strProject,
                    stringOrEmpty(jsInput, "collection_task_id"));
    if (!optState.has_value()) {
        return applyResult(false, "not_found", "采集任务不存在", Json::object());
    }
    if (!ctTaskMigrated(*optState)) {
        return applyResult(false, "task_not_migrated",
                           "任务尚未进入修订模型", Json::object());
    }
    ctx.m_bV2 = true;
    ctx.m_u64ActiveRevision = ctActiveRevision(*optState);
    ctx.m_jsActiveRevisionBody = ctRevisionBodyForView(
        *m_meta, *optState, ctx.m_u64ActiveRevision);
    if (ctx.m_jsActiveRevisionBody.empty()) {
        return applyResult(false, "invalid_state", "当前修订正文缺失", Json::object());
    }
    if ((bRefresh || bClose) &&
        ctHasActiveResolvedOverlay(*m_meta, strProject,
                                   stringOrEmpty(jsInput, "collection_task_id"),
                                   ctTaskRef(*optState)) &&
        !jsInput.contains("attribution_overlay_rechecks")) {
        return applyResult(
            false, "evidence_unavailable",
            "含生效归属覆盖行的 refresh/close 必须携带归属复核记录",
            {{"operation", strOperation}});
    }
    std::vector<MetaState::RawWrite> vWrites;
    CtOutcome outcome;
    if (bCorrection) {
        outcome = ctHandleRecordAttributionCorrection(ctx, jsInput, vWrites);
    } else if (bRefresh) {
        outcome = ctHandleRefresh(ctx, jsInput, vWrites);
    } else {
        outcome = ctHandleClose(ctx, jsInput, vWrites);
    }
    if (!outcome.m_bOk) {
        return applyResult(false, outcome.m_strCode, outcome.m_strMessage,
                           outcome.m_jsDetails);
    }
    appendIdempotencyWrite(vWrites, jsCmd, dumpJson(outcome.m_jsResponse));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("采集任务状态保存失败");
    }
    return applyResult(true, "ok", "", outcome.m_jsResponse);
}

bool DistributedEngine::collectionTaskOrderReportV1Enabled() {
    if (m_meta == nullptr || m_raft == nullptr) return false;
    if (!m_raft->isVoter()) return false;
    if (onCommandVersion() < cmd::kCollectionTaskOrderReportCommandVersion) return false;
    const RaftNode::LineageAppendContext context = m_raft->lineageAppendContext();
    if (context.m_u64ConfPendingIndex != 0) return false;
    if (!m_raft->isLeader() &&
        m_meta->maxCommandVersion() >=
            cmd::kCollectionTaskOrderReportCommandVersion) {
        return true;
    }
    return commandVersionAcceptedByPeers(
        cmd::kCollectionTaskOrderReportCommandVersion);
}

bool DistributedEngine::collectionTaskCompletionV1Enabled() {
    if (m_meta == nullptr || m_raft == nullptr) return false;
    if (!m_raft->isVoter()) return false;
    if (onCommandVersion() < cmd::kCollectionTaskCompletionCommandVersion) return false;
    const RaftNode::LineageAppendContext context = m_raft->lineageAppendContext();
    if (context.m_u64ConfPendingIndex != 0) return false;
    // 前驱 cv22 与 cv23 都必须被当前成员支持：pending 回流会提升为 cv22 的回流回执
    // 语义，缺任一前驱都不能宣称可写。Follower 没有 peer 表，保留已应用水位。
    if (!m_raft->isLeader()) {
        return m_meta->maxCommandVersion() >=
               cmd::kCollectionTaskCompletionCommandVersion;
    }
    return commandVersionAcceptedByPeers(
               cmd::kCollectionTaskOrderReportCommandVersion) &&
           commandVersionAcceptedByPeers(
               cmd::kCollectionTaskCompletionCommandVersion);
}

std::string DistributedEngine::applyCollectionTaskOrderReportV1Command(
    const Json &jsCmd) {
    if (m_meta == nullptr) return applyStorageFailureResult("状态机不可用");
    if (stringOrEmpty(jsCmd, "op") != cmd::kCollectionTaskOrderReportV1) {
        return applyResult(false, "invalid_request", "命令类型不匹配", Json::object());
    }
    const std::string strProject = stringOrEmpty(jsCmd, "project_id");
    const std::string strActor = stringOrEmpty(jsCmd, "actor_id");
    const std::string strSession = stringOrEmpty(jsCmd, "session_digest");
    const std::string strOperation = ctCanonicalOperation(stringOrEmpty(jsCmd, "operation"));
    const int64_t i64Now = ctIntField(jsCmd, "now_ms");
    if (strProject.empty() || strActor.empty() || strOperation != "return-import") {
        return applyResult(false, "invalid_request", "命令缺少项目/操作者/操作",
                           Json::object());
    }
    if (!workflowActorAllowed(strProject, strActor, strSession, "data.manage", i64Now)) {
        return applyResult(false, "forbidden", "权限或登录状态已改变", Json::object());
    }
    if (idempotencyConflict(*m_meta, jsCmd)) {
        return applyResult(false, "idempotency_conflict", "同一编号的请求内容不同",
                           Json::object());
    }
    if (const auto optReplay = idempotentReplay(*m_meta, jsCmd); optReplay.has_value()) {
        return applyResult(true, "ok", "", *optReplay);
    }
    const Json jsInput = jsCmd.value("input", Json::object());
    if (!jsInput.is_object()) {
        return applyResult(false, "invalid_request", "input 必须是对象", Json::object());
    }
    const std::string strCreatedAt = stringOrEmpty(jsCmd, "created_at");
    const std::string strScopedKey = stringOrEmpty(jsCmd, "idempotency_key");
    if (strCreatedAt.empty() || strCreatedAt.size() > 64 || strScopedKey.empty()) {
        return applyResult(false, "invalid_request", "命令缺少时间或幂等标识",
                           Json::object());
    }
    const auto optState =
        ctReadState(*m_meta, strProject,
                    stringOrEmpty(jsInput, "collection_task_id"));
    if (!optState.has_value()) {
        return applyResult(false, "not_found", "采集任务不存在", Json::object());
    }
    if (ctTaskCompletionMarked(*optState)) {
        return applyResult(
            false, "completion_lifecycle_required",
            "任务已进入完成生命周期，回流必须使用 collection_task_completion_v1",
            Json::object());
    }
    CtContext ctx{*m_meta,
                  strProject,
                  strActor,
                  strOperation,
                  strScopedKey,
                  strCreatedAt,
                  i64Now,
                  [this](const std::string &strGuardProject, const Json &jsGuards) {
                      return activeLearningEvidenceGuardsCurrent(strGuardProject, jsGuards);
                  }};
    ctx.m_bOrderReportV1 = true;
    const bool bMigrated = ctTaskMigrated(*optState);
    ctx.m_bV2Command =
        bMigrated || ctUnsignedField(*optState, "order_lifecycle_model") >= 2;
    ctx.m_bV2 = bMigrated;
    ctx.m_u64ActiveRevision = ctActiveRevision(*optState);
    if (bMigrated) {
        ctx.m_jsActiveRevisionBody = ctRevisionBodyForView(
            *m_meta, *optState, ctx.m_u64ActiveRevision);
        if (ctx.m_jsActiveRevisionBody.empty()) {
            return applyResult(false, "invalid_state", "当前修订正文缺失",
                               Json::object());
        }
    }
    std::vector<MetaState::RawWrite> vWrites;
    CtOutcome outcome = ctHandleReturnImport(ctx, jsInput, vWrites);
    if (!outcome.m_bOk) {
        return applyResult(false, outcome.m_strCode, outcome.m_strMessage,
                           outcome.m_jsDetails);
    }
    appendIdempotencyWrite(vWrites, jsCmd, dumpJson(outcome.m_jsResponse));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("采集任务状态保存失败");
    }
    return applyResult(true, "ok", "", outcome.m_jsResponse);
}

}  // namespace sp::engine
