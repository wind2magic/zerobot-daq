/**
 * @file engine_lineage_projection.cpp
 * @brief CV46 血缘投影命令族、legacy fence 与 common-writer mirror helper。
 *
 * 本文件是 disjoint 运行期接线准备：只依赖公开 `MetaState`/projection builders，
 * 不修改共享 `command`/`engine_apply`/`lineage_store`/`engine_lineage`。共享接线点见
 * `engine_lineage_projection.h` 文件头。
 */

#include "engine/engine_lineage_projection.h"

#include <cstddef>
#include <cstdint>
#include <exception>
#include <initializer_list>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/crypto.h"
#include "engine/keycodec.h"

namespace sp::engine::lineage_projection {
namespace {

constexpr char kKindProjectionRebuild[] = "PROJECTION_REBUILD";
constexpr char kKindProjectionRetire[] = "PROJECTION_RETIRE";
constexpr char kStateRunning[] = "RUNNING";
constexpr char kStateComplete[] = "COMPLETE";

bool isLowerHex32(std::string_view vText) {
    if (vText.size() != 32) {
        return false;
    }
    for (char chValue : vText) {
        const bool bDigit = chValue >= '0' && chValue <= '9';
        const bool bLower = chValue >= 'a' && chValue <= 'f';
        if (!bDigit && !bLower) {
            return false;
        }
    }
    return true;
}

bool isNonEmptyId(const std::string &strValue) { return !strValue.empty(); }

bool readString(const Json &jsObject, const char *szKey, std::string &strOut) {
    const auto iter = jsObject.find(szKey);
    if (iter == jsObject.end() || !iter->is_string()) {
        return false;
    }
    strOut = iter->get<std::string>();
    return true;
}

bool readU64(const Json &jsObject, const char *szKey, std::uint64_t &u64Out) {
    const auto iter = jsObject.find(szKey);
    if (iter == jsObject.end()) {
        return false;
    }
    if (iter->is_number_unsigned()) {
        u64Out = iter->get<std::uint64_t>();
        return true;
    }
    if (iter->is_number_integer()) {
        const std::int64_t i64Value = iter->get<std::int64_t>();
        if (i64Value < 0) {
            return false;
        }
        u64Out = static_cast<std::uint64_t>(i64Value);
        return true;
    }
    return false;
}

bool readNullableU64(const Json &jsObject, const char *szKey, std::uint64_t &u64Out) {
    const auto iter = jsObject.find(szKey);
    if (iter == jsObject.end()) {
        return false;
    }
    if (iter->is_null()) {
        u64Out = 0;
        return true;
    }
    return readU64(jsObject, szKey, u64Out);
}

bool readBool(const Json &jsObject, const char *szKey, bool &bOut) {
    const auto iter = jsObject.find(szKey);
    if (iter == jsObject.end() || !iter->is_boolean()) {
        return false;
    }
    bOut = iter->get<bool>();
    return true;
}

std::string taskKey(const std::string &strProjectId, const std::string &strTaskId) {
    if (!isNonEmptyId(strProjectId) || !isLowerHex32(strTaskId)) {
        return std::string();
    }
    // 内部投影任务使用独立命名空间，避免污染严格校验的公开 maintenance_task 形状
    // （公开枚举只允许 BACKFILL/REBUILD，且 additionalProperties=false）。
    return "lineage/projection_task/" + encodeSegment(strProjectId) + "/" + strTaskId;
}

std::string publicTaskKey(const std::string &strProjectId, const std::string &strTaskId) {
    if (!isNonEmptyId(strProjectId) || !isLowerHex32(strTaskId)) {
        return std::string();
    }
    return std::string(kLineageProjectionMaintenancePrefix) +
           encodeSegment(strProjectId) + "/" + strTaskId;
}

std::string legacyGenerationKey(const std::string &strProjectId) {
    if (!isNonEmptyId(strProjectId)) {
        return std::string();
    }
    return "lineage/generation/" + encodeSegment(strProjectId);
}

std::string retireKey(const std::string &strProjectId) {
    if (!isNonEmptyId(strProjectId)) {
        return std::string();
    }
    return std::string(kLineageProjectionRetireNamespace) + encodeSegment(strProjectId);
}

std::string canonicalEntityPrefix(const std::string &strProjectId) {
    return "lineage/entity/" + encodeSegment(strProjectId) + "/";
}

std::string canonicalEdgePrefix(const std::string &strProjectId) {
    return "lineage/edge/" + encodeSegment(strProjectId) + "/";
}

std::string taskCursorFamily(ProjectionRowFamily eFamily) {
    return eFamily == ProjectionRowFamily::kEntity ? "entity" : "edge";
}

std::string encodeRetireTaskId(const std::string &strProjectId,
                               std::uint64_t u64RetiredGeneration) {
    return sha256Hex(canonicalJson({{"project_id", strProjectId},
                                    {"kind", kKindProjectionRetire},
                                    {"retired_generation", u64RetiredGeneration}}))
        .substr(0, 32);
}

struct LegacyGenerationState {
    std::uint64_t m_u64Active = 1;
    std::uint64_t m_u64Building = 0;
};

bool readLegacyGeneration(const MetaStateReadSnapshot &snapshot,
                         const std::string &strProjectId,
                         LegacyGenerationState &state, std::string &strMessage) {
    const std::string strKey = legacyGenerationKey(strProjectId);
    if (strKey.empty()) {
        strMessage = "legacy generation 键非法";
        return false;
    }
    std::string strValue;
    const MetaStateReadSnapshot::LookupStatus lookup =
        snapshot.get(MetaState::cfMeta(), strKey, strValue);
    if (lookup == MetaStateReadSnapshot::LookupStatus::kAbsent) {
        state = LegacyGenerationState{};
        return true;
    }
    if (lookup == MetaStateReadSnapshot::LookupStatus::kError) {
        strMessage = "legacy generation 读取失败";
        return false;
    }
    Json jsGeneration;
    try {
        jsGeneration = parseJsonStrict(strValue, "lineage generation");
    } catch (const std::exception &) {
        strMessage = "legacy generation 不是合法 JSON";
        return false;
    }
    if (!jsGeneration.is_object()) {
        strMessage = "legacy generation 必须是对象";
        return false;
    }
    LegacyGenerationState parsed;
    if (jsGeneration.contains("active")) {
        if (!readU64(jsGeneration, "active", parsed.m_u64Active) ||
            parsed.m_u64Active == 0) {
            strMessage = "legacy generation active 非法";
            return false;
        }
    }
    if (jsGeneration.contains("building")) {
        if (!readNullableU64(jsGeneration, "building", parsed.m_u64Building)) {
            strMessage = "legacy generation building 非法";
            return false;
        }
    }
    state = parsed;
    return true;
}

enum class TaskReadStatus { kOk, kAbsent, kError, kMalformed };

struct TaskRead {
    TaskReadStatus m_eStatus = TaskReadStatus::kError;
    Json m_jsTask = Json::object();
    std::string m_strMessage;
};

TaskRead readTask(const MetaStateReadSnapshot &snapshot, const std::string &strProjectId,
                  const std::string &strTaskId) {
    TaskRead result;
    const std::string strKey = taskKey(strProjectId, strTaskId);
    if (strKey.empty()) {
        result.m_eStatus = TaskReadStatus::kError;
        result.m_strMessage = "maintenance task 键非法";
        return result;
    }
    std::string strValue;
    const MetaStateReadSnapshot::LookupStatus lookup =
        snapshot.get(MetaState::cfMeta(), strKey, strValue);
    if (lookup == MetaStateReadSnapshot::LookupStatus::kAbsent) {
        result.m_eStatus = TaskReadStatus::kAbsent;
        return result;
    }
    if (lookup == MetaStateReadSnapshot::LookupStatus::kError) {
        result.m_eStatus = TaskReadStatus::kError;
        result.m_strMessage = "maintenance task 读取失败";
        return result;
    }
    try {
        result.m_jsTask = parseJsonStrict(strValue, "lineage maintenance task");
    } catch (const std::exception &) {
        result.m_eStatus = TaskReadStatus::kMalformed;
        result.m_strMessage = "maintenance task 不是合法 JSON";
        return result;
    }
    if (!result.m_jsTask.is_object()) {
        result.m_eStatus = TaskReadStatus::kMalformed;
        result.m_strMessage = "maintenance task 必须是对象";
        return result;
    }
    result.m_eStatus = TaskReadStatus::kOk;
    return result;
}

bool hasRunningRebuildTask(const MetaStateReadSnapshot &snapshot,
                           const std::string &strProjectId,
                           const std::string &strIgnoreTaskId, bool &bBlocked,
                           std::string &strMessage) {
    bBlocked = false;
    const auto fnScanPrefix = [&](const std::string &strPrefix,
                                  const std::string &strIgnoreKey,
                                  bool bAllowLegacyRebuild,
                                  bool bAllowProjectionRebuild) -> bool {
        std::string strAfter;
        std::size_t nTotal = 0;
        for (;;) {
            const MetaStateReadSnapshot::Page page =
                snapshot.scan(MetaState::cfMeta(), strPrefix, strAfter, 128);
            if (!page.m_bOk) {
                strMessage = "maintenance task 扫描失败";
                return false;
            }
            for (const MetaStateReadSnapshot::Entry &entry : page.m_vEntries) {
                if (!strIgnoreKey.empty() && entry.m_strKey == strIgnoreKey) {
                    continue;
                }
                Json jsTask;
                try {
                    jsTask = parseJsonStrict(entry.m_strValue, "lineage maintenance task");
                } catch (const std::exception &) {
                    strMessage = "maintenance task 损坏，无法判定在途重建";
                    return false;
                }
                if (!jsTask.is_object()) {
                    strMessage = "maintenance task 损坏，无法判定在途重建";
                    return false;
                }
                const std::string strKind = jsTask.value("kind", std::string());
                const bool bRelevant =
                    (bAllowLegacyRebuild && strKind == "REBUILD") ||
                    (bAllowProjectionRebuild && strKind == kKindProjectionRebuild);
                if (!bRelevant) {
                    continue;
                }
                std::string strState;
                if (!readString(jsTask, "state", strState)) {
                    strMessage = "maintenance task state 非法";
                    return false;
                }
                if (strState == kStateRunning || strState == "QUEUED" ||
                    strState == "PREPARED") {
                    bBlocked = true;
                    return true;
                }
                if (strState != kStateComplete && strState != "PARTIAL" &&
                    strState != "FAILED" && strState != "CANCELED") {
                    strMessage = "maintenance task state 未知";
                    return false;
                }
            }
            if (!page.m_bTruncated) {
                return true;
            }
            if (page.m_vEntries.empty()) {
                strMessage = "maintenance task 扫描未前进";
                return false;
            }
            strAfter = page.m_vEntries.back().m_strKey;
            nTotal += page.m_vEntries.size();
            if (nTotal >= 4096) {
                strMessage = "maintenance task 数量超过启动判定上限";
                return false;
            }
        }
    };
    // 内部投影任务（PROJECTION_REBUILD）与公开 legacy REBUILD 任务分别扫描；同 ID 的
    // 公开镜像任务跳过，避免把本次 begin 的公开状态当成其它在途重建。
    if (!fnScanPrefix("lineage/projection_task/" + encodeSegment(strProjectId) + "/",
                      strIgnoreTaskId.empty() ? std::string()
                                              : taskKey(strProjectId, strIgnoreTaskId),
                      false, true)) {
        return false;
    }
    return fnScanPrefix(std::string(kLineageProjectionMaintenancePrefix) +
                            encodeSegment(strProjectId) + "/",
                        strIgnoreTaskId.empty()
                            ? std::string()
                            : publicTaskKey(strProjectId, strIgnoreTaskId),
                        true, false);
}

LineageProjectionApplyResult failResult(int nStatus, const std::string &strCode,
                                        const std::string &strMessage) {
    LineageProjectionApplyResult result;
    result.m_nStatus = nStatus;
    result.m_strErrorCode = strCode;
    result.m_strMessage = strMessage;
    result.m_jsBody = Json::object();
    return result;
}

LineageProjectionApplyResult successResult(const Json &jsBody) {
    LineageProjectionApplyResult result;
    result.m_nStatus = 200;
    result.m_jsBody = jsBody;
    return result;
}

LineageProjectionApplyResult mapBuilderFailure(LineageProjectionStatus eStatus,
                                              const std::string &strMessage) {
    switch (eStatus) {
        case LineageProjectionStatus::kInvalidRequest:
            return failResult(400, "lineage_projection_invalid", strMessage);
        case LineageProjectionStatus::kCasConflict:
        case LineageProjectionStatus::kFeatureInactive:
        case LineageProjectionStatus::kWriteConflict:
        case LineageProjectionStatus::kAbsent:
            return failResult(409, "lineage_projection_conflict", strMessage);
        case LineageProjectionStatus::kMalformedRecord:
        case LineageProjectionStatus::kReadError:
            return failResult(503, "lineage_projection_unavailable", strMessage);
        case LineageProjectionStatus::kOk:
        case LineageProjectionStatus::kStored:
        case LineageProjectionStatus::kReplayed:
            return successResult(Json::object());
    }
    return failResult(503, "lineage_projection_unavailable", "unknown projection status");
}

bool readTaskU64(const Json &jsTask, const char *szKey, std::uint64_t &u64Out) {
    return readU64(jsTask, szKey, u64Out);
}

bool readTaskString(const Json &jsTask, const char *szKey, std::string &strOut) {
    return readString(jsTask, szKey, strOut);
}

bool taskMatchesRebuild(const Json &jsTask, const std::string &strProjectId,
                        const std::string &strTaskId,
                        std::uint64_t u64TargetGeneration, std::string &strState,
                        std::string &strMessage) {
    std::string strKind;
    std::string strMaintenanceId;
    std::string strTaskProject;
    std::uint64_t u64Building = 0;
    if (!readTaskString(jsTask, "kind", strKind) || strKind != kKindProjectionRebuild ||
        !readTaskString(jsTask, "maintenance_id", strMaintenanceId) ||
        strMaintenanceId != strTaskId ||
        !readTaskString(jsTask, "project_id", strTaskProject) ||
        strTaskProject != strProjectId ||
        !readTaskString(jsTask, "state", strState) ||
        !readTaskU64(jsTask, "building", u64Building) ||
        u64Building != u64TargetGeneration) {
        strMessage = "projection rebuild task 与命令身份不一致";
        return false;
    }
    return true;
}

bool taskMatchesRetire(const Json &jsTask, const std::string &strProjectId,
                       const std::string &strTaskId,
                       std::uint64_t u64RetiredGeneration, std::string &strState,
                       std::string &strMessage) {
    std::string strKind;
    std::string strMaintenanceId;
    std::string strTaskProject;
    std::uint64_t u64Retired = 0;
    if (!readTaskString(jsTask, "kind", strKind) || strKind != kKindProjectionRetire ||
        !readTaskString(jsTask, "maintenance_id", strMaintenanceId) ||
        strMaintenanceId != strTaskId ||
        !readTaskString(jsTask, "project_id", strTaskProject) ||
        strTaskProject != strProjectId ||
        !readTaskString(jsTask, "state", strState) ||
        !readTaskU64(jsTask, "retired_generation", u64Retired) ||
        u64Retired != u64RetiredGeneration) {
        strMessage = "projection retirement task 与命令身份不一致";
        return false;
    }
    return true;
}

Json buildRebuildTask(const std::string &strProjectId, const std::string &strTaskId,
                      std::uint64_t u64ExpectedActive,
                      std::uint64_t u64TargetGeneration,
                      const std::string &strCreatedAt) {
    return Json{{"maintenance_id", strTaskId},
                {"project_id", strProjectId},
                {"kind", kKindProjectionRebuild},
                {"state", kStateRunning},
                {"job_id", strTaskId},
                {"revision", std::uint64_t{1}},
                {"active", u64ExpectedActive},
                {"building", u64TargetGeneration},
                {"cursor_family", "entity"},
                {"after_key_b64", std::string()},
                {"page_seq", std::uint64_t{0}},
                {"processed", std::uint64_t{0}},
                {"builder_done", false},
                {"created_at", strCreatedAt},
                {"completed_at", nullptr},
                {"error_code", nullptr}};
}

/**
 * @brief 由内部投影任务投影公开 maintenance_task；字段集合与旧 REBUILD 任务逐一对应。
 *
 * 公开契约（docs/contracts/lineage-v1.schema.json）禁止额外字段且 kind 只允许
 * BACKFILL/REBUILD；内部 job/cursor/page 字段只留在独立 projection_task 命名空间。
 */
Json buildPublicRebuildTask(const Json &jsInternal) {
    Json jsCompletedAt = Json();
    const auto iterCompleted = jsInternal.find("completed_at");
    if (iterCompleted != jsInternal.end() && !iterCompleted->is_null()) {
        jsCompletedAt = *iterCompleted;
    }
    return Json{{"maintenance_id", jsInternal.value("maintenance_id", std::string())},
                {"project_id", jsInternal.value("project_id", std::string())},
                {"kind", "REBUILD"},
                {"state", jsInternal.value("state", std::string())},
                {"revision", jsInternal.value("revision", std::uint64_t{0})},
                {"scan_watermark", std::uint64_t{0}},
                {"covered_watermark", std::uint64_t{0}},
                {"processed", jsInternal.value("processed", std::uint64_t{0})},
                {"gap_count", std::uint64_t{0}},
                {"created_at", jsInternal.value("created_at", std::string())},
                {"completed_at", jsCompletedAt},
                {"error_code", nullptr}};
}

Json buildRetireTask(const std::string &strProjectId, const std::string &strTaskId,
                     std::uint64_t u64RetiredGeneration,
                     const std::string &strCreatedAt) {
    return Json{{"maintenance_id", strTaskId},
                {"project_id", strProjectId},
                {"kind", kKindProjectionRetire},
                {"state", kStateRunning},
                {"revision", std::uint64_t{1}},
                {"retired_generation", u64RetiredGeneration},
                {"after_key_b64", std::string()},
                {"processed", std::uint64_t{0}},
                {"created_at", strCreatedAt},
                {"completed_at", nullptr},
                {"error_code", nullptr}};
}

bool readAction(const Json &jsCommand, std::string &strAction) {
    return readString(jsCommand, "action", strAction);
}

bool parsePageCursor(const Json &jsCommand, ProjectionCursor &cursor,
                     std::string &strMessage) {
    std::string strFamily;
    std::string strAfterB64;
    if (!readString(jsCommand, "cursor_family", strFamily) ||
        !readString(jsCommand, "after_key_b64", strAfterB64)) {
        strMessage = "page cursor 字段非法";
        return false;
    }
    if (strFamily == "entity") {
        cursor.m_eFamily = ProjectionRowFamily::kEntity;
    } else if (strFamily == "edge") {
        cursor.m_eFamily = ProjectionRowFamily::kEdge;
    } else {
        strMessage = "page cursor family 未知";
        return false;
    }
    if (!base64UrlDecode(strAfterB64, cursor.m_strAfterCanonicalKey)) {
        strMessage = "page cursor after_key_b64 解码失败";
        return false;
    }
    return true;
}

LineageProjectionApplyResult applyBegin(MetaState &meta, std::uint64_t u64ApplyIndex,
                                        const Json &jsCommand) {
    std::string strProjectId;
    std::string strTaskId;
    std::string strCreatedAt;
    std::uint64_t u64ExpectedActive = 0;
    std::uint64_t u64CanonicalTag = 0;
    if (!readString(jsCommand, "project_id", strProjectId) ||
        !readString(jsCommand, "task_id", strTaskId) ||
        !readString(jsCommand, "created_at", strCreatedAt) ||
        !readU64(jsCommand, "expected_active", u64ExpectedActive) ||
        !readU64(jsCommand, "canonical_visible_generation", u64CanonicalTag)) {
        return failResult(400, "lineage_projection_invalid", "begin 字段非法");
    }
    if (!isNonEmptyId(strProjectId) || !isLowerHex32(strTaskId) ||
        !isNonEmptyId(strCreatedAt) || u64CanonicalTag == 0 || u64ApplyIndex == 0) {
        return failResult(400, "lineage_projection_invalid", "begin 身份/水位非法");
    }
    const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
    if (!snapshot.valid()) {
        return failResult(503, "lineage_projection_unavailable", "读快照无效");
    }
    LegacyGenerationState legacy;
    std::string strMessage;
    if (!readLegacyGeneration(snapshot, strProjectId, legacy, strMessage)) {
        // 旧 generation 记录是副本本地状态；损坏/读失败按可重试落盘失败处理，而不是
        // 伪装成确定性 CAS 冲突。
        return failResult(503, "lineage_projection_unavailable", strMessage);
    }
    if (legacy.m_u64Building != 0) {
        return failResult(409, "lineage_projection_legacy_job",
                          "legacy building 代仍有在途任务");
    }
    const LineageProjectionSelectorRead selector =
        readLineageProjectionSelector(snapshot, strProjectId);
    if (selector.m_eStatus == LineageProjectionStatus::kMalformedRecord ||
        selector.m_eStatus == LineageProjectionStatus::kReadError) {
        return failResult(503, "lineage_projection_unavailable",
                          selector.m_strMessage.empty()
                              ? "projection selector 损坏，围栏失败关闭"
                              : selector.m_strMessage);
    }

    std::vector<MetaState::RawWrite> vWrites;
    Json jsTask;
    if (selector.m_eStatus == LineageProjectionStatus::kAbsent) {
        if (u64ExpectedActive != 0) {
            return failResult(409, "lineage_projection_conflict",
                              "首次激活必须 expected_active=0");
        }
        if (legacy.m_u64Active != u64CanonicalTag) {
            return failResult(409, "lineage_projection_conflict",
                              "首次激活 canonical tag 与 legacy active 不一致");
        }
        bool bRunning = false;
        if (!hasRunningRebuildTask(snapshot, strProjectId, std::string(), bRunning,
                                   strMessage)) {
            return failResult(503, "lineage_projection_unavailable", strMessage);
        }
        if (bRunning) {
            return failResult(409, "lineage_projection_conflict",
                              "已有在途 legacy 重建任务");
        }
        const std::string strRetireKey = retireKey(strProjectId);
        std::string strRetireValue;
        const MetaStateReadSnapshot::LookupStatus retireLookup =
            snapshot.get(MetaState::cfMeta(), strRetireKey, strRetireValue);
        if (retireLookup == MetaStateReadSnapshot::LookupStatus::kOk) {
            return failResult(409, "lineage_projection_conflict",
                              "首次激活前存在悬挂退役记录");
        }
        if (retireLookup == MetaStateReadSnapshot::LookupStatus::kError) {
            return failResult(503, "lineage_projection_unavailable",
                              "退役记录读取失败");
        }
        LineageProjectionMigrationRequest migration;
        migration.m_strProjectId = strProjectId;
        migration.m_u64CanonicalVisibleGeneration = u64CanonicalTag;
        migration.m_u64TargetProjectionGeneration = u64ApplyIndex;
        const LineageProjectionWriteResult selectorWrites =
            buildLineageProjectionFirstMigrationSelector(snapshot, migration);
        if (selectorWrites.m_eStatus != LineageProjectionStatus::kStored) {
            return mapBuilderFailure(selectorWrites.m_eStatus,
                                     selectorWrites.m_strMessage);
        }
        jsTask = buildRebuildTask(strProjectId, strTaskId, 0, u64ApplyIndex,
                                  strCreatedAt);
        const std::string strTaskKey = taskKey(strProjectId, strTaskId);
        if (strTaskKey.empty()) {
            return failResult(400, "lineage_projection_invalid",
                              "maintenance task 键非法");
        }
        vWrites = selectorWrites.m_vWrites;
        vWrites.push_back(
            MetaState::rawPut(MetaState::cfMeta(), strTaskKey, dumpJson(jsTask)));
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(), publicTaskKey(strProjectId, strTaskId),
            dumpJson(buildPublicRebuildTask(jsTask))));
        if (!meta.applyBatch(vWrites)) {
            return failResult(503, "lineage_projection_unavailable",
                              "projection 首次激活落盘失败");
        }
        return successResult(jsTask);
    }

