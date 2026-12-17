/**
 * @file lineage_auth.h
 * @brief 血缘写命令的统一授权上下文与 apply 侧复核口径。
 *
 * 约束：
 *   - 外部命令必须携带 lineage_auth；缺失即拒，不因 feature 开关而跳过。
 *   - internal 只允许内部投影类命令（ingest/outbox_ack/backfill_task/rebuild）。
 *   - 撤权竞态由 apply 内实时 workflowActorAllowed 覆盖；permission_revision 是签发快照，
 *     当前尚无权威单调来源，故不作为判定依据（如实记录，避免伪造机制）。
 */
#pragma once

#include <cstdint>
#include <string>

#include "common/jsonutil.h"

namespace sp::engine::lineage {

/** @brief 命令里的授权字段名。 */
inline constexpr char kAuthField[] = "lineage_auth";
inline constexpr char kActorInternal[] = "internal";
inline constexpr char kActorUser[] = "user";
inline constexpr char kActorAdmin[] = "admin";

/** @brief internal principal 允许的命令（内部投影，四类上限，不经 HTTP）。 */
inline bool internalMayRun(const std::string &strOp) {
    // internal 只用于引擎自身的四个内部投影入口；其余命令一律走外部身份。
    // 这四项仍各有业务前置条件（项目、任务、epoch），由 apply 分别校验。
    return strOp == "lineage_ingest" || strOp == "lineage_outbox_ack" ||
           strOp == "lineage_backfill_task" || strOp == "lineage_rebuild" ||
           strOp == "lineage_review_drain" || strOp == "lineage_import_state" ||
           strOp == "lineage_maintenance_v1" ||
           strOp == "lineage_report_blob_retire" ||
           strOp == "lineage_report_blob_retire_complete" ||
           strOp == "lineage_report_blob_adopt_scan" ||
           strOp == "lineage_report_blob_retire_scan" ||
           strOp == "lineage_projection_v1";
}

/**
 * @brief 按 op 派生外部调用必需的项目权限。
 *
 * 权限由命令类型决定，不信任命令自带的 permission 字段；返回空串表示该 op
 * 只能由 internal 执行（无外部入口）。
 */
inline std::string requiredPermissionFor(const std::string &strOp) {
    if (strOp == "lineage_admin") return "admin";
    // cv45：独立激活 op 是全局管理动作；不进入 internal 白名单。
    if (strOp == "lineage_atomic_outbox_activate_v1") return "admin";
    if (strOp == "lineage_import_commit") return "data.manage";
    if (strOp == "lineage_conflict_resolve") return "data.manage";
    if (strOp == "lineage_query_publish") return "data.read";
    // cv47 Phase A：stage/chunk-commit/publish 是只读 trace/impact 的副作用，沿用现有
    // trace 的 data.read 授权语义；不得借发布动作抬到 data.manage。gate 激活是全局管理
    // 动作；逻辑 purge 保持 data.manage。
    if (strOp == "lineage_report_blob_stage_v1") return "data.read";
    if (strOp == "lineage_report_blob_chunk_commit_v1") return "data.read";
    if (strOp == "lineage_report_blob_publish_v1") return "data.read";
    if (strOp == "lineage_report_blob_purge_v1") return "data.manage";
    if (strOp == "lineage_report_blob_gate_activate_v1") return "admin";
    if (strOp == "lineage_report_blob_retire_gate_activate_v1") return "admin";
    if (strOp == "lineage_query_purge") return "data.manage";
    if (strOp == "lineage_query_purge_v2") return "data.manage";
    if (strOp == "lineage_import_transition") return "data.manage";
    // 创建补登记/重建：外部须管理权限；internal 走白名单（后台执行已登记任务）。
    if (strOp == "lineage_backfill_task") return "data.manage";
    if (strOp == "lineage_rebuild") return "admin";
    // CV46：公开重建 API 以管理员权限启动；维护续跑走 internal 白名单。
    if (strOp == "lineage_projection_v1") return "admin";
    return std::string();
}

/** @brief 该 op 是否允许 internal（四类内部投影）。 */
inline bool opAllowsInternal(const std::string &strOp) { return internalMayRun(strOp); }

/** @brief 由调用方构造授权块；internal 必须显式构造，不存在隐式降级。 */
inline Json makeAuth(const std::string &strProjectId, const std::string &strActorType,
                     const std::string &strUserId, const std::string &strSessionDigest,
                     const std::string &strPermission, uint64_t u64PermissionRevision,
                     int64_t i64IssuedAtMs) {
    return Json{{"project_id", strProjectId},
                {"actor_type", strActorType},
                {"user_id", strUserId},
                {"session_digest", strSessionDigest},
                {"permission", strPermission},
                {"permission_revision", u64PermissionRevision},
                {"issued_at_ms", i64IssuedAtMs}};
}

/** @brief 结构校验：字段齐全、类型正确、actor_type 合法。 */
inline bool authWellFormed(const Json &jsAuth, std::string &strError) {
    if (!jsAuth.is_object()) {
        strError = "lineage_auth 必须是对象";
        return false;
    }
    const std::string strActorType = jsAuth.value("actor_type", "");
    if (strActorType != kActorInternal && strActorType != kActorUser &&
        strActorType != kActorAdmin) {
        strError = "lineage_auth.actor_type 非法";
        return false;
    }
    // 全局 admin 命令（feature 开关）没有 project_id；其余命令在 apply 侧与命令比对。
    if (!jsAuth.contains("project_id")) {
        strError = "lineage_auth.project_id 缺失";
        return false;
    }
    if (strActorType != kActorInternal) {
        if (jsAuth.value("user_id", "").empty() ||
            jsAuth.value("session_digest", "").empty()) {
            strError = "lineage_auth 缺少 user_id/session_digest";
            return false;
        }
    }
    if (!jsAuth.contains("permission_revision") ||
        !jsAuth["permission_revision"].is_number_unsigned()) {
        strError = "lineage_auth.permission_revision 缺失";
        return false;
    }
    return true;
}

}  // namespace sp::engine::lineage
