#pragma once

/**
 * @file collection_plan_feedback.h
 * @brief 主动学习计划反馈的确定性 staged-write 消费者缝。
 *
 * 本模块为未来采集任务（CT）同 Raft 事务提交准备可复用的 AL 写入片段：
 *   - 复用 `handlePlanRecord` 的复采结果/信用/库存算法，不实现独立计数器；
 *   - 只在本地临时写集合中生成 AL 记录，成功后追加到调用方父写集合，失败不追加；
 *   - 自身绝不调用 `applyBatch`，绝不递归提交。
 *
 * 调用方前置条件（本函数无法重做）：
 *   - 已校验会话、权限与事务幂等；actor 只用于 AL 审计，授权始终由调用方/apply 负责。
 *   - 已核验 CT 冻结闭包的成员与正文，并确认 `prepared.record` 与该闭包一致；
 *     本函数不读取 CT 闭包，只校验 prepared 记录与计划分组/实际批次的内部对齐。
 *
 * 接受范围：
 *   - 同项目、已确认计划修订；历史已确认修订可显式接收反馈，但写入只落在该修订的
 *     记录/信用键上，不进入更新的计划版本。
 *   - 精确 `plan_ref`（含正文 SHA），且 record 的 `plan_id`/`plan_revision` 必须与之一致；
 *     不允许 prepared 正文或调用参数覆盖计划身份。
 *   - 分组 `task_id`/`scene_id` 精确匹配且 `recollection_target > 0`。
 *   - prepared record 的每个 episode 必须携带 `qualified_evidence`，其任务/场景/实际
 *     `collection_batch_id` 必须与来源 origin 对齐。
 *
 * 内部来源与冲突：
 *   - `CollectionFeedbackOrigin` 的 collection task revision/closure/batch 构成内部结果
 *     命名空间；持久化结果元数据同时记录来源标记与指纹。
 *   - CT 路径读取内部结果键时校验来源标记；同名 result_id 的公开结果不会被当作 CT 回执。
 *     公开 plan-record/复核路径的结果键、响应与既有历史保持不变。
 */

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "common/jsonutil.h"
#include "engine/metastate.h"

namespace sp::engine {

/**
 * @brief CT 回执的内部来源。四个字段都参与内部结果指纹与键命名空间。
 */
struct CollectionFeedbackOrigin {
    std::string m_strCollectionTaskId;
    std::uint64_t m_u64CollectionTaskRevision = 0;
    std::string m_strClosureId;
    std::string m_strCollectionBatchId;

    /// 字段非空/版本为正且标识形状合法时为 true。
    bool valid() const;
    /// 规范对象：四个固定字段，不含调用方可选覆盖。
    Json toJson() const;
    /// `sha256Hex(canonicalJson(toJson()))`。
    std::string fingerprint() const;
};

/**
 * @brief staged 写入结果。失败时 `m_jsResponse` 为空，且父写集合未被修改。
 */
struct CollectionPlanFeedbackResult {
    bool m_bOk = false;
    /// ok / invalid_request / invalid_reference / project_mismatch / plan_not_found /
    /// revision_not_confirmed / plan_digest_mismatch / group_not_found /
    /// recollection_target_missing / invalid_plan_record / invalid_artifact /
    /// invalid_evidence / evidence_unavailable / record_conflict
    std::string m_strCode;
    std::string m_strMessage;
    Json m_jsDetails = Json::object();
    Json m_jsResponse = Json::object();

    std::string m_strPlanId;
    std::uint64_t m_u64Revision = 0;
    std::string m_strRevisionStatus;
    bool m_bCurrentConfirmed = false;
    std::string m_strResultId;
    std::uint64_t m_u64ResultRevision = 0;
    std::uint64_t m_u64RecordSeq = 0;
};

/**
 * @brief 在本地暂存一条 CT 来源的 AL 复采反馈写入。
 *
 * @param meta          只读/写阶段状态机；函数内不提交。
 * @param strProject    当前项目；必须与 plan_ref 解析出的计划正文一致。
 * @param strActor      审计操作者；授权已由调用方完成。
 * @param strAuditKey   调用方事务内的审计种子；内部会按计划版本、来源指纹与结果身份
 *                      再命名空间化。
 * @param strCreatedAt  确定性时间戳（RFC 3339），用于记录/信用/审计。
 * @param i64NowMs      apply 命令携带的确定性当前毫秒。
 * @param jsPlanRef     精确已确认计划引用 `{plan_id, revision, sha256}`。
 * @param origin        CT 任务版本/闭包/实际批次来源。
 * @param strReason     反馈原因。
 * @param jsArtifact    已核验的固定 artifact 引用。
 * @param jsPrepared    `{record, guards}`；record 为已核验的 AL 复采归一化记录，
 *                      每个 episode 必须带 `qualified_evidence`。
 * @param fnGuard       证据守卫函数，必须由调用方提供。
 * @param vParentWrites 父写集合；仅成功时追加，供调用方与 CT 写同事务提交。
 */
CollectionPlanFeedbackResult stageCollectionPlanFeedback(
    MetaState &meta, const std::string &strProject, const std::string &strActor,
    const std::string &strAuditKey, const std::string &strCreatedAt, std::int64_t i64NowMs,
    const Json &jsPlanRef, const CollectionFeedbackOrigin &origin,
    const std::string &strReason, const Json &jsArtifact, const Json &jsPrepared,
    const std::function<bool(const std::string &, const Json &)> &fnGuard,
    std::vector<MetaState::RawWrite> &vParentWrites);

}  // namespace sp::engine