    // Strict selector presence is the replicated per-project legacy fence.
    if (selector.m_selector.m_u64CanonicalVisibleGeneration != u64CanonicalTag) {
        return failResult(409, "lineage_projection_conflict",
                          "命令 canonical tag 与项目 selector 不一致");
    }
    bool bRunning = false;
    if (!hasRunningRebuildTask(snapshot, strProjectId, strTaskId, bRunning,
                               strMessage)) {
        return failResult(503, "lineage_projection_unavailable", strMessage);
    }
    if (bRunning) {
        return failResult(409, "lineage_projection_conflict",
                          "已有在途血缘重建任务");
    }
    if (u64ExpectedActive == 0) {
        // First-activation replay identity comes from selector + persisted task.
        const TaskRead task = readTask(snapshot, strProjectId, strTaskId);
        if (task.m_eStatus != TaskReadStatus::kOk ||
            selector.m_selector.m_u64ActiveProjectionGeneration != 0 ||
            selector.m_selector.m_u64BuildingProjectionGeneration == 0) {
            return failResult(409, "lineage_projection_conflict",
                              "首次激活重放缺少 selector/task 身份");
        }
        std::string strTaskState;
        if (!taskMatchesRebuild(task.m_jsTask, strProjectId, strTaskId,
                                selector.m_selector.m_u64BuildingProjectionGeneration,
                                strTaskState, strMessage) ||
            strTaskState != kStateRunning) {
            return failResult(409, "lineage_projection_conflict",
                              strMessage.empty()
                                  ? "首次激活重放 task 状态不匹配"
                                  : strMessage);
        }
        return successResult(task.m_jsTask);
    }

