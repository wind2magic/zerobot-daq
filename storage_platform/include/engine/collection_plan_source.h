#pragma once

/**
 * @file collection_plan_source.h
 * @brief 以只读方式把一个已确认的主动学习计划修订解析为采集任务来源。
 *
 * 边界（与 `docs/collection-task-management-design.md` §5.2 的
 * `source.plan_ref`/`group_ref` 对齐）：
 *   - 只读：不写入计划、预留、审计或幂等记录，也不改变既有结果/信用语义。
 *   - 只接受**同项目、已确认**的不可变计划修订。草稿、未确认修订、跨项目
 *     记录、缺失分组和零 `recollection_target` 分组一律失败关闭。
 *   - `plan_ref.sha256` 是计划修订正文
 *     `sha256Hex(canonicalJson(readPlanRevision(...)))`，**不是**
 *     `selection_digest`；它是"这份已确认计划正文"的固定身份。
 *   - 若调用方只有 `{plan_id, revision}`（例如 Web 从只读计划详情挑选来源），
 *     本解析会返回权威 `plan_ref`（含 `sha256`）供其后续持久化；持久化后再解析
 *     必须携带完全一致的 `sha256`，否则拒绝。
 *   - 历史已确认但已被更新版本取代的修订仍可解析：`revision_status` 为
 *     `superseded` 且 `m_bCurrentConfirmed` 为 false。创建新采集任务是否允许使用
 *     历史修订由调用方决定；本模块只如实区分当前生效与历史。
 */

#include <cstdint>
#include <set>
#include <string>
#include <utility>

#include "common/jsonutil.h"

namespace sp::engine {

class MetaState;

/**
 * @brief 解析结果。失败时字段保持缺省，`m_strCode` 为稳定错误码。
 *
 * 成功时 `m_jsPlanRef` 为权威且可直接持久化的固定引用：
 * `{"plan_id": ..., "revision": ..., "sha256": ...}`。
 * `m_jsGroup` 是该计划正文中与请求 task_id/scene_id 精确匹配的原始分组对象
 * （包含正 `recollection_target`），不做裁剪或字段改写。
 */
struct CollectionPlanSource {
    bool m_bOk = false;
    /// ok / invalid_reference / project_mismatch / plan_not_found /
    /// revision_not_confirmed / plan_digest_mismatch / group_not_found /
    /// recollection_target_missing / invalid_plan_record
    std::string m_strCode;
    std::string m_strMessage;
    Json m_jsDetails = Json::object();

    std::string m_strPlanId;
    std::uint64_t m_u64Revision = 0;
    Json m_jsPlanRef = Json::object();
    std::string m_strPlanSha256;
    /// confirmed / superseded / cancelled
    std::string m_strRevisionStatus;
    bool m_bCurrentConfirmed = false;
    bool m_bProposalBound = false;
    std::string m_strConfirmedAt;

    std::string m_strTaskId;
    std::string m_strSceneId;
    Json m_jsGroup = Json::object();
};

/**
 * @brief 解析同项目中已确认计划修订的指定分组作为采集来源。
 *
 * @param meta       只读状态机；本函数不提交任何写入。
 * @param strProject 调用方当前项目；必须与计划正文的 `project_id` 完全一致。
 * @param jsPlanRef  固定引用对象。必须含 `plan_id` 与非零 `revision`；`sha256`
 *                   可缺省（返回权威引用），一旦提供就必须是 64 位小写十六进制
 *                   且等于计划修订正文的规范摘要。
 * @param strTaskId  语义任务 ID。
 * @param strSceneId 语义场景 ID。
 */
CollectionPlanSource resolveCollectionPlanSource(MetaState &meta,
                                                 const std::string &strProject,
                                                 const Json &jsPlanRef,
                                                 const std::string &strTaskId,
                                                 const std::string &strSceneId);

/** @brief Read scopes with confirmed collection work or an outstanding execution order. */
bool readOpenCollectionScopes(MetaState &meta, const std::string &strProject,
                              std::set<std::pair<std::string, std::string>> &setScopes,
                              const Json *pPlanRef = nullptr,
                              bool bStrictOrderScope = true);

/** @brief 只读汇总精确计划来源的复采任务与结算事实。 */
bool readRecollectionTaskSummary(MetaState &meta, const std::string &strProject,
                                const Json &jsPlanRef, Json &jsSummary);

}  // namespace sp::engine