    // repeat rebuild 的崩溃/重放身份：selector 仍持有同一 building 目标代，且持久化任务
    // 与它一致时，重放 begin 返回原任务，不因新的 apply_index 另起一代。
    if (selector.m_selector.m_u64BuildingProjectionGeneration != 0 &&
        selector.m_selector.m_u64ActiveProjectionGeneration == u64ExpectedActive) {
        const TaskRead replayTask = readTask(snapshot, strProjectId, strTaskId);
        std::string strReplayState;
        if (replayTask.m_eStatus == TaskReadStatus::kOk &&
            taskMatchesRebuild(replayTask.m_jsTask, strProjectId, strTaskId,
                               selector.m_selector.m_u64BuildingProjectionGeneration,
                               strReplayState, strMessage) &&
            strReplayState == kStateRunning) {
            return successResult(replayTask.m_jsTask);
        }
    }

    LineageProjectionRebuildRequest rebuild;
    rebuild.m_strProjectId = strProjectId;
    rebuild.m_u64CanonicalVisibleGeneration = u64CanonicalTag;
    rebuild.m_u64ExpectedActiveProjectionGeneration = u64ExpectedActive;
    rebuild.m_u64TargetProjectionGeneration = u64ApplyIndex;
    const LineageProjectionWriteResult selectorWrites =
        buildLineageProjectionRebuildSelector(snapshot, rebuild);
    if (selectorWrites.m_eStatus == LineageProjectionStatus::kReplayed) {
        const TaskRead task = readTask(snapshot, strProjectId, strTaskId);
        std::string strTaskState;
        if (task.m_eStatus == TaskReadStatus::kOk &&
            taskMatchesRebuild(task.m_jsTask, strProjectId, strTaskId, u64ApplyIndex,
                               strTaskState, strMessage) &&
            strTaskState == kStateRunning) {
            return successResult(task.m_jsTask);
        }
        return failResult(503, "lineage_projection_unavailable",
                          "repeat rebuild 重放缺少匹配任务记录");
    }
    if (selectorWrites.m_eStatus != LineageProjectionStatus::kStored) {
        return mapBuilderFailure(selectorWrites.m_eStatus,
                                 selectorWrites.m_strMessage);
    }
    jsTask = buildRebuildTask(strProjectId, strTaskId, u64ExpectedActive, u64ApplyIndex,
                              strCreatedAt);
    const std::string strTaskKey = taskKey(strProjectId, strTaskId);
    if (strTaskKey.empty()) {
        return failResult(400, "lineage_projection_invalid", "maintenance task 键非法");
    }
    vWrites = selectorWrites.m_vWrites;
    vWrites.push_back(
        MetaState::rawPut(MetaState::cfMeta(), strTaskKey, dumpJson(jsTask)));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), publicTaskKey(strProjectId, strTaskId),
        dumpJson(buildPublicRebuildTask(jsTask))));
    if (!meta.applyBatch(vWrites)) {
        return failResult(503, "lineage_projection_unavailable",
                          "projection repeat rebuild 落盘失败");
    }
    return successResult(jsTask);
}

LineageProjectionApplyResult applyPage(MetaState &meta, std::uint64_t u64ApplyIndex,
                                       const Json &jsCommand) {
    (void)u64ApplyIndex;
    std::string strProjectId;
    std::string strTaskId;
    std::string strJobId;
    std::uint64_t u64Target = 0;
    std::uint64_t u64CanonicalTag = 0;
    std::uint64_t u64ExpectedPageSeq = 0;
    std::uint64_t u64MaxBytes = 0;
    std::uint64_t u64MaxRows = 0;
    ProjectionCursor cursor;
    std::string strMessage;
    if (!readString(jsCommand, "project_id", strProjectId) ||
        !readString(jsCommand, "task_id", strTaskId) ||
        !readString(jsCommand, "job_id", strJobId) ||
        !readU64(jsCommand, "target_projection_generation", u64Target) ||
        !readU64(jsCommand, "canonical_visible_generation", u64CanonicalTag) ||
        !readU64(jsCommand, "expected_page_seq", u64ExpectedPageSeq) ||
        !readU64(jsCommand, "max_bytes", u64MaxBytes) ||
        !readU64(jsCommand, "max_rows", u64MaxRows) ||
        !parsePageCursor(jsCommand, cursor, strMessage)) {
        return failResult(400, "lineage_projection_invalid", "page 字段非法");
    }
    if (!isNonEmptyId(strProjectId) || !isLowerHex32(strTaskId) ||
        !isNonEmptyId(strJobId) || u64Target == 0 || u64CanonicalTag == 0 ||
        u64MaxBytes == 0 || u64MaxRows == 0) {
        return failResult(400, "lineage_projection_invalid", "page 身份/上界非法");
    }
    const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
    if (!snapshot.valid()) {
        return failResult(503, "lineage_projection_unavailable", "读快照无效");
    }
    const LineageProjectionSelectorRead selector =
        readLineageProjectionSelector(snapshot, strProjectId);
    if (selector.m_eStatus == LineageProjectionStatus::kMalformedRecord ||
        selector.m_eStatus == LineageProjectionStatus::kReadError) {
        return failResult(503, "lineage_projection_unavailable",
                          selector.m_strMessage.empty()
                              ? "projection selector 损坏，围栏失败关闭"
                              : selector.m_strMessage);
    }
    if (selector.m_eStatus != LineageProjectionStatus::kOk ||
        selector.m_selector.m_u64CanonicalVisibleGeneration != u64CanonicalTag) {
        return failResult(409, "lineage_projection_conflict",
                          "page 与项目 selector 不匹配");
    }
    const TaskRead task = readTask(snapshot, strProjectId, strTaskId);
    if (task.m_eStatus != TaskReadStatus::kOk) {
        return failResult(task.m_eStatus == TaskReadStatus::kMalformed
                              ? 503
                              : 409,
                          "lineage_projection_conflict", "page 任务记录不可用");
    }
    std::string strTaskState;
    if (!taskMatchesRebuild(task.m_jsTask, strProjectId, strTaskId, u64Target,
                            strTaskState, strMessage)) {
        return failResult(409, "lineage_projection_conflict", strMessage);
    }
    // 分页作业身份必须绑定到 begin 持久化的 job_id，避免同 task/target 下用不同 job
    // 继续推进或伪造重放。
    std::string strPersistedJobId;
    if (!readTaskString(task.m_jsTask, "job_id", strPersistedJobId) ||
        strPersistedJobId != strJobId) {
        return failResult(409, "lineage_projection_conflict",
                          "page job_id 与持久化任务不一致");
    }
    if (strTaskState == kStateComplete) {
        return successResult(task.m_jsTask);
    }
    if (strTaskState != kStateRunning) {
        return failResult(503, "lineage_projection_unavailable",
                          "page 任务状态未知");
    }

    ProjectionPageRequest pageRequest;
    pageRequest.m_identity.m_strJobId = strJobId;
    pageRequest.m_identity.m_strProjectId = strProjectId;
    pageRequest.m_identity.m_u64TargetProjectionGeneration = u64Target;
    pageRequest.m_identity.m_u64CanonicalVisibleGeneration = u64CanonicalTag;
    pageRequest.m_u64ExpectedPageSeq = u64ExpectedPageSeq;
    pageRequest.m_cursor = cursor;
    pageRequest.m_nMaxRows = static_cast<std::size_t>(u64MaxRows);
    pageRequest.m_u64MaxBytes = u64MaxBytes;
    const LineageProjectionWriteResult page =
        buildLineageProjectionPage(snapshot, pageRequest);
    if (page.m_eStatus == LineageProjectionStatus::kReplayed) {
        return successResult(task.m_jsTask);
    }
    if (page.m_eStatus != LineageProjectionStatus::kStored) {
        return mapBuilderFailure(page.m_eStatus, page.m_strMessage);
    }

    Json jsTask = task.m_jsTask;
    std::uint64_t u64Revision = 0;
    std::uint64_t u64Processed = 0;
    (void)readTaskU64(task.m_jsTask, "revision", u64Revision);
    (void)readTaskU64(task.m_jsTask, "processed", u64Processed);
    jsTask["revision"] = u64Revision + 1;
    jsTask["page_seq"] = page.m_u64NextPageSeq;
    jsTask["cursor_family"] = taskCursorFamily(page.m_cursor.m_eFamily);
    jsTask["after_key_b64"] =
        base64UrlEncode(page.m_cursor.m_strAfterCanonicalKey);
    jsTask["processed"] = u64Processed + static_cast<std::uint64_t>(page.m_nRows);
    jsTask["builder_done"] = page.m_bComplete;

    std::vector<MetaState::RawWrite> vWrites = page.m_vWrites;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), taskKey(strProjectId, strTaskId), dumpJson(jsTask)));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), publicTaskKey(strProjectId, strTaskId),
        dumpJson(buildPublicRebuildTask(jsTask))));
    if (!meta.applyBatch(vWrites)) {
        return failResult(503, "lineage_projection_unavailable",
                          "projection page 落盘失败");
    }
    return successResult(jsTask);
}

LineageProjectionApplyResult applyFinish(MetaState &meta, std::uint64_t u64ApplyIndex,
                                         const Json &jsCommand) {
    (void)u64ApplyIndex;
    std::string strProjectId;
    std::string strTaskId;
    std::string strJobId;
    std::string strCompletedAt;
    std::uint64_t u64Target = 0;
    std::uint64_t u64ExpectedPageSeq = 0;
    if (!readString(jsCommand, "project_id", strProjectId) ||
        !readString(jsCommand, "task_id", strTaskId) ||
        !readString(jsCommand, "job_id", strJobId) ||
        !readString(jsCommand, "completed_at", strCompletedAt) ||
        !readU64(jsCommand, "target_projection_generation", u64Target) ||
        !readU64(jsCommand, "expected_page_seq", u64ExpectedPageSeq)) {
        return failResult(400, "lineage_projection_invalid", "finish 字段非法");
    }
    if (!isNonEmptyId(strProjectId) || !isLowerHex32(strTaskId) ||
        !isNonEmptyId(strJobId) || !isNonEmptyId(strCompletedAt) ||
        u64Target == 0) {
        return failResult(400, "lineage_projection_invalid", "finish 身份非法");
    }
    const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
    if (!snapshot.valid()) {
        return failResult(503, "lineage_projection_unavailable", "读快照无效");
    }
    const LineageProjectionSelectorRead selector =
        readLineageProjectionSelector(snapshot, strProjectId);
    if (selector.m_eStatus == LineageProjectionStatus::kMalformedRecord ||
        selector.m_eStatus == LineageProjectionStatus::kReadError) {
        return failResult(503, "lineage_projection_unavailable",
                          selector.m_strMessage.empty()
                              ? "projection selector 损坏，围栏失败关闭"
                              : selector.m_strMessage);
    }
    if (selector.m_eStatus != LineageProjectionStatus::kOk) {
        return failResult(409, "lineage_projection_conflict",
                          "finish 缺少项目 selector");
    }
    const TaskRead task = readTask(snapshot, strProjectId, strTaskId);
    if (task.m_eStatus != TaskReadStatus::kOk) {
        return failResult(task.m_eStatus == TaskReadStatus::kMalformed
                              ? 503
                              : 409,
                          "lineage_projection_conflict", "finish 任务记录不可用");
    }
    std::string strTaskState;
    std::string strMessage;
    if (!taskMatchesRebuild(task.m_jsTask, strProjectId, strTaskId, u64Target,
                            strTaskState, strMessage)) {
        return failResult(409, "lineage_projection_conflict", strMessage);
    }
    if (strTaskState == kStateComplete) {
        return successResult(task.m_jsTask);
    }
    if (strTaskState != kStateRunning) {
        return failResult(503, "lineage_projection_unavailable",
                          "finish 任务状态未知");
    }
    bool bBuilderDone = false;
    if (!readBool(task.m_jsTask, "builder_done", bBuilderDone) || !bBuilderDone) {
        return failResult(409, "lineage_projection_conflict",
                          "finish 要求分页 EOF 已持久化");
    }

    LineageProjectionFinishRequest finish;
    finish.m_strProjectId = strProjectId;
    finish.m_strJobId = strJobId;
    finish.m_u64TargetProjectionGeneration = u64Target;
    finish.m_u64ExpectedPageSeq = u64ExpectedPageSeq;
    const LineageProjectionWriteResult finishWrites =
        buildLineageProjectionFinishSelector(snapshot, finish);
    if (finishWrites.m_eStatus == LineageProjectionStatus::kReplayed) {
        return failResult(503, "lineage_projection_unavailable",
                          "finish 重放但任务未处于 COMPLETE");
    }
    if (finishWrites.m_eStatus != LineageProjectionStatus::kStored) {
        return mapBuilderFailure(finishWrites.m_eStatus, finishWrites.m_strMessage);
    }

    Json jsTask = task.m_jsTask;
    std::uint64_t u64Revision = 0;
    (void)readTaskU64(task.m_jsTask, "revision", u64Revision);
    jsTask["revision"] = u64Revision + 1;
    jsTask["state"] = kStateComplete;
    jsTask["active"] = u64Target;
    jsTask["building"] = std::uint64_t{0};
    jsTask["builder_done"] = true;
    jsTask["completed_at"] = strCompletedAt;

    std::vector<MetaState::RawWrite> vWrites = finishWrites.m_vWrites;
    const std::uint64_t u64OldActive =
        selector.m_selector.m_u64ActiveProjectionGeneration;
    if (u64OldActive != 0) {
        const std::string strRetireTaskId =
            encodeRetireTaskId(strProjectId, u64OldActive);
        const std::string strRetireTaskKey =
            taskKey(strProjectId, strRetireTaskId);
        if (strRetireTaskKey.empty()) {
            return failResult(400, "lineage_projection_invalid",
                              "retirement task 键非法");
        }
        std::string strExistingTaskValue;
        const MetaStateReadSnapshot::LookupStatus existingLookup =
            snapshot.get(MetaState::cfMeta(), strRetireTaskKey, strExistingTaskValue);
        if (existingLookup == MetaStateReadSnapshot::LookupStatus::kOk) {
            return failResult(503, "lineage_projection_unavailable",
                              "retirement task 已存在但退役记录未在同一批出现");
        }
        if (existingLookup == MetaStateReadSnapshot::LookupStatus::kError) {
            return failResult(503, "lineage_projection_unavailable",
                              "retirement task 存在性检查失败");
        }
        jsTask["retire_task_id"] = strRetireTaskId;
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(), strRetireTaskKey,
            dumpJson(buildRetireTask(strProjectId, strRetireTaskId, u64OldActive,
                                     strCompletedAt))));
    }
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), taskKey(strProjectId, strTaskId), dumpJson(jsTask)));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), publicTaskKey(strProjectId, strTaskId),
        dumpJson(buildPublicRebuildTask(jsTask))));
    if (!meta.applyBatch(vWrites)) {
        return failResult(503, "lineage_projection_unavailable",
                          "projection finish 落盘失败");
    }
    return successResult(jsTask);
}

LineageProjectionApplyResult applyRetire(MetaState &meta, std::uint64_t u64ApplyIndex,
                                         const Json &jsCommand) {
    (void)u64ApplyIndex;
    std::string strProjectId;
    std::string strTaskId;
    std::string strAfterB64;
    std::string strNow;
    std::uint64_t u64RetiredGeneration = 0;
    std::uint64_t u64MaxKeys = 0;
    if (!readString(jsCommand, "project_id", strProjectId) ||
        !readString(jsCommand, "task_id", strTaskId) ||
        !readString(jsCommand, "expected_after_key_b64", strAfterB64) ||
        !readString(jsCommand, "now", strNow) ||
        !readU64(jsCommand, "retired_generation", u64RetiredGeneration) ||
        !readU64(jsCommand, "max_keys", u64MaxKeys)) {
        return failResult(400, "lineage_projection_invalid", "retire 字段非法");
    }
    if (!isNonEmptyId(strProjectId) || !isLowerHex32(strTaskId) ||
        !isNonEmptyId(strNow) || u64RetiredGeneration == 0 || u64MaxKeys == 0) {
        return failResult(400, "lineage_projection_invalid", "retire 身份/上界非法");
    }
    std::string strExpectedAfterKey;
    if (!base64UrlDecode(strAfterB64, strExpectedAfterKey)) {
        return failResult(400, "lineage_projection_invalid",
                          "retire after_key_b64 解码失败");
    }
    const MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
    if (!snapshot.valid()) {
        return failResult(503, "lineage_projection_unavailable", "读快照无效");
    }
    const TaskRead task = readTask(snapshot, strProjectId, strTaskId);
    if (task.m_eStatus != TaskReadStatus::kOk) {
        return failResult(task.m_eStatus == TaskReadStatus::kMalformed
                              ? 503
                              : 409,
                          "lineage_projection_conflict", "retire 任务记录不可用");
    }
    std::string strTaskState;
    std::string strMessage;
    if (!taskMatchesRetire(task.m_jsTask, strProjectId, strTaskId,
                           u64RetiredGeneration, strTaskState, strMessage)) {
        return failResult(409, "lineage_projection_conflict", strMessage);
    }
    if (strTaskState == kStateComplete) {
        return successResult(task.m_jsTask);
    }
    if (strTaskState != kStateRunning) {
        return failResult(503, "lineage_projection_unavailable",
                          "retire 任务状态未知");
    }

    LineageProjectionRetireRequest retire;
    retire.m_strProjectId = strProjectId;
    retire.m_u64RetiredGeneration = u64RetiredGeneration;
    retire.m_strExpectedAfterKey = strExpectedAfterKey;
    retire.m_nMaxKeys = static_cast<std::size_t>(u64MaxKeys);
    const LineageProjectionRetireResult page =
        buildLineageProjectionRetireWrites(snapshot, retire);
    if (page.m_eStatus == LineageProjectionStatus::kReplayed) {
        if (page.m_bComplete && strTaskState == kStateRunning) {
            return failResult(503, "lineage_projection_unavailable",
                              "退役记录已清除但任务仍为 RUNNING");
        }
        return successResult(task.m_jsTask);
    }
    if (page.m_eStatus != LineageProjectionStatus::kStored) {
        return failResult(page.m_eStatus == LineageProjectionStatus::kMalformedRecord ||
                                  page.m_eStatus == LineageProjectionStatus::kReadError
                              ? 503
                              : 409,
                          "lineage_projection_conflict", page.m_strMessage);
    }

    Json jsTask = task.m_jsTask;
    std::uint64_t u64Revision = 0;
    (void)readTaskU64(task.m_jsTask, "revision", u64Revision);
    jsTask["revision"] = u64Revision + 1;
    jsTask["after_key_b64"] = base64UrlEncode(page.m_strNextAfterKey);
    jsTask["processed"] = page.m_u64DeletedTotal;
    jsTask["state"] = page.m_bComplete ? kStateComplete : kStateRunning;
    if (page.m_bComplete) {
        jsTask["completed_at"] = strNow;
    }
    std::vector<MetaState::RawWrite> vWrites = page.m_vWrites;
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), taskKey(strProjectId, strTaskId), dumpJson(jsTask)));
    if (!meta.applyBatch(vWrites)) {
        return failResult(503, "lineage_projection_unavailable",
                          "projection retirement 落盘失败");
    }
    return successResult(jsTask);
}

}  // namespace

bool appendLineageProjectionMirrorWrites(
    const MetaStateReadSnapshot &snapshot, const std::string &strProjectId,
    std::vector<MetaState::RawWrite> &vWrites, std::string &strError) {
    if (!snapshot.valid() || !isNonEmptyId(strProjectId)) {
        strError = "mirror helper 输入非法";
        return false;
    }
    const std::string strEntityPrefix = canonicalEntityPrefix(strProjectId);
    const std::string strEdgePrefix = canonicalEdgePrefix(strProjectId);
    std::vector<LineageCanonicalRowChange> vChanges;
    for (const MetaState::RawWrite &write : vWrites) {
        if (write.m_strCf != MetaState::cfMeta()) {
            continue;
        }
        const bool bEntity = write.m_strKey.size() > strEntityPrefix.size() &&
                             write.m_strKey.compare(0, strEntityPrefix.size(),
                                                    strEntityPrefix) == 0;
        const bool bEdge = write.m_strKey.size() > strEdgePrefix.size() &&
                           write.m_strKey.compare(0, strEdgePrefix.size(),
                                                  strEdgePrefix) == 0;
        if (!bEntity && !bEdge) {
            continue;
        }
        LineageCanonicalRowChange change;
        change.m_strCanonicalKey = write.m_strKey;
        change.m_strValue = write.m_bDelete ? std::string() : write.m_strValue;
        change.m_bDelete = write.m_bDelete;
        vChanges.push_back(std::move(change));
    }
    if (vChanges.empty()) {
        return true;
    }
    const LineageProjectionSelectorRead selector =
        readLineageProjectionSelector(snapshot, strProjectId);
    if (selector.m_eStatus == LineageProjectionStatus::kAbsent) {
        return true;
    }
    if (selector.m_eStatus != LineageProjectionStatus::kOk) {
        strError = selector.m_strMessage.empty() ? "projection selector 不可用"
                                                 : selector.m_strMessage;
        return false;
    }
    if (selector.m_selector.m_u64ActiveProjectionGeneration == 0 &&
        selector.m_selector.m_u64BuildingProjectionGeneration == 0) {
        return true;
    }
    LineageProjectionMirrorRequest mirror;
    mirror.m_strProjectId = strProjectId;
    mirror.m_u64CanonicalVisibleGeneration =
        selector.m_selector.m_u64CanonicalVisibleGeneration;
    mirror.m_u64VisibleProjectionGeneration =
        selector.m_selector.m_u64ActiveProjectionGeneration;
    mirror.m_u64HiddenProjectionGeneration =
        selector.m_selector.m_u64BuildingProjectionGeneration;
    mirror.m_bFeatureActive = true;
    mirror.m_vChanges = std::move(vChanges);
    const LineageProjectionWriteResult mirrorWrites =
        buildLineageProjectionMirrorWrites(mirror);
    if (mirrorWrites.m_eStatus == LineageProjectionStatus::kOk) {
        return true;
    }
    if (mirrorWrites.m_eStatus != LineageProjectionStatus::kStored) {
        strError = mirrorWrites.m_strMessage.empty() ? "projection mirror 失败"
                                                    : mirrorWrites.m_strMessage;
        return false;
    }
    vWrites.insert(vWrites.end(), mirrorWrites.m_vWrites.begin(),
                   mirrorWrites.m_vWrites.end());
    return true;
}

bool lineageProjectionLegacyRebuildBlocked(
    const MetaStateReadSnapshot &snapshot, const std::string &strProjectId,
    std::string &strError) {
    if (!snapshot.valid() || !isNonEmptyId(strProjectId)) {
        strError = "legacy fence 输入非法";
        return true;
    }
    const LineageProjectionSelectorRead selector =
        readLineageProjectionSelector(snapshot, strProjectId);
    if (selector.m_eStatus == LineageProjectionStatus::kAbsent) {
        return false;
    }
    if (selector.m_eStatus != LineageProjectionStatus::kOk) {
        strError = "projection selector 损坏，旧重建必须失败关闭";
        return true;
    }
    strError = "项目已有严格 selector，旧 rebuild stage 必须拒绝";
    return true;
}

LineageProjectionApplyResult applyLineageProjectionCommand(
    MetaState &meta, std::uint64_t u64ApplyIndex, const Json &jsCommand) {
    if (!jsCommand.is_object()) {
        return failResult(400, "lineage_projection_invalid", "命令必须是对象");
    }
    std::string strOp;
    std::string strAction;
    if (!readString(jsCommand, "op", strOp) || strOp != kLineageProjectionCommandOp ||
        !readAction(jsCommand, strAction)) {
        return failResult(400, "lineage_projection_invalid", "op/action 非法");
    }
    if (strAction == "begin") {
        return applyBegin(meta, u64ApplyIndex, jsCommand);
    }
    if (strAction == "page") {
        return applyPage(meta, u64ApplyIndex, jsCommand);
    }
    if (strAction == "finish") {
        return applyFinish(meta, u64ApplyIndex, jsCommand);
    }
    if (strAction == "retire") {
        return applyRetire(meta, u64ApplyIndex, jsCommand);
    }
    return failResult(400, "lineage_projection_invalid", "未知 projection action");
}

std::string encodeLineageProjectionBegin(
    const std::string &strProjectId, const std::string &strTaskId,
    std::uint64_t u64ExpectedActiveProjectionGeneration,
    std::uint64_t u64CanonicalVisibleGeneration, const std::string &strCreatedAt) {
    return dumpJson({{"op", kLineageProjectionCommandOp},
                     {"cv", kLineageProjectionCommandVersion},
                     {"action", "begin"},
                     {"project_id", strProjectId},
                     {"task_id", strTaskId},
                     {"expected_active", u64ExpectedActiveProjectionGeneration},
                     {"canonical_visible_generation", u64CanonicalVisibleGeneration},
                     {"created_at", strCreatedAt}});
}

std::string encodeLineageProjectionPage(
    const std::string &strProjectId, const std::string &strTaskId,
    const std::string &strJobId, std::uint64_t u64TargetProjectionGeneration,
    std::uint64_t u64CanonicalVisibleGeneration, std::uint64_t u64ExpectedPageSeq,
    const ProjectionCursor &cursor, std::size_t nMaxRows, std::uint64_t u64MaxBytes,
    const std::string &strNow) {
    return dumpJson(
        {{"op", kLineageProjectionCommandOp},
         {"cv", kLineageProjectionCommandVersion},
         {"action", "page"},
         {"project_id", strProjectId},
         {"task_id", strTaskId},
         {"job_id", strJobId},
         {"target_projection_generation", u64TargetProjectionGeneration},
         {"canonical_visible_generation", u64CanonicalVisibleGeneration},
         {"expected_page_seq", u64ExpectedPageSeq},
         {"cursor_family", taskCursorFamily(cursor.m_eFamily)},
         {"after_key_b64", base64UrlEncode(cursor.m_strAfterCanonicalKey)},
         {"max_rows", nMaxRows},
         {"max_bytes", u64MaxBytes},
         {"now", strNow}});
}

std::string encodeLineageProjectionFinish(
    const std::string &strProjectId, const std::string &strTaskId,
    const std::string &strJobId, std::uint64_t u64TargetProjectionGeneration,
    std::uint64_t u64ExpectedPageSeq, const std::string &strCompletedAt) {
    return dumpJson({{"op", kLineageProjectionCommandOp},
                     {"cv", kLineageProjectionCommandVersion},
                     {"action", "finish"},
                     {"project_id", strProjectId},
                     {"task_id", strTaskId},
                     {"job_id", strJobId},
                     {"target_projection_generation", u64TargetProjectionGeneration},
                     {"expected_page_seq", u64ExpectedPageSeq},
                     {"completed_at", strCompletedAt}});
}

std::string encodeLineageProjectionRetire(
    const std::string &strProjectId, const std::string &strTaskId,
    std::uint64_t u64RetiredGeneration, const std::string &strExpectedAfterKey,
    std::size_t nMaxKeys, const std::string &strNow) {
    return dumpJson({{"op", kLineageProjectionCommandOp},
                     {"cv", kLineageProjectionCommandVersion},
                     {"action", "retire"},
                     {"project_id", strProjectId},
                     {"task_id", strTaskId},
                     {"retired_generation", u64RetiredGeneration},
                     {"expected_after_key_b64", base64UrlEncode(strExpectedAfterKey)},
                     {"max_keys", nMaxKeys},
                     {"now", strNow}});
}

}  // namespace sp::engine::lineage_projection
