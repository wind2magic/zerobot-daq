/**
 * @file engine_apply.cpp
 * @brief Raft 命令的 apply 入口与命令分发。
 *
 * 约束：
 *   - 所有节点按同一日志确定性执行；时间戳由命令携带，apply 不读时钟。
 *   - 未知 op 必须 fail-stop，不得跳过或按缺省分支处理。
 *   - 首结果按 admin_op_id 缓存，重放返回原结果。
 */

#include "engine/distributed_engine.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "common/annotation.h"
#include "common/crypto.h"
#include "common/error.h"
#include "common/jsonutil.h"
#include "common/log.h"
#include "common/metrics.h"
#include "common/pathcheck.h"
#include "common/timeutil.h"
#include "engine/annotationrec.h"
#include "engine/command.h"
#include "engine/feedback_reservation.h"
#include "engine/engine_internal.h"
#include "engine/keycodec.h"
#include "engine/lineage_cv13.h"
#include "engine/metastate.h"
#include "engine/workflow.h"

namespace sp {
namespace engine {

// Raft 命令应用（在所有节点上确定性执行）

namespace {

// apply 版本水位的 begin/finalize 必须成对：命令体抛异常（type_error、未知 CF、
// bad_alloc…）时若跳过 finalize，状态机就停在"水位待定"，而异常会被 Raft 层当成瞬时
// 失败，每心跳重放同一条日志；节点既不前进也不告警。guard 只在未显式 finalize
// 时于析构补一次 finalize(false)：异常路径上本节点确实没有推进状态机，绝不能把水位
// 抬到该命令的 cv。析构中不得抛异常（std::terminate），补写失败只留告警。
class ApplyVersionScope {
public:
    ApplyVersionScope(MetaState *pMeta, uint64_t u64CommandVersion) : m_pMeta(pMeta) {
        if (m_pMeta != nullptr) {
            m_pMeta->beginApplyCommand(u64CommandVersion);
        }
    }

    ApplyVersionScope(const ApplyVersionScope &) = delete;
    ApplyVersionScope &operator=(const ApplyVersionScope &) = delete;

    ~ApplyVersionScope() {
        if (m_pMeta == nullptr || m_bFinalized) {
            return;
        }
        try {
            m_pMeta->finalizeApplyCommand(false);
        } catch (const std::exception &errFinalize) {
            logWarn("engine.apply_version_finalize_failed", {{"error", errFinalize.what()}});
        } catch (...) {
            logWarn("engine.apply_version_finalize_failed", {{"error", "unknown"}});
        }
    }

    // 正常路径显式收尾：返回水位是否已经持久化（业务写路径通常已同批写入；无状态机写
    // 的命令在此单独补写）。R01 的旧错误日志恢复必须在水位落盘成功后才能确认施加。
    bool finalize(bool bApplied) {
        if (m_pMeta == nullptr || m_bFinalized) {
            return true;
        }
        m_bFinalized = true;
        return m_pMeta->finalizeApplyCommand(bApplied);
    }

private:
    MetaState *m_pMeta = nullptr;
    bool m_bFinalized = false;
};

/**
 * @brief 精确 CV45 允许携带的生产者形状。
 *
 * CV45 只覆盖原生 producer 边界。任何其它 op 带 45 都必须 halt，防止无关命令借版本号
 * 在没有 marker/outbox 的情况下抬高水位。失败/心跳/回收/停用等 no-fact 形状不在允许集。
 */
bool isAtomicOutboxProducerCv45(const std::string &strOp, const Json &js) {
    if (strOp == cmd::kPublishVersion || strOp == cmd::kPublishVersionV2 ||
        strOp == cmd::kPublishVersionV3) {
        return true;
    }
    if (strOp == cmd::kTransitionConversion) {
        Json jsTask;
        try {
            const auto iterTask = js.find("task_json");
            if (iterTask == js.end()) {
                return false;
            }
            if (iterTask->is_string()) {
                jsTask = parseJsonStrict(iterTask->get<std::string>(), "task_json");
            } else if (iterTask->is_object()) {
                jsTask = *iterTask;
            } else {
                return false;
            }
        } catch (const std::exception &) {
            return false;
        }
        return jsTask.value("state", "") == "SUCCEEDED";
    }
    if (strOp == cmd::kSubmitAnnotationEpisode ||
        strOp == "submit_annotation_episode_v2" ||
        strOp == cmd::kSubmitAnnotationEpisodeV3 ||
        strOp == cmd::kSubmitAnnotationEpisodeAi) {
        return true;
    }
    if (strOp == "quality_workflow") {
        const std::string strOperation = stringOrEmpty(js, "operation");
        return strOperation == "review" || strOperation == "snapshot-freeze";
    }
    return false;
}

bool isAtomicOutboxCv45Command(const std::string &strOp, const Json &js) {
    return strOp == cmd::kLineageAtomicOutboxActivateV1 ||
           isAtomicOutboxProducerCv45(strOp, js);
}

/**
 * @brief cv47 只允许已登记的 report Blob / Phase B op；其它 op 不得借版本号施加。
 *
 * gate 激活与 retire/adopt/retire-scan 是全局管理/维护动作；stage/chunk-commit/
 * publish/purge 都必须走各自 apply 分支的精确 gate/fence/幂等校验。这里只登记精确
 * op，不提供通用 forward/bypass 形状。
 */
bool isLineageReportBlobCv47Command(const std::string &strOp) {
    return strOp == cmd::kLineageReportBlobGateActivateV1 ||
           strOp == cmd::kLineageReportBlobRetireGateActivateV1 ||
           strOp == cmd::kLineageReportBlobRetire ||
           strOp == cmd::kLineageReportBlobRetireComplete ||
           strOp == cmd::kLineageReportBlobAdoptScan ||
           strOp == cmd::kLineageReportBlobRetireScan ||
           strOp == cmd::kLineageReportBlobStageV1 ||
           strOp == cmd::kLineageReportBlobChunkCommitV1 ||
           strOp == cmd::kLineageReportBlobPublishV1 ||
           strOp == cmd::kLineageReportBlobPurgeV1;
}

}  // namespace

std::string DistributedEngine::applyCommand(uint64_t u64Index, const std::string &strCommand) {
    return applyCommand(u64Index, strCommand, 0);
}

std::string DistributedEngine::applyCommand(uint64_t u64Index, const std::string &strCommand,
                                            uint64_t u64EntryTerm) {
    // fail-stop：已 halt 后不再执行任何命令。applyCommitted 已短路，
    // 正常路径不会走到这里；此处重复防护以免测试缝/未来调用点绕过。诊断字段在锁内读取。
    if (m_bApplyHalted.load()) {
        const std::string strOp = applyHaltedOp();
        return strOp.empty() ? std::string(R"({"apply_halted":true})")
                             : dumpJson({{"apply_halted", true}, {"op", strOp}});
    }
    Json js;
    try {
        js = parseJsonStrict(strCommand, "engine command");
    } catch (const std::exception &) {
        // 入口解析失败（§5.8.3）：旧实现 `return "{}"` 让 lastApplied 照常前进，
        // 该条日志被静默当成功；三节点对同一条日志持有不同状态。改为 fail-stop。
        return haltApply(std::string(), u64Index);
    }
    const std::string strOp = stringOrEmpty(js, "op");
    // noop 显式豁免（§5.8.3）
    //
    // - becomeLeader 追加的本任期空条目是唯一合法的"未知 op 成功"例外（raftnode.cpp
    // kStrNoopCommand）
    // - 无论 cv 为何都必须成功，否则新 Leader 一当选就 halt。
    // - 豁免清单只有这一个成员。
    if (strOp == cmd::kNoop) {
        return "{}";
    }
    // 命令版本判定（§5.8.4）：无 cv 字段的存量日志按基线处理；全部现有 op 都在基线集合内
    //
    // - 升级后重放全部历史日志不会 halt（关键不变量）。
    // - cv > 本节点版本说明该命令由更高版本二进制发出，本节点不认识其语义，必须 fail-stop
    // 而非静默跳过。
    const uint64_t u64CommandVersion = commandVersionOf(js);
    if (u64CommandVersion > cmd::kCurrentCommandVersion) {
        return haltApply(strOp, u64Index);
    }
    // cv=12/13 是保留但从未启用的协议：即使数值低于当前最高版本也不得施加。
    // 旧日志/手工构造的这类命令在任何业务写入前 fail-stop。
    if (u64CommandVersion == 12 || u64CommandVersion == 13) {
        return haltApply(strOp, u64Index);
    }
    // cv45 只能出现在独立激活 op 或明确的原生 producer 形状上。其它命令即使版本上限已
    // 认识 45，也不得借该版本号施加；失败/回收/停用等 no-fact 形状也不在允许集。
    if (u64CommandVersion == cmd::kAtomicOutboxCommandVersion &&
        !isAtomicOutboxCv45Command(strOp, js)) {
        return haltApply(strOp, u64Index);
    }
    if (strOp == cmd::kLineageAtomicOutboxActivateV1 &&
        u64CommandVersion != cmd::kAtomicOutboxCommandVersion) {
        return haltApply(strOp, u64Index);
    }
    // cv46 只能出现在投影 op 上；投影 op 也只接受精确 46。旧组合/手工构造不得借版本号
    // 把新 op 当成旧维护命令，或把旧命令按投影语义施加。
    if (u64CommandVersion == cmd::kLineageProjectionCommandVersion &&
        strOp != cmd::kLineageProjectionV1) {
        return haltApply(strOp, u64Index);
    }
    if (strOp == cmd::kLineageProjectionV1 &&
        u64CommandVersion != cmd::kLineageProjectionCommandVersion) {
        return haltApply(strOp, u64Index);
    }
    // cv47 只能出现在五个独立 report Blob op 上；这些 op 也只接受精确 47。
    if (u64CommandVersion == cmd::kLineageReportBlobCommandVersion &&
        !isLineageReportBlobCv47Command(strOp)) {
        return haltApply(strOp, u64Index);
    }
    if (isLineageReportBlobCv47Command(strOp) &&
        u64CommandVersion != cmd::kLineageReportBlobCommandVersion) {
        return haltApply(strOp, u64Index);
    }
    // 主动学习只有一个合法命令版本：旧 op 固定 cv=14，类型化结果 op 固定 cv=15。
    // 错误版本的对应 op 不得按其它版本的语义施加。
    // cv49 严格复采结项/取消恢复/范围检查边界：只允许精确的复采与采集受影响操作使用，
    // 旧 <=48 命令沿用各自历史语义，避免升级后重放历史日志出现副本分叉。
    const std::string strSubOp = stringOrEmpty(js, "operation");
    const bool bRecollectionStrictCv49 =
        u64CommandVersion == cmd::kRecollectionStrictCloseCommandVersion;
    const auto fnIsRecollectionStrictCv49 = [&]() -> bool {
        if (strOp == cmd::kActiveLearningV1 || strOp == cmd::kActiveLearningProposalV1) {
            return strSubOp == "plan-confirm";
        }
        if (strOp == cmd::kCollectionTaskV1) {
            return strSubOp == "create" || strSubOp == "confirm" ||
                   strSubOp == "assign" || strSubOp == "close" ||
                   strSubOp == "reopen" || strSubOp == "issue";
        }
        if (strOp == cmd::kCollectionTaskV2) {
            return strSubOp == "confirm" || strSubOp == "assign" ||
                   strSubOp == "close" || strSubOp == "reopen" ||
                   strSubOp == "issue" || strSubOp == "activate" ||
                   strSubOp == "order-revise" || strSubOp == "cancel-request" ||
                   strSubOp == "cancel-confirm";
        }
        if (strOp == cmd::kCollectionTaskAttributionV2) {
            return strSubOp == "close";
        }
        if (strOp == cmd::kCollectionTaskCompletionV1) {
            return strSubOp == "close" || strSubOp == "cancel-request" ||
                   strSubOp == "cancel-confirm" || strSubOp == "confirm" ||
                   strSubOp == "assign" || strSubOp == "issue" ||
                   strSubOp == "reopen" || strSubOp == "activate" ||
                   strSubOp == "order-revise";
        }
        if (strOp == cmd::kCollectionTaskPlanV1) {
            return strSubOp == "create";
        }
        return false;
    };
    if (bRecollectionStrictCv49 && !fnIsRecollectionStrictCv49()) {
        return haltApply(strOp, u64Index);
    }
    if (strOp == cmd::kActiveLearningV1 &&
        u64CommandVersion != cmd::kActiveLearningCommandVersion &&
        !(bRecollectionStrictCv49 && strSubOp == "plan-confirm")) {
        return haltApply(strOp, u64Index);
    }
    if (strOp == cmd::kActiveLearningTypedResultV1 &&
        u64CommandVersion != cmd::kActiveLearningTypedResultCommandVersion) {
        return haltApply(strOp, u64Index);
    }
    // 复采当前有效性复核自 cv=16 起才存在；该 op 只接受精确的 16，旧版本号不得按其它
    // 主动学习语义施加，反过来旧 op 也不会被解释成复核命令。
    if (strOp == cmd::kActiveLearningRecollectionRecheckV1 &&
        u64CommandVersion != cmd::kActiveLearningRecollectionRecheckCommandVersion) {
        return haltApply(strOp, u64Index);
    }
    if ((strOp == cmd::kActiveLearningProposalV1) !=
        (u64CommandVersion == cmd::kActiveLearningProposalCommandVersion ||
         (bRecollectionStrictCv49 && strOp == cmd::kActiveLearningProposalV1 &&
          strSubOp == "plan-confirm"))) {
        return haltApply(strOp, u64Index);
    }
    // cv43 是待标注提案的独立 op/版本：不允许 cv41 复采提案与 cv43 待标注提案互相
    // 借用语义或错误版本重放。
    if ((strOp == cmd::kActiveLearningAnnotationProposalV1) !=
        (u64CommandVersion == cmd::kActiveLearningAnnotationProposalCommandVersion)) {
        return haltApply(strOp, u64Index);
    }
    if ((strOp == cmd::kActiveLearningRecollectionCancelV1 ||
         strOp == cmd::kCollectionTaskRecollectionSettlementV1) !=
        (u64CommandVersion == cmd::kRecollectionSettlementCommandVersion)) {
        return haltApply(strOp, u64Index);
    }
    // 采集任务与执行单管理自 cv=17 起才存在：除显式 cv49 严格复采结项/恢复写操作外，
    // 只接受各自原始命令版本，低/错版本号不得施加。
    if (strOp == cmd::kCollectionTaskV1 &&
        u64CommandVersion != cmd::kCollectionTaskCommandVersion &&
        !(bRecollectionStrictCv49 && fnIsRecollectionStrictCv49())) {
        return haltApply(strOp, u64Index);
    }
    if (strOp == cmd::kCollectionTaskV2 &&
        u64CommandVersion != cmd::kCollectionTaskV2CommandVersion &&
        !(bRecollectionStrictCv49 && fnIsRecollectionStrictCv49())) {
        return haltApply(strOp, u64Index);
    }
    if (strOp == cmd::kCollectionTaskPlanV1 &&
        u64CommandVersion != cmd::kCollectionTaskPlanCommandVersion &&
        !(bRecollectionStrictCv49 && fnIsRecollectionStrictCv49())) {
        return haltApply(strOp, u64Index);
    }
    if (strOp == cmd::kCollectionTaskAttributionV1 &&
        u64CommandVersion != cmd::kCollectionTaskAttributionCommandVersion) {
        return haltApply(strOp, u64Index);
    }
    if (strOp == cmd::kCollectionTaskAttributionV2 &&
        u64CommandVersion != cmd::kCollectionTaskAttributionV2CommandVersion &&
        !(bRecollectionStrictCv49 && fnIsRecollectionStrictCv49())) {
        return haltApply(strOp, u64Index);
    }
    if (strOp == cmd::kCollectionTaskOrderReportV1 &&
        u64CommandVersion != cmd::kCollectionTaskOrderReportCommandVersion) {
        return haltApply(strOp, u64Index);
    }
    if (strOp == cmd::kCollectionTaskCompletionV1 &&
        u64CommandVersion != cmd::kCollectionTaskCompletionCommandVersion &&
        !(bRecollectionStrictCv49 && fnIsRecollectionStrictCv49())) {
        return haltApply(strOp, u64Index);
    }
    // AI 配置、旧任务创建与过期只接受精确 cv=27；旧/中间版本号不得按该 op 施加。
    if ((strOp == cmd::kAiConfigSetV1 || strOp == cmd::kAiTaskCreateV1 ||
         strOp == cmd::kAiTaskExpireV1) &&
        u64CommandVersion != cmd::kAiOpenAiCommandVersion) {
        return haltApply(strOp, u64Index);
    }
    // 共享 claim/begin/result op 保留精确 cv27，并允许 cv33 生产执行与 cv35 QC 执行；
    // 对应 purpose 绑定由任务 lane 的 apply 复核，低/中间版本不接受。
    if ((strOp == cmd::kAiTaskClaimV1 || strOp == cmd::kAiWindowBeginCallV1 ||
         strOp == cmd::kAiWindowResultV1) &&
        u64CommandVersion != cmd::kAiOpenAiCommandVersion &&
        u64CommandVersion != cmd::kAiProductionCommandVersion &&
        u64CommandVersion != cmd::kAiQcActivationCommandVersion &&
        u64CommandVersion != cmd::kAiQcEpisodeCommandVersion &&
        u64CommandVersion != cmd::kAiQcSyncEpisodeCommandVersion) {
        return haltApply(strOp, u64Index);
    }
    if (strOp == cmd::kAiTaskCreateProductionV1 &&
        u64CommandVersion != cmd::kAiProductionCommandVersion) {
        return haltApply(strOp, u64Index);
    }
    // 独立 QC 激活/停用与生产 QC 任务只接受精确 cv35；低/中间版本不得按这些 op 施加。
    if ((strOp == cmd::kAiProjectActivationSetQcV1 ||
         strOp == cmd::kAiProjectActivationDisableQcV1 ||
         strOp == cmd::kAiTaskCreateQcV1 ||
         strOp == cmd::kAiWorkerCredentialIssueQcV1) &&
        u64CommandVersion != cmd::kAiQcActivationCommandVersion) {
        return haltApply(strOp, u64Index);
    }
    // 整段 Episode QC（cv36）只接受精确 cv36；低/中间版本不得按这些 op 施加。
    if ((strOp == cmd::kAiProjectActivationSetQcEpisodeV1 ||
         strOp == cmd::kAiProjectActivationDisableQcEpisodeV1 ||
         strOp == cmd::kAiTaskCreateQcEpisodeV1 ||
         strOp == cmd::kAiWorkerCredentialIssueQcEpisodeV1) &&
        u64CommandVersion != cmd::kAiQcEpisodeCommandVersion) {
        return haltApply(strOp, u64Index);
    }
    // 三路同步整段 QC（cv37）只接受精确 cv37；低/中间版本不得按这些 op 施加。
    if ((strOp == cmd::kAiProjectActivationSetQcSyncEpisodeV1 ||
         strOp == cmd::kAiProjectActivationDisableQcSyncEpisodeV1 ||
         strOp == cmd::kAiTaskCreateQcSyncEpisodeV1 ||
         strOp == cmd::kAiWorkerCredentialIssueQcSyncEpisodeV1) &&
        u64CommandVersion != cmd::kAiQcSyncEpisodeCommandVersion) {
        return haltApply(strOp, u64Index);
    }
    // AI 能力开关、Worker 登记与显式协议配置都只接受精确 cv=28；不得用 27 解释。
    if ((strOp == cmd::kAiFeatureSetV1 || strOp == cmd::kAiWorkerRegisterV1 ||
         strOp == cmd::kAiWorkerUpdateV1 || strOp == cmd::kAiConfigSetV2) &&
        u64CommandVersion != cmd::kAiControlCommandVersion) {
        return haltApply(strOp, u64Index);
    }
    // 配置元数据扩展只接受精确 cv=34；低/中间版本号不得按该 op 施加。
    if (strOp == cmd::kAiConfigSetV3 &&
        u64CommandVersion != cmd::kAiConfigMetadataCommandVersion) {
        return haltApply(strOp, u64Index);
    }
    // 冻结描述符创建只接受精确 cv=29；不得用 27/28 解释。
    if (strOp == cmd::kAiTaskCreateV2 &&
        u64CommandVersion != cmd::kAiFrozenTaskCommandVersion) {
        return haltApply(strOp, u64Index);
    }
    // 草稿 AI 来源写入只接受精确 cv=30；低版本号不得按该 op 施加，旧 op 也不会被
    // 解释成来源写入。
    if (strOp == cmd::kAiAnnotationImportV1 &&
        u64CommandVersion != cmd::kAiAnnotationProvenanceCommandVersion) {
        return haltApply(strOp, u64Index);
    }
    if (strOp == cmd::kAiAnnotationImportProdV1 &&
        u64CommandVersion != cmd::kAiProductionCommandVersion) {
        return haltApply(strOp, u64Index);
    }
    // 带来源的草稿保存只接受精确 cv=31；不得用旧 cv7 草稿 op 解释。
    if (strOp == cmd::kPutAnnotationDraftAi &&
        u64CommandVersion != cmd::kAiAnnotationDraftCommandVersion) {
        return haltApply(strOp, u64Index);
    }
    // 带来源的正式提交只接受精确 cv=32；cv45 是激活后的 producer 边界，仍保留 AI 字段
    // 复核。不得用旧提交 op 解释。
    if (strOp == cmd::kSubmitAnnotationEpisodeAi &&
        u64CommandVersion != cmd::kAiAnnotationSubmitCommandVersion &&
        u64CommandVersion != cmd::kAtomicOutboxCommandVersion) {
        return haltApply(strOp, u64Index);
    }
    // 预览重绑只接受精确 cv38；低/中间版本不得按该 op 施加。
    if (strOp == cmd::kRebindAnnotationPreviewV1 &&
        u64CommandVersion != cmd::kAnnotationRebindPreviewCommandVersion) {
        return haltApply(strOp, u64Index);
    }
    // 切换项目存在性复核只接受精确 cv39；不得用旧 cv 解释新 op，也不得把新 op 当旧 op。
    if (strOp == cmd::kSelectWebProjectV2 &&
        u64CommandVersion != cmd::kSelectWebProjectV2CommandVersion) {
        return haltApply(strOp, u64Index);
    }
    // cv40 训练冻结唯一来源协议只接受历史 op `quality_workflow` 的 `snapshot-freeze`
    // 操作；其它 op/operation 不得借用该版本号施加。低 cv 历史 quality_workflow 命令
    // 不受此分支影响，仍按各自历史语义重放（storage lane 负责冻结判定的具体实现）。
    if (u64CommandVersion == cmd::kTrainingFreezeUniqueSourceCommandVersion &&
        (strOp != "quality_workflow" ||
         stringOrEmpty(js, "operation") != "snapshot-freeze")) {
        return haltApply(strOp, u64Index);
    }
    // 生产单项目激活与专用凭据只接受精确 cv=33；低版本号不得按这些 op 施加。
    if ((strOp == cmd::kAiProjectActivationSetV1 ||
         strOp == cmd::kAiProjectActivationDisableV1 ||
         strOp == cmd::kAiWorkerCredentialIssueV1 ||
         strOp == cmd::kAiWorkerCredentialRevokeV1) &&
        u64CommandVersion != cmd::kAiProductionCommandVersion) {
        return haltApply(strOp, u64Index);
    }
    // 线上反馈预留自 cv=25 起才存在：只接受 25（历史重放）或 26（完整接管校验）。
    // 更低/中间版本号不得按该 op 施加。
    if (strOp == feedback_reservation::kReserveOp &&
        u64CommandVersion != feedback_reservation::kLegacyCommandVersion &&
        u64CommandVersion != feedback_reservation::kCommandVersion) {
        return haltApply(strOp, u64Index);
    }
    // cv24 维护/清理只接受历史 24；维护族的续租终结新增 26 解释（cv26 才按实际逐项
    // 裁决写完成回执）。清理 v2 仍只按精确 24 施加。
    if (strOp == cmd::kLineageQueryPurgeV2 &&
        u64CommandVersion != cmd::kLineageMaintenanceCommandVersion) {
        return haltApply(strOp, u64Index);
    }
    if (strOp == cmd::kLineageMaintenanceV1 &&
        u64CommandVersion != cmd::kLineageMaintenanceCommandVersion &&
        u64CommandVersion != cmd::kStateConsistencyCommandVersion) {
        return haltApply(strOp, u64Index);
    }
    // 血缘四条写入路径接受历史 11 与状态一致性 26：
    //   - 11 保持旧语义（批内看不到暂存、best-effort 复核、物化预判回执、单 epoch CAS）；
    //   - 26 启用一致批内视图、实际逐项回执、公开 revision + 私有 epoch 双 CAS 与
    //     同批复核排空。中间版本号不得借任一语义施加。
    if ((strOp == cmd::kLineageIngest || strOp == cmd::kLineageImportState ||
         strOp == cmd::kLineageImportTransition || strOp == cmd::kLineageReviewDrain) &&
        u64CommandVersion != cmd::kLineageCommandVersion &&
        u64CommandVersion != cmd::kStateConsistencyCommandVersion) {
        return haltApply(strOp, u64Index);
    }
    // cv48 只允许两个独立 QC Worker 就绪 op；它们也只接受精确 48。旧组合/手工构造
    // 不得借版本号把新 op 按旧语义施加，或把旧命令按就绪语义施加。
    const bool bQcReadinessOp = strOp == cmd::kQcWorkerReadinessSetV1 ||
                                strOp == cmd::kQcWorkerHeartbeatV1;
    if (bQcReadinessOp != (u64CommandVersion == cmd::kQcWorkerReadinessCommandVersion)) {
        return haltApply(strOp, u64Index);
    }
    // 旧错误日志的窄范围恢复语义（cv=9 恢复节见 docs/distributed-operations.md，
    // 发布门槛见 docs/release-acceptance.md；均不涉及本文件的一般 fail-stop 规则）
    //
    // - 旧 quality_workflow/config-update 中已证实的字段类型错误命令需要版本 9
    //   的解释语义才能确定性恢复。
    // - 对这类窄形状使用 max(载荷 cv, 9) 作为持久化最低解释版本，防止恢复后旧二进制
    //   绕过停用检查启动；原命令 cv 保持不变。
    uint64_t u64InterpretVersion = u64CommandVersion;
    {
        std::string strLegacyField;
        const Json jsInput = js.value("input", Json::object());
        if (strOp == "quality_workflow" && js.value("operation", "") == "config-update" &&
            workflow::hasLegacyInvalidConfigField(jsInput, strLegacyField)) {
            u64InterpretVersion = std::max<uint64_t>(u64CommandVersion, cmd::kQualityWorkflowSafetyCommandVersion);
        }
    }
    // 线上反馈预留的窄类恢复（cv=25 -> 26）不在 apply 前预判：预判会重复授权查询，
    // 且可能在 apply 真实拒绝时只落旧水位。改由 applyReserveCommand 在**已通过授权**并
    // 实际执行到历史 parser 识别的窄形状时回传内部标志；确认没有业务写后，在
    // finalize(true) 之前把 pending 解释水位抬到 26（见下方 bFeedbackLegacyNarrow）。
    // 合法 cv25 载荷维持 25 解释与水位。
    // 已应用命令版本水位（§5.8.5/§5.9.2）：只有通过版本判定、真正要施加的命令才抬高水位
    //
    // - begin 让状态机把水位写进本命令的同一 WriteBatch；finalize
    // 按结果决定是否承认（storage_failure / apply_halted 不得推进；它们表示本节点未真正施加）。
    // - 水位是 max(存量, 本命令 cv)：重放同一命令幂等，且 apply 不读时钟/配置（确定性）。
    // - 成对守卫：命令体抛异常时由析构补 finalize(false)（见 ApplyVersionScope）。
    // - cv45 的 pending 必须从 0 开始：激活 apply 只在唯一合法批次前调用
    //   beginApplyCommand(45)；生产者不提升水位，避免业务拒绝留下 markerless 水位。
    uint64_t u64VersionScope = u64InterpretVersion;
    if (u64CommandVersion == cmd::kAtomicOutboxCommandVersion &&
        isAtomicOutboxCv45Command(strOp, js)) {
        u64VersionScope = 0;
    }
    ApplyVersionScope versionScope(m_meta.get(), u64VersionScope);
    bool bFeedbackLegacyNarrow = false;
    std::string strResult;
    try {
        strResult = applyCommandBody(u64Index, u64EntryTerm, strOp, js,
                                     &bFeedbackLegacyNarrow);
    } catch (const std::exception &errApply) {
        // 命令体抛出说明本节点无法施加该命令（命令形状/CF 损坏、内存不足）
        //
        // - 与未知 op、高版本命令同属"本节点不认识/做不到"：必须 fail-stop
        // 而不是让它退化成每心跳重放的瞬时失败；否则各节点各自跳过不同的日志，
        // 状态静默分叉且ready() 仍 200。
        logError("engine.apply_exception",
                 {{"op", strOp}, {"index", u64Index}, {"error", errApply.what()}});
        return haltApply(strOp, u64Index);
    } catch (...) {
        logError("engine.apply_exception",
                 {{"op", strOp}, {"index", u64Index}, {"error", "unknown"}});
        return haltApply(strOp, u64Index);
    }
    // - 失败形状（storage_failure / apply_halted）表示本节点未推进状态机：不得把水位
    // 抬到该命令的 cv，否则回滚检查会读到"已应用过更高 cv"的假证据。
    bool bApplied = true;
    if (m_meta != nullptr) {
        try {
            const Json jsResult = parseJsonStrict(strResult, "apply result");
            if (jsResult.is_object() &&
                (jsResult.value("storage_failure", false) ||
                 jsResult.value("apply_halted", false))) {
                bApplied = false;
            }
        } catch (const std::exception &) {
            bApplied = true;  // 非 JSON（旧式普通结果）：按业务成功处理
        }
    }
    // 只有真正的历史窄类拒绝（该路径在解析 adopt 前未写任何业务键）才把 pending 解释
    // 水位抬到 26：在 finalize 之前设置，确保水位与本条命令的确认一起持久化；提升失败时
    // 不 finalize，由 ApplyVersionScope 析构补 finalize(false)，不得确认 applied。
    if (bApplied && bFeedbackLegacyNarrow && m_meta != nullptr) {
        try {
            m_meta->beginApplyCommand(std::max<uint64_t>(
                u64InterpretVersion, cmd::kStateConsistencyCommandVersion));
        } catch (const std::exception &errPromote) {
            logError("engine.feedback_legacy_interpret_promote_failed",
                     {{"index", u64Index}, {"error", errPromote.what()}});
            return applyStorageFailureResult("反馈恢复解释水位提升失败");
        }
    }
    const bool bVersionPersisted = versionScope.finalize(bApplied);
    if (bApplied && !bVersionPersisted) {
        // - 水位落盘失败：不得确认该错误日志已施加（Raft 不推进 lastApplied，下轮重放）。
        logError("engine.apply_version_watermark_failed",
                 {{"node_id", m_config.m_strNodeId}, {"index", u64Index}, {"op", strOp},
                  {"command_version", u64InterpretVersion}});
        return applyStorageFailureResult("命令版本水位落盘失败");
    }
    return strResult;
}

std::string DistributedEngine::applyCommandBody(uint64_t u64Index, uint64_t u64EntryTerm,
                                                const std::string &strOp, const Json &js,
                                                bool *pbFeedbackLegacyNarrow) {
    if (js.contains("request_authorization")) {
        const Json &jsActor = js["request_authorization"];
        const std::string strPermission = jsActor.value("permission", "");
        const auto fnAllowed = [&](const std::string &strRequired) {
            return workflowActorAllowed(jsActor.value("project_id", ""), jsActor.value("user_id", ""),
                jsActor.value("session_digest", ""), strRequired, jsActor.value("now_ms", int64_t{0}));
        };
        const bool bAllowed = strPermission.empty() || (strPermission == "annotation.lease" ?
            (fnAllowed("annotation.edit") || fnAllowed("quality.review")) : fnAllowed(strPermission));
        if (!bAllowed) return applyResult(false, "forbidden", "权限或登录在操作生效前已改变", Json::object());
    }
    if (strOp.starts_with("placement_") || strOp == "repair_control" ||
        strOp == "claim_repair_task_v2" || strOp == "report_repair_task_v2") {
        return applyTopologyCommand(u64Index, strOp, js);
    }
    // - 包版本/发布/删除命令会改变 Manifest 引用集合。先失效进程内 GC 索引，再执行
    // 业务写入；下一条 GC apply 会从状态机当前内容重建，绝不使用旧引用判定。
    if (strOp == cmd::kPutPackageVersion || strOp == cmd::kAllocVersion ||
        strOp == cmd::kPublishVersion || strOp == cmd::kPublishVersionV2 ||
        strOp == cmd::kPublishVersionV3 ||
        strOp == cmd::kDeletePackageVersion) {
        m_mapBlobProtectionIndex.clear();
        m_bBlobProtectionIndexValid = false;
    }
    if (strOp == cmd::kPutObject || strOp == cmd::kPutObjectV3) {
        // put_object_v3 是装配对象提交的带代次形状：同一份块校验与落盘实现
        //
        // - 只在 bAssembly 时额外复核装配身份与"对象与会话一致"。
        // - 两条路径共用本段，避免其中一条漏掉块提交校验（那会让对象在块缺失时变可见）。
        const bool bAssembly = (strOp == cmd::kPutObjectV3);
        ObjectRecord record;
        record.m_strObjectId = stringOrEmpty(js, "object_id");
        record.m_strTenant = stringOrEmpty(js, "tenant");
        record.m_u64Size = js.value("size", 0ULL);
        record.m_u32ChunkCount = js.value("chunk_count", 0U);
        record.m_u64Version = js.value("version", 0ULL);
        record.m_strSha256 = stringOrEmpty(js, "sha256");
        record.i64CreatedAtMs = js.value("created_at_ms", int64_t{0});
        if (js.contains("chunks") && js["chunks"].is_array()) {
            for (const auto &jsChunk : js["chunks"]) {
                ChunkRef ref;
                ref.m_u32Index = jsChunk.value("index", 0U);
                ref.m_strChunkId = stringOrEmpty(jsChunk, "chunk_id");
                ref.m_u64Length = jsChunk.value("length", 0ULL);
                record.m_vChunks.push_back(ref);
            }
        }
        // 装配身份复核（§6.2）对象提交必须携带 project_id / upload_id / assembly_epoch
        //
        // - 并在 apply 内确认"当前仍为 ASSEMBLING 且 epoch 匹配、期限与租约未过"。
        // - 迟到的旧装配者在这里就被挡住，不必等到 complete 才比较 epoch。
        if (bAssembly) {
            UploadState assemblyState;
            std::string strAssemblyMsg;
            const std::string strReject = resolveAssemblyWrite(js, assemblyState, strAssemblyMsg);
            if (!strReject.empty()) {
                logWarn("engine.put_object_v3_rejected",
                        {{"object_id", record.m_strObjectId}, {"reason", strReject}});
                return applyResult(false, strReject, strAssemblyMsg, Json::object());
            }
            // - 对象与会话一致：同项目、大小、摘要、块引用（装配块引用登记逐块匹配）。
            std::string strWhy;
            if (record.m_strObjectId != assemblyState.m_strBlobId ||
                record.m_strTenant != assemblyState.m_strProjectId ||
                record.m_u64Size != assemblyState.m_u64Size ||
                record.m_strSha256 != assemblyState.m_strSha256) {
                return applyResult(false, "assembly_object_mismatch",
                                   "装配对象与会话记录不一致（项目/大小/摘要）", Json::object());
            }
            if (!assemblyChunkRefsMatch(record, strWhy)) {
                logWarn("engine.put_object_v3_chunkref_mismatch",
                        {{"object_id", record.m_strObjectId}, {"reason", strWhy}});
                return applyResult(false, "assembly_object_mismatch", strWhy, Json::object());
            }
        } else if (m_meta->resumableUploadAssemblyEnabled() &&
                   hasAssemblyChunkRefs(record.m_strObjectId)) {
            // 迟到旧装配者的另一条路不带装配身份的普通 put_object 指向一个仍带装配临时引用的 Blob
            //
            // - 启用后必须拒绝；否则它能让"已被接管/已过期"的装配重新产生可见对象，而 complete
            // 根本不会走到（会话早已不是它的）。
            logWarn("engine.put_object_rejected_assembly_identity_missing",
                    {{"object_id", record.m_strObjectId}});
            return applyResult(false, "assembly_epoch_required",
                               "该对象仍属于一个装配中的上传会话，必须携带装配代次提交",
                               Json::object());
        }
        // 提交前置条件：对象的每个块必须已在状态机内登记为 COMMITTED
        //
        // - 长度、摘要与引用关系自洽（§3/§6.1）。
        // - 仅凭对象记录无条件置 committed 会让 "块缺失/未提交/被替换"的对象变可见，
        // 随后读取命中坏块、GC 漏删。
        std::string strErr;
        if (!validateObjectCommit(record, strErr)) {
            logWarn("engine.put_object_rejected",
                    {{"object_id", record.m_strObjectId}, {"reason", strErr}});
            return applyResult(false, "invalid_state", strErr, Json::object());
        }
        record.m_eState = ObjectState::kCommitted;  // 可见性只由本命令推进（§3）
        // 对象记录与它的反向索引键同一 WriteBatch落盘（索引由 record 派生
        //
        // - 不改命令形状），且索引写在功能标记启用后才进行（门控：标记未提交前所有版本的 apply
        // 都不写索引键）。
        // - 同批保证 delete_chunks的点查判定能看到本对象的全部块引用
        // "记录可见但索引缺失"的窗口不存在（在索引已就绪的前提下）。
        if (!m_meta->putObjectWithChunkRefs(record)) {
            return applyStorageFailureResult("对象状态落盘失败");
        }
        return dumpJson({{"object_id", record.m_strObjectId}});
    }
    if (strOp == cmd::kDeleteObject) {
        // §4.1：safe_blob_gc 启用后
        //
        // - 迟到的旧 delete_object 不携带来源上下文，无法在 apply 内复核"该 Blob
        // 是否仍被其它版本引用"，一律保守跳过；不得保留可绕过新判据的无条件删除路径。
        // - 启用之前维持历史语义：
        // 重放启用边界之前的旧日志必须得到与旧二进制相同的结果（§3.5/§3.7）。
        if (m_meta->safeBlobGcEnabled()) {
            const std::string strObjectId = stringOrEmpty(js, "object_id");
            logWarn("engine.legacy_delete_object_skipped",
                    {{"node_id", m_config.m_strNodeId}, {"object_id", strObjectId}});
            return blobGcResult(kBlobGcSourceChanged, strObjectId,
                                "legacy_command_without_source");
        }
        // 删除是幂等业务命令；维护任务在多个节点上重跑、同一条命令被重放
        //
        // - 都会再次删除同一个对象。
        // - "记录不存在/已是墓碑"是业务成功，只有真落盘失败才是 database_unavailable。
        // - 旧实现把前者报成落盘失败，applyCommandChecked 抛异常 → lastApplied 停住 →
        // 全集群反复重放同一条并确定性失败。
        const MetaState::DeleteOutcome eOutcome =
            m_meta->deleteObjectTombstone(stringOrEmpty(js, "object_id"),
                                          js.value("commit_index", 0ULL));
        if (eOutcome == MetaState::DeleteOutcome::kStorageFailure) {
            return applyStorageFailureResult("删除墓碑落盘失败");
        }
        return "{}";
    }
    if (strOp == cmd::kAllocChunkGenerations) {
        // 提前分配代际（store-design §11）调用方拿到分配值后先写文件、随 ReplicateChunk 下发
        //
        // - 副本把代际与实际文件绑定；这样即使块元数据尚未提交，
        // 在途的旧代际删除也会被"文件标记更大"挡住。
        std::vector<std::string> vChunkIds;
        if (js.contains("chunk_ids") && js["chunk_ids"].is_array()) {
            for (const auto &jsId : js["chunk_ids"]) {
                if (jsId.is_string()) {
                    vChunkIds.push_back(jsId.get<std::string>());
                }
            }
        }
        std::map<std::string, uint64_t> mapGenerations;
        bool bGenerationExhausted = false;
        if (!m_meta->allocateChunkGenerations(vChunkIds, u64Index, mapGenerations,
                                              &bGenerationExhausted)) {
            if (bGenerationExhausted) {
                // - 水位耗尽：确定性业务条件（重放同样失败），报成落盘失败会让
                // lastApplied 永久停住（同类）。返回业务码，由调用方判定。
                return applyResult(false, "generation_exhausted", "块代际水位耗尽",
                                   Json::object());
            }
            return applyStorageFailureResult("代际分配落盘失败");
        }
        Json jsOut = Json::object();
        for (const auto &[strChunkId, u64Generation] : mapGenerations) {
            jsOut[strChunkId] = u64Generation;
        }
        return dumpJson({{"generations", jsOut}});
    }
    if (strOp == cmd::kPutChunk || strOp == cmd::kPutChunkV3 ||
        strOp == cmd::kPutUploadPartV2) {
        const bool bUploadPart = strOp == cmd::kPutUploadPartV2;
        if (bUploadPart && (stringOrEmpty(js, "upload_project_id").empty() ||
                            stringOrEmpty(js, "upload_id").empty() ||
                            js.value("upload_part_number", -1) < 0 ||
                            !stringOrEmpty(js, "chunk_ref_object_id").empty())) {
            return applyResult(false, "invalid_request", "上传分片身份不完整", Json::object());
        }
        // put_chunk_v3 是装配块登记的带代次形状
        //
        // - 块记录、装配块引用与反向索引仍在同一次 apply / 同一个WriteBatch 落盘
        // - 另要求装配身份匹配。
        // - 迟到旧装配者在这里就被挡住，装配块不会在过期后重新登记（§6.2）。
        const bool bAssembly = (strOp == cmd::kPutChunkV3);
        if (bAssembly) {
            UploadState assemblyState;
            std::string strAssemblyMsg;
            const std::string strReject = resolveAssemblyWrite(js, assemblyState, strAssemblyMsg);
            if (!strReject.empty()) {
                logWarn("engine.put_chunk_v3_rejected",
                        {{"chunk_id", stringOrEmpty(js, "chunk_id")}, {"reason", strReject}});
                return applyResult(false, strReject, strAssemblyMsg, Json::object());
            }
        } else if (m_meta->resumableUploadAssemblyEnabled() &&
                   !stringOrEmpty(js, "chunk_ref_object_id").empty()) {
            // - 旧装配者用无代次的 put_chunk 登记装配块引用：启用后一律拒绝。这一族命令
            // 只来自装配路径（普通整对象写入不写 chunk_ref），因此拒绝它不会影响非装配写入。
            return applyResult(false, "assembly_epoch_required",
                               "装配块登记必须携带装配代次（put_chunk_v3）", Json::object());
        }
        const Json jsPlacement = placementState();
        // PLANNING 是自动 Placement 的权威写暂停：完整块扫描期间不得出现新的 committed
        // 块登记。手动 RUNNING 的既有拒绝保持逐字节不变。
        const std::string strPlacementState = jsPlacement.value("state", "IDLE");
        if (strPlacementState == "RUNNING" || strPlacementState == "PLANNING" ||
            js.value("placement_epoch", 0ULL) != jsPlacement.value("epoch", 0ULL)) {
            return applyResult(false, "reservation_stale", "Placement 代次已变化或迁移中", Json::object());
        }
        ChunkRecord record;
        record.m_strChunkId = stringOrEmpty(js, "chunk_id");
        // - chunk/ 键由内容摘要构成。apply 也必须校验形状，不能只依赖 Leader/HTTP
        // 入口；否则内部命令或旧版本重放可以写入永远无法被 ChunkStore 解码的键。
        if (!isHexSha256(record.m_strChunkId)) {
            return applyResult(false, "invalid_command", "chunk_id 必须是 64 位小写十六进制",
                               Json::object());
        }
        record.m_u64Length = js.value("length", 0ULL);
        record.m_strSha256 = stringOrEmpty(js, "sha256");
        record.m_u32PgId = js.value("pg_id", 0U);
        record.m_nDesiredReplicas = js.value("desired_replicas", kReplicaCount);
        // 命令里的 generation 只是下界；权威代际由状态机分配
        //
        // - 它按 "持久水位 / 现有记录 / 本块回收墓碑" 的最大值 + 1 取值
        // - 因此记录被回收后代际不会回退；同内容重新上传永远拿到没用过的更大代际，
        // 迟到的旧代际副本删除（onDeleteReplicaChunk
        // 按"本地代际更大即拒"判定）就不会删掉新副本。
        record.m_u64Generation = js.value("generation", 0ULL);
        record.m_u64Reservation = js.value("reservation", 0ULL);
        record.m_u64PlacementEpoch = js.value("placement_epoch", 0ULL);
        record.m_i64CreatedAtMs = js.value("created_at_ms", int64_t{0});
        record.m_eState = ChunkState::kCommitted;
        if (js.contains("replica_nodes") && js["replica_nodes"].is_array()) {
            record.m_vReplicaNodes = js["replica_nodes"].get<std::vector<std::string>>();
        }
        // - 提交前复核写文件时的预约：Leader 侧"读下界→写文件"与本次
        // 提交之间可能夹入更新的 alloc+GC，把预约代际的文件当旧副本删掉。若状态机
        // 下界已推进到预约之上，说明这份文件可能已被删除，绝不能把块元数据提交为
        // COMMITTED（否则对象变可见却读不到块）。拒绝本次提交，由写入方重新分配代际。
        // - 校验与记录写入同处一次加锁，且 u64Index 重放幂等优先（同一索引重放不再复核）。
        // - reservation==0 表示不携带（历史命令/构造/test），保持旁路语义。
        bool bReservationStale = false;
        bool bGenerationExhausted = false;
        std::string strUploadRejectCode;
        // 装配路径（chunk_ref_object_id 非空）随块记录在同一 WriteBatch 写两份引用：meta CF
        // 的`object/<id>/chunk/<index>` ChunkRef 记录（5.4
        //
        // - GC 引用集合的旧来源）与 chunkrefs CF的反向索引（5.3，点查判定），由本函数同批落盘。
        // - 索引写由功能标记门控（未启用不写索引键）。
        // - 同批、同索引重放以相同键相同值重写，幂等。
        const std::string strRefObjectId = stringOrEmpty(js, "chunk_ref_object_id");
        const int nRefIndex = js.value("chunk_ref_index", -1);
        if (!m_meta->putChunkAllocatingGeneration(record, u64Index, &bReservationStale,
                                                  &bGenerationExhausted, strRefObjectId,
                                                  nRefIndex,
                                                  bUploadPart ? stringOrEmpty(js, "upload_project_id") : std::string(),
                                                  bUploadPart ? stringOrEmpty(js, "upload_id") : std::string(),
                                                  bUploadPart ? js.value("upload_part_number", -1) : -1,
                                                  &strUploadRejectCode)) {
            if (bGenerationExhausted) {
                // - 水位耗尽：确定性业务条件（重放同样失败），报成落盘失败会让
                // lastApplied 永久停住（同类）。
                return applyResult(false, "generation_exhausted", "块代际水位耗尽",
                                   Json::object());
            }
            return applyStorageFailureResult("块元数据落盘失败");
        }
        if (!strUploadRejectCode.empty()) {
            return applyResult(false, strUploadRejectCode, "上传分片状态已变化", Json::object());
        }
        if (bReservationStale) {
            logWarn("engine.put_chunk_reservation_stale",
                    {{"chunk_id", record.m_strChunkId},
                     {"reservation", record.m_u64Reservation},
                     {"generation", record.m_u64Generation}});
            return applyResult(false, "reservation_stale", "块预约已过期，需重新分配代际",
                               Json::object());
        }
        // - 成功结果必须是结构合法且 ok=true 的对象，供提交侧
        // 只据此判成功；旧实现返回裸 "{}"，缺 ok 字段会被描述为"无法判定"；现在统一为
        // 明确成功形状，`{}`/缺 ok 一律不再被当成功（提交侧 commitPutChunk 同步收紧）。
        return applyResult(true, "ok", "", Json::object());
    }
    if (strOp == feedback_reservation::kReserveOp) {
        const feedback_reservation::AuthorizeFn fnAuthorize =
            [this](const std::string &strProjectId, const std::string &strUserId,
                   const std::string &strSessionDigest, const std::string &strPermission,
                   int64_t i64NowMs) {
                return workflowActorAllowed(strProjectId, strUserId, strSessionDigest,
                                            strPermission, i64NowMs);
            };
        bool bLegacyNarrow = false;
        const std::string strResult = feedback_reservation::applyReserveCommand(
            *m_meta, js, fnAuthorize, &bLegacyNarrow);
        if (bLegacyNarrow && pbFeedbackLegacyNarrow != nullptr) {
            *pbFeedbackLegacyNarrow = true;
        }
        return strResult;
    }
    if (strOp == cmd::kPutPackageVersion) {
        const std::string strRequire = stringOrEmpty(js, "require_state");
        if (!strRequire.empty()) {
            // - 条件写：状态在 Leader 预读之后可能已被并发操作推进（如发布），
            // 必须在状态机内复核，否则陈旧写会覆盖已发布版本。
            const auto optCur = m_meta->getPackageVersion(stringOrEmpty(js, "package_id"),
                                                          js.value("version", 0ULL));
            if (!optCur.has_value()) {
                return applyResult(false, "not_found", "版本不存在", Json::object());
            }
            std::string strCur;
            try {
                strCur = stringOrEmpty(parseJsonStrict(*optCur, "version"), "state");
            } catch (const std::exception &) {
                strCur.clear();
            }
            if (strCur != strRequire) {
                return applyResult(false, "invalid_state", "版本状态已变化", Json::object());
            }
            // §4.2：落盘 Manifest 前在同一 apply 边界内复核每个 Blob（存在、属本项目、
            // 状态COMMITTED）
            //
            // - 只在 safe_blob_gc 启用后生效；启用前重放历史日志维持历史语义（§3.5/§3.7）
            // 启用后拒绝结果映射422 invalid_manifest，不再笼统当成版本状态冲突。
            // - 检查与写入同在一次 apply，不存在"只检查预读"的窗口。
            if (m_meta->safeBlobGcEnabled()) {
                Json jsVersion;
                try {
                    jsVersion = parseJsonStrict(js.value("json", "{}"), "VersionStore");
                } catch (const std::exception &) {
                    return applyResult(false, "invalid_manifest", "版本记录不可解析",
                                       Json::object());
                }
                if (jsVersion.contains("manifest") && !jsVersion["manifest"].is_null()) {
                    const std::string strBad = validateManifestBlobs(
                        packageProjectId(stringOrEmpty(js, "package_id")), jsVersion["manifest"]);
                    if (!strBad.empty()) {
                        return applyResult(false, "invalid_manifest", strBad, Json::object());
                    }
                }
            }
        }
        // 线上反馈预留目标的 Manifest CAS（cv=25/26）。
        //
        // - 只有存在反向索引的预留目标才进入；历史命令没有该键，逐字节保持旧语义。
        // - 首个清单必须与不可变发布意图一致；已有清单只能按完全相同的摘要/内容幂等重放，
        //   否则拒绝覆盖。两个并发 PUT 的 Leader 预读都可能看到“无清单”，但状态机串行
        //   到这里后只有第一个能写，第二个被拒。
        {
            const std::string strPkg = stringOrEmpty(js, "package_id");
            const uint64_t u64Version = js.value("version", 0ULL);
            const std::string strProject = packageProjectId(strPkg);
            bool bExactReplay = false;
            if (!strProject.empty() && !strPkg.empty() && u64Version != 0) {
                const auto optReverse = m_meta->getGeneric(
                    MetaState::cfMeta(),
                    feedback_reservation::packageKey(strProject, strPkg, u64Version));
                if (optReverse.has_value()) {
                    Json jsReverse;
                    try {
                        jsReverse = parseJsonStrict(*optReverse, "反馈预留反向索引");
                    } catch (const std::exception &) {
                        return applyResult(false, "invalid_state", "反馈预留反向索引不可解析",
                                           Json::object());
                    }
                    const auto optRecord = m_meta->getGeneric(
                        MetaState::cfMeta(), stringOrEmpty(jsReverse, "episode_key"));
                    feedback_reservation::Reservation reservation;
                    std::string strReservationError;
                    if (!optRecord.has_value() ||
                        !feedback_reservation::reservationFromJson(
                            *optRecord, reservation, strReservationError) ||
                        reservation.m_strProjectId != strProject ||
                        reservation.m_strPackageId != strPkg ||
                        reservation.m_u64Version != u64Version ||
                        reservation.m_strState != "reserved") {
                        return applyResult(false, "invalid_state",
                                           "反馈预留记录与包/版本/状态不一致",
                                           Json::object());
                    }
                    Json jsNewVersion;
                    try {
                        jsNewVersion = parseJsonStrict(js.value("json", "{}"), "VersionStore");
                    } catch (const std::exception &) {
                        return applyResult(false, "invalid_manifest", "版本记录不可解析",
                                           Json::object());
                    }
                    const bool bNewManifest =
                        jsNewVersion.contains("manifest") &&
                        !jsNewVersion["manifest"].is_null();
                    const auto optCur = m_meta->getPackageVersion(strPkg, u64Version);
                    if (!optCur.has_value()) {
                        return applyResult(false, "not_found", "版本不存在", Json::object());
                    }
                    const VersionStore current = versionFromJson(*optCur);
                    const std::string strNewDigest =
                        stringOrEmpty(jsNewVersion, "manifest_digest");
                    // 摘要必须在 apply 内由规范化正文重算，不能只信调用方给的字段。
                    const std::string strComputedDigest =
                        bNewManifest ? sha256Hex(canonicalJson(jsNewVersion["manifest"]))
                                     : std::string();
                    if (current.m_strPackageId != strPkg ||
                        current.m_u64Version != u64Version) {
                        return applyResult(false, "invalid_state",
                                           "预留记录与包/版本不一致", Json::object());
                    }
                    if (current.m_optManifest.has_value()) {
                        // 已有清单：只有 摘要/正文/包/版本/状态 全部一致才算精确重放，
                        // 且成功时不回写调用方 JSON；其余一律拒绝覆盖。
                        if (current.m_strState != "DRAFT" || !bNewManifest ||
                            strNewDigest.empty() || strComputedDigest != strNewDigest ||
                            current.m_strManifestDigest != strNewDigest ||
                            canonicalJson(*current.m_optManifest) !=
                                canonicalJson(jsNewVersion["manifest"]) ||
                            !feedback_reservation::manifestMatchesReservationIntent(
                                *m_meta, strProject, jsNewVersion["manifest"], reservation,
                                strReservationError)) {
                            return applyResult(false, "invalid_state",
                                               "预留目标已有并发清单，拒绝覆盖",
                                               Json::object());
                        }
                        bExactReplay = true;
                    } else {
                        if (current.m_strState != "DRAFT" || !bNewManifest ||
                            strNewDigest.empty() || strComputedDigest != strNewDigest ||
                            !feedback_reservation::manifestMatchesReservationIntent(
                                *m_meta, strProject, jsNewVersion["manifest"], reservation,
                                strReservationError)) {
                            return applyResult(false, "invalid_manifest",
                                               strReservationError.empty()
                                                   ? "预留目标缺少可验证清单"
                                                   : strReservationError,
                                               Json::object());
                        }
                    }
                }
            }
            if (bExactReplay) {
                return applyResult(true, "ok", "", Json::object());
            }
        }
        if (!m_meta->putPackageVersion(stringOrEmpty(js, "package_id"),
                                       js.value("version", 0ULL), js.value("json", "{}"))) {
            return applyStorageFailureResult("版本落盘失败");
        }
        return "{}";
    }
    if (strOp == cmd::kPutPackageMeta) {
        // - 包创建与幂等记录同一 WriteBatch：同键并发请求在 apply 内串行化，
        // 只有一个创建包，其余返回缓存（见 applyPutPackageMeta）。
        return applyPutPackageMeta(js);
    }
    if (strOp == cmd::kPutToken) {
        // - §7.1：顺序索引由 apply 用本命令的日志索引补齐（命令不带、可信入口也
        // 预知不了顺序）。标记未启用时原样落盘，历史语义逐字节不变。
        const std::string strDigest = stringOrEmpty(js, "digest");
        if (!m_meta->putToken(strDigest, stampTokenIssuedIndex(
                                             strDigest, js.value("json", "{}"), u64Index))) {
            return applyStorageFailureResult("令牌落盘失败");
        }
        return "{}";
    }
    if (strOp == cmd::kPutUpload) {
        return applyPutUpload(js);
    }
    if (strOp == cmd::kPutUploadPart) {
        return applyPutUploadPart(js);
    }
    if (strOp == cmd::kBeginAssemble) {
        return applyBeginAssemble(js);
    }
    if (strOp == cmd::kCompleteUpload) {
        return applyCompleteUpload(js);
    }
    if (strOp == cmd::kDeleteUpload) {
        return applyDeleteUpload(js);
    }
    if (strOp == cmd::kMergeUploadSession) {
        return applyMergeUploadSession(js);
    }
    // - cv=3：装配所有权（epoch / 租约 / 总期限）与完成态只由这些命令推进。登记表与
    // apply 分支同批提交（登记了却没有 apply 分支等于在日志里埋雷）。
    if (strOp == cmd::kEnableResumableUploadAssembly) {
        return applyEnableResumableUploadAssembly(js);
    }
    if (strOp == cmd::kClaimUploadAssembly) {
        return applyClaimUploadAssembly(js);
    }
    if (strOp == cmd::kRenewUploadAssembly) {
        return applyRenewUploadAssembly(js);
    }
    if (strOp == cmd::kCompleteUploadV3) {
        return applyCompleteUploadV3(js);
    }
    if (strOp == cmd::kMigrateUploadAssembly) {
        return applyMigrateUploadAssembly(js);
    }
    if (strOp == cmd::kExpireUpload) {
        // 条件过期：整份覆盖会话会丢掉并发写入的分片进度
        //
        // - 甚至把已 COMPLETE的会话改回 EXPIRED。
        // - 这里在状态机内以当前会话为准复核（§4.2 同款要求）。
        // - OPEN 按 expires_at 到期；ASSEMBLING 按 assembling_started_ms + ASSEMBLING_TTL
        // 到期（now_ms/ttl 均由命令携带，apply 不读时钟/配置）。
        const std::string strUploadId = stringOrEmpty(js, "upload_id");
        const std::string strProjectId = stringOrEmpty(js, "project_id");
        const std::string strNow = stringOrEmpty(js, "now_rfc3339");
        const auto optRaw = m_meta->getUploadSession(strProjectId, strUploadId);
        if (!optRaw.has_value()) {
            return applyResult(false, "not_found", "上传会话不存在", Json::object());
        }
        UploadState state = unpackUploadState(*optRaw);
        if (state.m_strState == "COMPLETE" || state.m_strState == "EXPIRED") {
            // - 已终态：幂等跳过，绝不把 COMPLETE 改回 EXPIRED。
            return applyResult(false, "invalid_state", "会话已处于终态", Json::object());
        }
        const bool bAssemblyOwnership = m_meta->resumableUploadAssemblyEnabled();
        const bool bForce = bAssemblyOwnership && js.value("force", false);
        const std::string strReason = stringOrEmpty(js, "reason");
        if (state.m_strState == "ASSEMBLING") {
            // - 过期规则同样遵守"先看已提交且匹配的对象"：完成状态丢失的上传不得被过期
            // 吞掉；存在匹配对象时先补 COMPLETE（边界之后才启用，边界之前维持历史语义）。
            if (bAssemblyOwnership) {
                std::string strWhy;
                if (uploadObjectMatches(state, strWhy)) {
                    std::vector<MetaState::RawWrite> vWrites;
                    state.m_strState = "COMPLETE";
                    state.m_strExpireReason.clear();
                    state.m_i64AssemblyLeaseExpiresMs = 0;
                    state.m_strAssemblyOwner.clear();
                    appendAssemblyChunkRefDeletes(state.m_strBlobId, vWrites,
                                                 /*bDeleteIndex=*/false);
                    appendSessionChunkRefIndexDeletes(state, vWrites);
                    vWrites.push_back(MetaState::rawPut(
                        MetaState::cfMeta(),
                        MetaState::keyUploadSession(strProjectId, strUploadId),
                        packUploadState(state)));
                    if (!m_meta->applyBatch(vWrites)) {
                        return applyStorageFailureResult("会话完成落盘失败");
                    }
                    return applyResult(true, "ok", "completed", Json::object());
                }
            }
            const int64_t i64NowMs = js.value("now_ms", int64_t{-1});
            const int64_t i64TtlMs = js.value("assembling_ttl_ms", int64_t{-1});
            // - 总期限优先用会话记录的绝对期限（claim 写入），旧会话才回落到
            // "起点 + 命令携带的总期限"；两者都未知时保守跳过（不臆造时间）。
            int64_t i64Deadline = state.m_i64AssemblyDeadlineMs;
            if (i64Deadline <= 0 && state.m_i64AssemblingStartedMs > 0 && i64TtlMs >= 0) {
                i64Deadline = state.m_i64AssemblingStartedMs + i64TtlMs;
            }
            // - 缺 now_ms（旧格式命令）或期限未知：保守跳过，不在此过期。
            if (!bForce && (i64NowMs < 0 || i64Deadline <= 0 || i64NowMs < i64Deadline)) {
                return applyResult(false, "invalid_state", "装配会话尚未到期", Json::object());
            }
        } else if (state.m_strState != "OPEN") {
            return applyResult(false, "invalid_state", "会话状态不可过期", Json::object());
        } else if (!bForce && !state.m_strExpiresAt.empty() && state.m_strExpiresAt > strNow) {
            return applyResult(false, "invalid_state", "会话尚未到期", Json::object());
        }
        // 过期后装配块引用记录不再需要（会话不再接受 complete）
        //
        // - 一并清除，使 reclaimOrphans 能回收已提交的装配块（过期规则）。
        // - 过期的会话没有已提交对象，其装配索引键与分片索引键都可安全删除（bDeleteIndex=true）
        // 否则点查判定会永久挡住这些块的回收。
        std::vector<MetaState::RawWrite> vWrites;
        appendUploadExpiredWrites(
            state, bForce && !strReason.empty() ? strReason : std::string("expired"), vWrites);
        if (!m_meta->applyBatch(vWrites)) {
            return applyStorageFailureResult("会话过期落盘失败");
        }
        Metrics::instance().increment("sp_uploads_expired_total");
        return applyResult(true, "ok", "", Json::object());
    }
    if (strOp == cmd::kPutIdempotency) {
        if (!m_meta->putIdempotency(stringOrEmpty(js, "tenant"), stringOrEmpty(js, "key"),
                                    js.value("status", 200), js.value("response", "{}"))) {
            return applyStorageFailureResult("幂等记录落盘失败");
        }
        return "{}";
    }
    if (strOp == cmd::kPutTask) {
        TaskRecord record;
        record.m_strTaskId = stringOrEmpty(js, "task_id");
        record.m_strKind = js.value("kind", "conversion");
        record.m_u32PgId = js.value("pg_id", 0U);
        record.m_strChunkId = stringOrEmpty(js, "chunk_id");
        record.m_u64Generation = js.value("generation", 0ULL);
        const auto optState = parseTaskState(js.value("state", "PENDING"));
        record.m_eState = optState.has_value() ? *optState : TaskState::kPending;
        record.m_strOwnerNode = stringOrEmpty(js, "owner_node");
        record.m_strSourceNode = stringOrEmpty(js, "source_node");
        record.m_nAttempts = js.value("attempts", 0);
        record.m_strLastError = stringOrEmpty(js, "last_error");
        record.i64LeaseExpiresMs = js.value("lease_expires_ms", int64_t{0});
        record.i64UpdatedAtMs = js.value("updated_at_ms", int64_t{0});
        if (!m_meta->putTask(record)) {
            return applyStorageFailureResult("任务落盘失败");
        }
        return "{}";
    }
    // 修复任务的领取/回报
    //
    // - 租约、持有者与重试上限全部在 apply 内判定，命令只携带请求与时间
    // 这样重复回放同一索引得到同一结果，迟到回报也无法覆盖新持有者（fencing）。
    if (strOp == cmd::kClaimRepairTask) {
        const std::string strTaskId = stringOrEmpty(js, "task_id");
        const std::string strChunkId = stringOrEmpty(js, "chunk_id");
        const std::string strNodeId = stringOrEmpty(js, "node_id");
        const uint64_t u64Generation = js.value("generation", 0ULL);
        const int64_t i64Now = js.value("now_ms", int64_t{0});
        const int64_t i64LeaseMs = std::clamp<int64_t>(
            js.value("lease_ms", int64_t{60000}), 1000, 300000);
        if (strTaskId.empty() || strChunkId.empty() || strNodeId.empty() || i64Now <= 0) {
            return applyResult(false, "invalid_argument", "修复任务参数非法", Json::object());
        }
        const auto optExisting = m_meta->getTask(strTaskId);
        TaskRecord record;
        if (optExisting.has_value()) {
            record = *optExisting;
            if (record.m_strKind != "repair" || record.m_strChunkId != strChunkId ||
                record.m_u64Generation != u64Generation) {
                return applyResult(false, "repair_task_conflict", "修复任务键已被占用",
                                   Json::object());
            }
            if (record.m_eState == TaskState::kSucceeded) {
                return applyResult(true, "", "",
                                   {{"accepted", false}, {"task_id", strTaskId},
                                    {"detail", "repair_task_done"}});
            }
            if (record.m_eState == TaskState::kFailed || record.m_eState == TaskState::kCancelled) {
                return applyResult(true, "", "",
                                   {{"accepted", false}, {"task_id", strTaskId},
                                    {"detail", "repair_task_failed"}});
            }
            // - 同一持有者重领只续租；不同持有者在租约未到期前领取被拒绝，
            // 到期后（或原执行者长时间无回报）允许接管。
            if (!record.m_strOwnerNode.empty() && record.m_strOwnerNode != strNodeId &&
                record.i64LeaseExpiresMs > i64Now) {
                return applyResult(true, "", "",
                                   {{"accepted", false}, {"task_id", strTaskId},
                                    {"detail", "repair_task_leased"},
                                    {"owner_node", record.m_strOwnerNode}});
            }
        } else {
            record.m_strTaskId = strTaskId;
            record.m_strKind = "repair";
            record.m_strChunkId = strChunkId;
            record.m_u64Generation = u64Generation;
        }
        record.m_u32PgId = js.value("pg_id", record.m_u32PgId);
        record.m_strSourceNode = stringOrEmpty(js, "source_node");
        record.m_eState = TaskState::kRunning;
        record.m_strOwnerNode = strNodeId;
        record.i64LeaseExpiresMs = i64Now + i64LeaseMs;
        record.i64UpdatedAtMs = i64Now;
        if (!m_meta->putTask(record)) {
            return applyStorageFailureResult("修复任务落盘失败");
        }
        return applyResult(true, "", "ok",
                           {{"accepted", true}, {"task_id", record.m_strTaskId},
                            {"lease_expires_ms", record.i64LeaseExpiresMs},
                            {"attempts", record.m_nAttempts}});
    }
    if (strOp == cmd::kReportRepairTask) {
        const std::string strTaskId = stringOrEmpty(js, "task_id");
        const std::string strNodeId = stringOrEmpty(js, "node_id");
        const bool bSuccess = js.value("success", false);
        const int64_t i64Now = js.value("now_ms", int64_t{0});
        std::string strDetail = stringOrEmpty(js, "detail");
        if (strDetail.size() > 512) {
            strDetail.resize(512);
        }
        if (strTaskId.empty() || strNodeId.empty() || i64Now <= 0) {
            return applyResult(false, "invalid_argument", "修复回报参数非法", Json::object());
        }
        const auto optExisting = m_meta->getTask(strTaskId);
        if (!optExisting.has_value() || optExisting->m_strKind != "repair") {
            return applyResult(true, "", "",
                               {{"recorded", false}, {"detail", "repair_task_unknown"}});
        }
        TaskRecord record = *optExisting;
        // - 只有当前租约持有者能回报：租约到期或被接管后的迟到回报必须拒绝（fencing）。
        if (record.m_strOwnerNode != strNodeId) {
            return applyResult(true, "", "",
                               {{"recorded", false}, {"detail", "repair_task_not_owner"},
                                {"state", taskStateName(record.m_eState)}});
        }
        if (record.m_eState == TaskState::kSucceeded) {
            // - 重复 DONE 幂等：不重复计数、不改写完成时间。
            return applyResult(true, "", "",
                               {{"recorded", true}, {"duplicate", true},
                                {"state", taskStateName(record.m_eState)}});
        }
        if (bSuccess) {
            record.m_eState = TaskState::kSucceeded;
            record.m_strLastError.clear();
            record.i64LeaseExpiresMs = 0;
        } else {
            ++record.m_nAttempts;
            record.m_strLastError = strDetail;
            record.i64LeaseExpiresMs = 0;
            record.m_strOwnerNode.clear();
            // - 超过上限只标记失败并保留现场，绝不删除任何副本。
            record.m_eState = record.m_nAttempts >= 3 ? TaskState::kFailed
                                                       : TaskState::kPending;
        }
        record.i64UpdatedAtMs = i64Now;
        if (!m_meta->putTask(record)) {
            return applyStorageFailureResult("修复任务落盘失败");
        }
        return applyResult(true, "", "",
                           {{"recorded", true}, {"state", taskStateName(record.m_eState)},
                            {"attempts", record.m_nAttempts}});
    }
    if (strOp == cmd::kPutConversion) {
        // - 转换任务创建与幂等记录同一 WriteBatch（见 applyPutConversion）。
        return applyPutConversion(js);
    }
    if (strOp == cmd::kAllocVersion) {
        return applyAllocVersion(js);
    }
    if (strOp == cmd::kPublishVersion) {
        return applyPublishVersion(js);
    }
    // - v2/v3 都检查工作区 raw 冻结；v3 在发布裁决内另按实际输入清单授权 carry。
    if (strOp == cmd::kPublishVersionV2 || strOp == cmd::kPublishVersionV3) {
        return applyPublishVersionV2(js);
    }
    if (strOp == cmd::kDeletePackageVersion) {
        return applyDeletePackageVersion(js);
    }
    if (strOp == cmd::kClaimConversion || strOp == cmd::kClaimConversionV2) {
        // 两个 op 共用同一裁决：v2 只是多带能力声明，能力复核在 apply 内完成。
        return applyClaimConversion(js);
    }
    if (strOp == cmd::kTransitionConversion) {
        return applyTransitionConversion(js);
    }
    if (strOp == cmd::kUpdateWebPasswordHash) {
        return applyUpdateWebPasswordHash(js);
    }
    if (strOp == cmd::kCreateWebUser) {
        return applyCreateWebUser(js);
    }
    if (strOp == cmd::kSetWebUserProject) {
        return applySetWebUserProject(js);
    }
    if (strOp == cmd::kCreateWebSession) {
        return applyCreateWebSession(js, u64Index);
    }
    if (strOp == cmd::kTouchWebSession) {
        return applyTouchWebSession(js);
    }
    if (strOp == cmd::kSelectWebProject) {
        return applySelectWebProject(js);
    }
    if (strOp == cmd::kSelectWebProjectV2) {
        return applySelectWebProjectV2(js);
    }
    if (strOp == cmd::kRenewWebCsrf) {
        return applyRenewWebCsrf(js);
    }
    if (strOp == cmd::kRevokeWebSession) {
        return applyRevokeWebSession(js);
    }
    if (strOp == cmd::kRecordLoginAttempt) {
        return applyRecordLoginAttempt(js);
    }
    if (strOp == cmd::kClearLoginAttempt) {
        return applyClearLoginAttempt(js);
    }
    if (strOp == cmd::kClearLoginState) {
        return applyClearLoginState(js);
    }
    if (strOp == cmd::kRecordWebLoginFailure) {
        return applyRecordWebLoginFailure(js);
    }
    if (strOp == cmd::kRecordWebLoginFailureV2) {
        return applyRecordWebLoginFailureV2(js);
    }
    if (strOp == cmd::kClearWebLoginFailures) {
        return applyClearWebLoginFailures(js);
    }
if (strOp == cmd::kDeleteLoginAttempt) {
        return applyDeleteLoginAttempt(js);
    }
    if (strOp == cmd::kDeleteIdempotency) {
        return applyDeleteIdempotency(js);
    }
    if (strOp == cmd::kDeleteWebSession) {
        return applyDeleteWebSession(js);
    }
    if (strOp == cmd::kPutAnnotationWorkspace) {
        return applyPutAnnotationWorkspace(js);
    }
    if (strOp == cmd::kPutAnnotationLabels) {
        return applyPutAnnotationLabels(js);
    }
    if (strOp == cmd::kPrepareAnnotation) {
        return applyPrepareAnnotation(js);
    }
    if (strOp == cmd::kPrepareAnnotationV2) {
        return applyPrepareAnnotationV2(js);
    }
    if (strOp == cmd::kRebindAnnotationPreviewV1) {
        return applyAnnotationRebindPreviewV1(js);
    }
    if (strOp == cmd::kClaimAnnotationEpisode) {
        return applyClaimAnnotationEpisode(js);
    }
    if (strOp == cmd::kRenewAnnotationLease) {
        return applyRenewAnnotationLease(js);
    }
    if (strOp == cmd::kReleaseAnnotationLease) {
        return applyReleaseAnnotationLease(js);
    }
    if (strOp == cmd::kPutAnnotationDraft) {
        return applyPutAnnotationDraft(js);
    }
    if (strOp == cmd::kPutAnnotationDraftAi) {
        return applyPutAnnotationDraftAi(js);
    }
    if (strOp == cmd::kAiAnnotationImportV1 ||
        strOp == cmd::kAiAnnotationImportProdV1) {
        return applyAiAnnotationImport(js);
    }
    if (strOp == cmd::kPutAnnotationReview) {
        return applyPutAnnotationReview(js);
    }
    if (strOp == cmd::kCreateQualityProjectConfig || strOp == cmd::kSetQualityProjectActivation) {
        return applyQualityProjectCommand(js);
    }
    if (strOp == cmd::kQcWorkerReadinessSetV1) {
        return applyQcWorkerReadinessEnrollment(js, u64Index);
    }
    if (strOp == cmd::kQcWorkerHeartbeatV1) {
        return applyQcWorkerReadinessHeartbeat(js, u64Index, u64EntryTerm);
    }
    if (strOp == cmd::kLineageMaintenanceV1 || strOp == cmd::kLineageQueryPurgeV2 ||
        strOp == cmd::kLineageProjectionV1 ||
        isLineageReportBlobCv47Command(strOp)) {
        // 把实际 apply 索引带入 cv24/cv26/46/47 维护命令，供分页/回收/复核排空/投影目标代/
        // 报告 Blob stage generation 的崩溃重放与 chunk 预约判定使用同一 authoritative 索引。
        Json jsWithIndex = js;
        jsWithIndex["apply_index"] = u64Index;
        return applyLineageCommand(jsWithIndex);
    }
    if (strOp == cmd::kLineageReviewDrain &&
        commandVersionOf(js) >= cmd::kStateConsistencyCommandVersion) {
        // cv26 复核排空必须使用 Raft 实际 apply 索引：同一索引重放不翻页。
        Json jsWithIndex = js;
        jsWithIndex["apply_index"] = u64Index;
        return applyLineageCommand(jsWithIndex);
    }
    if (strOp == cmd::kLineageAtomicOutboxActivateV1 ||
        strOp == cmd::kLineageAdmin || strOp == cmd::kLineageIngest ||
        strOp == cmd::kLineageImportCommit || strOp == cmd::kLineageConflictResolve ||
        strOp == cmd::kLineageRebuild || strOp == cmd::kLineageBackfillTask || strOp == cmd::kLineageOutboxAck || strOp == cmd::kLineageReviewDrain || strOp == cmd::kLineageImportState || strOp == cmd::kLineageImportTransition || strOp == cmd::kLineageQueryPublish ||
        strOp == cmd::kLineageQueryPurge) {
        return applyLineageCommand(js);
    }
    if (strOp == "quality_workflow") { Json jsCommand = js; jsCommand["apply_index"] = u64Index; return applyWorkflowRequest(jsCommand); }
    // 主动学习人工工作流（cv=14）、类型化结果（cv=15）与复采复核（cv=16）：权限、
    // CAS、证据守卫与占用复核都在 apply 内完成，Blob 读取与外部解析已由 Leader 在提交前完成。
    if (strOp == cmd::kActiveLearningV1 || strOp == cmd::kActiveLearningTypedResultV1 ||
        strOp == cmd::kActiveLearningRecollectionRecheckV1 ||
        strOp == cmd::kActiveLearningRecollectionCancelV1) {
        return applyActiveLearningCommand(js);
    }
    if (strOp == cmd::kActiveLearningProposalV1 ||
        strOp == cmd::kActiveLearningAnnotationProposalV1) {
        Json jsCommand = js;
        jsCommand["apply_index"] = u64Index;
        return applyActiveLearningCommand(jsCommand);
    }
    // 采集任务与执行单管理（cv=17）：权限、状态版本、执行单归属、固定 Episode 引用与
    // 证据守卫都在 apply 内复核；Blob 读取与外部解析已由 Leader 在提交前完成。
    if (strOp == cmd::kCollectionTaskV1) {
        return applyCollectionTaskCommand(js);
    }
    if (strOp == cmd::kCollectionTaskV2 ||
        strOp == cmd::kCollectionTaskRecollectionSettlementV1) {
        return applyCollectionTaskV2Command(js);
    }
    if (strOp == cmd::kCollectionTaskPlanV1) {
        return applyCollectionTaskPlanCommand(js);
    }
    if (strOp == cmd::kCollectionTaskAttributionV1) {
        return applyCollectionTaskAttributionCommand(js);
    }
    if (strOp == cmd::kCollectionTaskAttributionV2) {
        return applyCollectionTaskAttributionV2Command(js);
    }
    if (strOp == cmd::kCollectionTaskOrderReportV1) {
        return applyCollectionTaskOrderReportV1Command(js);
    }
    if (strOp == cmd::kCollectionTaskCompletionV1) {
        return applyCollectionTaskCompletionV1Command(js);
    }
    if (strOp == cmd::kSubmitAnnotationEpisode || strOp == "submit_annotation_episode_v2" ||
        strOp == cmd::kSubmitAnnotationEpisodeV3 || strOp == cmd::kSubmitAnnotationEpisodeAi) {
        return applySubmitAnnotationEpisode(js);
    }
    if (strOp == cmd::kDeleteTask) {
        if (!m_meta->deleteTask(stringOrEmpty(js, "task_id"))) {
            return applyStorageFailureResult("任务删除失败");
        }
        return "{}";
    }
    if (strOp == cmd::kDeleteChunk) {
        // GC：移除块元数据
        //
        // - 本地副本文件由发起方在提交后另经 RPC 删除。
        // - 与批量删除同一不变量（不得再有"删了元数据却没留下删除意图"的路径）：
        // 先落墓碑再删元数据。
        // - 本命令不携带时间戳（保持既有命令形状、apply 不读时钟），墓碑的 deleted_at_ms 记 0
        // 表示未知；回收判定不依赖它。
        const std::string strChunkId = stringOrEmpty(js, "chunk_id");
        // - chunk_id 即内容摘要：非法形状必然是伪造/损坏的命令。此前它会被当成"记录不存在"
        // 幂等成功，等于接受任意键删除元数据；按参数错误拒绝（不是落盘失败）。
        if (!isHexSha256(strChunkId)) {
            return applyResult(false, "invalid_request", "块 ID 非法", Json::object());
        }
        const auto optChunk = m_meta->getChunk(strChunkId);
        if (optChunk.has_value()) {
            // 墓碑 + 删记录 + 推进 max_gc 同一 WriteBatch（§5.7）
            //
            // - max_gc ← max(存量, 被删记录的generation)
            // - 只有删除真正发生才推进；预约判据据此拒绝"那一代已被回收"的迟到提交，而普通 alloc
            // 不再使在途预约失效。
            const Json jsGc = {{"chunk_id", strChunkId},
                               {"generation", optChunk->m_u64Generation},
                               {"replica_nodes", optChunk->m_vReplicaNodes},
                               {"deleted_at_ms", int64_t{0}}};
            if (!m_meta->deleteChunkLeavingTombstone(strChunkId, dumpJson(jsGc),
                                                     optChunk->m_u64Generation)) {
                return applyStorageFailureResult("块回收意图落盘失败");
            }
        } else {
            // - 记录不存在（已被回收）：幂等删除，仅清记录即可（无代际可推进）。
            if (!m_meta->deleteChunkRaw(strChunkId)) {
                return applyStorageFailureResult("块元数据删除失败");
            }
        }
        return "{}";
    }
    if (strOp == cmd::kDeleteChunks) {
        // GC 批量删除（5.3）：在 apply 内复核引用并核对命令携带的代际
        //
        // - 调用方在 apply 外取的引用快照与本次 apply
        // 之间可能发生"同内容重新上传并先提交对象/ChunkRef"，
        // 只按旧快照删会删掉活跃块的元数据与副本。
        // - 引用集合与代际都取自状态机自身的键（不经本机时钟/配置），因此本 apply 仍是确定的。
        // - 判定方式（裁决 + §4.1）：只信任"当前 schema
        // 与当前代次的完成证明"（chunkRefIndexV2Ready）才用点查`chunkref/<chunk_id>/`
        // 前缀（一次Seek，成本 O(命令携带的块数)、与仓库规模无关）；否则退化为权威引用全量复核。
        // - 旧 v1的 backfill_complete 不是完整性证据：它由"每轮从头扫描、遗漏独立引用/
        // 墓碑/会话来源"的旧审计置位，可能在被忽略的来源上留下缺口，点查会漏判引用、误删活块。
        // - schema 不匹配、回填中、审计失败一律走复核（必要时暂停删除）。
        const bool bIndexReady = m_meta->chunkRefIndexV2Ready();
        std::set<std::string> setReferenced;
        bool bRefCacheLoaded = false;
        bool bRefsOk = true;
        Json jsSkipped = Json::array();
        uint64_t u64Deleted = 0;
        std::vector<MetaState::RawWrite> vDeleteWrites;
        std::set<std::string> setDeleted;
        for (const auto &jsItem : js.value("chunks", Json::array())) {
            const std::string strChunkId = stringOrEmpty(jsItem, "chunk_id");
            if (!isHexSha256(strChunkId)) {
                continue;
            }
            bool bReferenced = false;
            if (bIndexReady) {
                // - 点查：该块是否仍有任何反向索引键（对象 owner 或会话分片 owner）。
                // - 读错误必须能与"不存在"区分；把读不到当当"无引用"会删活数据。
                bool bCheckOk = true;
                bReferenced = m_meta->hasKeyWithPrefixChecked(MetaState::cfChunkRefs(),
                                                              keyChunkRefPrefix(strChunkId),
                                                              &bCheckOk);
                if (!bCheckOk) {
                    bReferenced = true;  // 读不到：保守当作仍有引用（跳过本次删除）
                }
            } else {
                if (!bRefCacheLoaded) {
                    std::string strWhy;
                    bRefsOk = collectAuthoritativeChunkRefs(setReferenced, strWhy);
                    if (!bRefsOk) {
                        // - 读不到/解不开：绝不当"无引用"；本命令全部跳过（保留块，宁可漏删）。
                        logWarn("engine.chunkref_reference_scan_failed",
                                {{"node_id", m_config.m_strNodeId}, {"reason", strWhy}});
                        Metrics::instance().increment("sp_chunkref_reference_scan_failed_total");
                    }
                    bRefCacheLoaded = true;
                }
                if (!bRefsOk) {
                    jsSkipped.push_back(
                        {{"chunk_id", strChunkId}, {"reason", "reference_scan_failed"}});
                    continue;
                }
                bReferenced = setReferenced.count(strChunkId) != 0;
            }
            if (bReferenced) {
                jsSkipped.push_back({{"chunk_id", strChunkId}, {"reason", "referenced"}});
                continue;
            }
            if (setDeleted.count(strChunkId) != 0) continue;
            const auto optChunk = m_meta->getChunk(strChunkId);
            if (!optChunk.has_value()) {
                continue;  // 已被回收：幂等
            }
            if (optChunk->m_u64Generation != jsItem.value("generation", 0ULL)) {
                jsSkipped.push_back({{"chunk_id", strChunkId}, {"reason", "generation_mismatch"}});
                continue;
            }
            // - 删除意图（墓碑）、元数据删除与 max_gc 推进同一条 apply 的同一 WriteBatch
            // + §5.7：任一侧失败都不会出现"元数据没了、也没人记得要删哪些
            // 副本文件"的窗口；max_gc ← max(存量, 被删记录代际) 只在删除真正发生时推进，
            // 是有界重试/预约作废判据（reservation <= max_gc）的唯一依据。
            const Json jsGc = {{"chunk_id", strChunkId},
                               {"generation", optChunk->m_u64Generation},
                               {"replica_nodes", optChunk->m_vReplicaNodes},
                               {"deleted_at_ms", js.value("now_ms", int64_t{0})}};
            (void)m_meta->appendChunkDeleteWrites(strChunkId, dumpJson(jsGc),
                                                   optChunk->m_u64Generation, vDeleteWrites);
            setDeleted.insert(strChunkId);
            ++u64Deleted;
        }
        // - 整个命令同步落盘一次，避免 GC 批大小放大 fsync 延迟、饿死随后读写。
        // - 重复块的后续声明仍按已删除处理；墓碑、pending 保留与 max_gc 规则沿用旧命令。
        if (!vDeleteWrites.empty() && !m_meta->applyBatch(vDeleteWrites)) {
            return applyStorageFailureResult("块回收意图落盘失败");
        }
        return dumpJson({{"deleted", u64Deleted}, {"skipped", jsSkipped}});
    }
    if (strOp == cmd::kPurgeChunkGc) {
        // - 墓碑回收确认：全部副本的物理删除都确认后才清墓碑。
        const std::string strChunkId = stringOrEmpty(js, "chunk_id");
        std::vector<MetaState::RawWrite> vWrites;
        bool bDeleteTombstone = true;
        // 启用新协议后
        //
        // - 清墓碑前必须把该代际的删除意图写成同一批的 pending 任务：墓碑是唯一承载"要删哪一代、
        // 哪些副本"的载体，先清后补会丢掉它。
        // - 无法规范化（旧代/缺字段/坏副本集合）或同代矛盾时保留墓碑并告警，留给回填/审计。
        if (m_meta->chunkGcV2Enabled()) {
            if (const auto optTombstone = m_meta->getChunkGc(strChunkId);
                optTombstone.has_value()) {
                const ChunkGcRetention eRetention = m_meta->appendChunkGcPendingRetention(
                    strChunkId, *optTombstone, vWrites);
                bDeleteTombstone = eRetention == ChunkGcRetention::kRetained;
            }
        }
        if (bDeleteTombstone) {
            vWrites.push_back(MetaState::rawDelete(MetaState::cfChunks(),
                                                  std::string(kPrefixChunkGc) + strChunkId));
        }
        if (!vWrites.empty() && !m_meta->applyBatch(vWrites)) {
            return applyStorageFailureResult("块回收墓碑删除失败");
        }
        if (!m_meta->chunkGcV2Enabled()) {
            // - 标记未启用：结果形状逐字节保持历史语义（"{}"），调用方按"普通 JSON 成功"
            // 处理；只有启用后多出的 tombstone_deleted 才有意义。
            return "{}";
        }
        return applyResult(true, "ok", "", {{"tombstone_deleted", bDeleteTombstone}});
    }
    // - （cv=3）跨节点 GC：四条复制命令
    if (strOp == cmd::kEnableChunkGcV2) {
        return applyEnableChunkGcV2(js);
    }
    if (strOp == cmd::kDeleteChunksV2) {
        return applyDeleteChunksV2(js);
    }
    if (strOp == cmd::kBackfillChunkGcPending) {
        return applyBackfillChunkGcPending(js);
    }
    if (strOp == cmd::kCompleteChunkGcPending) {
        return applyCompleteChunkGcPending(js);
    }
    if (strOp == cmd::kDisposeChunkGcTombstone) {
        return applyDisposeChunkGcTombstone(js);
    }
    if (strOp == cmd::kPurgeObject) {
        // §4.1：safe_blob_gc 启用后
        //
        // - 迟到的旧 delete_object 不携带来源上下文，无法在 apply 内复核"该 Blob
        // 是否仍被其它版本引用"，一律保守跳过；不得保留可绕过新判据的无条件删除路径。
        // - 启用之前维持历史语义：
        // 重放启用边界之前的旧日志必须得到与旧二进制相同的结果（§3.5/§3.7）。
        if (m_meta->safeBlobGcEnabled()) {
            const std::string strObjectId = stringOrEmpty(js, "object_id");
            logWarn("engine.legacy_purge_object_skipped",
                    {{"node_id", m_config.m_strNodeId}, {"object_id", strObjectId}});
            return blobGcResult(kBlobGcSourceChanged, strObjectId,
                                "legacy_command_without_source");
        }
        // GC：移除已完成数据回收的墓碑对象记录
        //
        // - 与 delete_object 同为幂等删除：记录不存在（已被别的节点/上一轮回收）时必须成功，
        // 否则apply 停住。
        // - 同时删该对象的全部反向索引键 chunkref/<chunk>/o/<seg(obj)>/*，
        // 且与对象记录删除同一WriteBatch；否则"对象已删、索引残留"的崩溃窗口下，
        // 重放时对象已不存在、无从枚举块 id，残留索引会让这些块永不可回收（泄漏方向）。
        // - 块 id 取自删除前的对象记录（确定性）。
        // - 索引未启用时无索引键可删（空写集）。
        const std::string strObjectId = stringOrEmpty(js, "object_id");
        const auto optObject = m_meta->getObject(strObjectId);
        std::vector<MetaState::RawWrite> vWrites;
        vWrites.push_back(MetaState::rawDelete(MetaState::cfMeta(), keyObject(strObjectId)));
        vWrites.push_back(MetaState::rawDelete(MetaState::cfMeta(),
                                               MetaState::keyBlobOwner(strObjectId)));
        if (optObject.has_value()) {
            const auto vDeletes = objectChunkRefIndexDeletes(*optObject);
            vWrites.insert(vWrites.end(), vDeletes.begin(), vDeletes.end());
        }
        if (!m_meta->applyBatch(vWrites)) {
            return applyStorageFailureResult("对象记录删除失败");
        }
        return "{}";
    }
    if (strOp == cmd::kEnableSafeBlobGc) {
        return applyEnableSafeBlobGc(js);
    }
    if (strOp == cmd::kEnableConversionCancelResolution) {
        return applyEnableConversionCancelResolution(js);
    }
    if (strOp == cmd::kDeleteObjectIfUnreferenced) {
        return applyBlobGcCommand(js, false);
    }
    if (strOp == cmd::kPurgeObjectIfUnreferenced) {
        return applyBlobGcCommand(js, true);
    }
    if (strOp == cmd::kSetChunkRefIndexEnabled) {
        return applySetChunkRefIndexEnabled(js);
    }
    if (strOp == cmd::kRepairChunkRefs) {
        return applyRepairChunkRefs(js);
    }
    // - cv=3：索引 schema v2 的启用 / 代次补偿写 / 代次完成标记。三条命令与
    // minimumCommandVersionForOp 的登记同批提交（登记了却没有 apply 分支等于在日志里埋雷）。
    if (strOp == cmd::kEnableChunkRefIndexV2) {
        return applyEnableChunkRefIndexV2(js);
    }
    if (strOp == cmd::kRepairChunkRefsV2) {
        return applyRepairChunkRefsV2(js);
    }
    if (strOp == cmd::kCompleteChunkRefBackfillV2) {
        return applyCompleteChunkRefBackfillV2(js);
    }
    if (strOp == cmd::kPutNode) {
        NodeRecord record;
        record.m_strNodeId = stringOrEmpty(js, "node_id");
        record.m_strEndpoint = stringOrEmpty(js, "endpoint");
        record.m_strState = js.value("state", "ACTIVE");
        record.m_bVoter = js.value("voter", 1) != 0;
        if (!m_meta->putNode(record)) {
            return applyStorageFailureResult("节点记录落盘失败");
        }
        return "{}";
    }
    // 管理记录保留期回收（cv=3
    //
    // - 内部维护命令，不带管理信封）：它们删除 adminop/ 去重记录与 admin_audit/ 审计记录，
    // 但自己不写这两族（留痕写独立族），因此不经过 applyAdminCommand的权限复核/去重/审计路径。
    if (strOp == cmd::kReclaimAdminOp) {
        return applyReclaimAdminOp(u64Index, js);
    }
    if (strOp == cmd::kPruneAdminAudit) {
        return applyPruneAdminAudit(u64Index, js);
    }
    // AI 官方端点配置（cv27）：独立 apply 分支，管理员会话与幂等均在分支内复核；
    // 不经过共用管理命令层的 adminop/audit 族，配置与幂等记录同批写入。
    if (strOp == cmd::kAiConfigSetV1) {
        return applyAiConfigSetV1(js);
    }
    if (strOp == cmd::kAiConfigSetV2) {
        return applyAiConfigSetV2(js);
    }
    if (strOp == cmd::kAiConfigSetV3) {
        return applyAiConfigSetV3(js);
    }
    if (strOp == cmd::kAiFeatureSetV1) {
        return applyAiFeatureSetV1(js);
    }
    if (strOp == cmd::kAiWorkerRegisterV1) {
        return applyAiWorkerRegisterV1(js);
    }
    if (strOp == cmd::kAiWorkerUpdateV1) {
        return applyAiWorkerUpdateV1(js);
    }
    if (strOp == cmd::kAiProjectActivationSetV1 ||
        strOp == cmd::kAiProjectActivationSetQcV1 ||
        strOp == cmd::kAiProjectActivationSetQcEpisodeV1 ||
        strOp == cmd::kAiProjectActivationSetQcSyncEpisodeV1) {
        return applyAiProjectActivationSetV1(js);
    }
    if (strOp == cmd::kAiProjectActivationDisableV1 ||
        strOp == cmd::kAiProjectActivationDisableQcV1 ||
        strOp == cmd::kAiProjectActivationDisableQcEpisodeV1 ||
        strOp == cmd::kAiProjectActivationDisableQcSyncEpisodeV1) {
        return applyAiProjectActivationDisableV1(js);
    }
    if (strOp == cmd::kAiWorkerCredentialIssueV1 ||
        strOp == cmd::kAiWorkerCredentialIssueQcV1 ||
        strOp == cmd::kAiWorkerCredentialIssueQcEpisodeV1 ||
        strOp == cmd::kAiWorkerCredentialIssueQcSyncEpisodeV1) {
        return applyAiWorkerCredentialIssueV1(js);
    }
    if (strOp == cmd::kAiWorkerCredentialRevokeV1) {
        return applyAiWorkerCredentialRevokeV1(js);
    }
    if (strOp == cmd::kAiTaskCreateV1 || strOp == cmd::kAiTaskCreateV2 ||
        strOp == cmd::kAiTaskCreateProductionV1 ||
        strOp == cmd::kAiTaskCreateQcV1 ||
        strOp == cmd::kAiTaskCreateQcEpisodeV1 ||
        strOp == cmd::kAiTaskCreateQcSyncEpisodeV1) {
        return applyAiTaskCreateV1(js);
    }
    if (strOp == cmd::kAiTaskClaimV1) {
        return applyAiTaskClaimV1(js);
    }
    if (strOp == cmd::kAiWindowBeginCallV1) {
        return applyAiWindowBeginCallV1(js);
    }
    if (strOp == cmd::kAiWindowResultV1) {
        return applyAiWindowResultV1(js);
    }
    if (strOp == cmd::kAiTaskExpireV1) {
        return applyAiTaskExpireV1(js);
    }
    // - 共用管理命令层（cv=2）：新命令与三条复用业务写入的管理
    // 封装统一经 applyAdminCommand 完成权限复核、adminop/ 去重与 admin_audit/ 审计。
    if (strOp == cmd::kCreateProject || strOp == cmd::kRevokeToken ||
        strOp == cmd::kRevokeAllTokens || strOp == cmd::kSetWebUserDisabled ||
        strOp == cmd::kRevokeUserSessions || strOp == cmd::kRevokeUserProject ||
        strOp == cmd::kAdminCreateWebUser || strOp == cmd::kAdminSetWebUserProject ||
        strOp == cmd::kAdminPutToken ||
        // §4「已决」+ §5.3：复制功能标记的管理命令层启用入口
        //
        // - 它们与无信封的 enable_safe_blob_gc / set_chunkref_index_enabled
        // 分开正是为了只在这里经过权限复核、去重与审计；标记写入与审计记录同批落盘。
        strOp == cmd::kAdminEnableSafeBlobGc || strOp == cmd::kAdminEnableChunkRefIndex ||
        strOp == cmd::kAdminEnableConversionCancelResolution ||
        strOp == cmd::kAdminEnableResumableUploadAssembly ||
        // - §9 第 8 条：admin_result_v1 复制边界命令；登记表与 apply 分支同批提交
        // （登记了却没有 apply 分支等于在日志里埋雷）。
        strOp == cmd::kEnableAdminResultV1 ||
        // §7.1：credential_order_v1 复制边界的两条启用命令
        //
        // - 离线引导/队列与在线管理走同一个 apply 分支（标记、去重、审计同批落盘），因此两条 op
        // 都必须在这里进入共用管理命令层。
        strOp == cmd::kEnableCredentialOrderV1 ||
        strOp == cmd::kAdminEnableCredentialOrderV1) {
        return applyAdminCommand(u64Index, js);
    }
    // - 链尾兜底（§5.8.3）：未知 op。旧实现无条件 `return "{}"` 把它当成功空操作
    // - 这正是滚动升级分叉的根因（新命令在旧节点静默跳过、lastApplied 仍前进）。
    // - 改为 fail-stop（noop 已在入口显式豁免，不会走到这里）。
    return haltApply(strOp, u64Index);
}

// fail-stop 落点：置 halt 标记与诊断信息、置指标、写 WARN 日志
//
// - 返回结构化失败结果。
// - applyCommandChecked 见 apply_halted 即抛异常，Raft 层不推进 lastApplied；applyCommitted
// 随后短路，节点降级为只读+告警（不退出、不清数据）。
std::string DistributedEngine::haltApply(const std::string &strOp, uint64_t u64Index) {
    {
        std::lock_guard<std::mutex> lkGuard(m_mtxApplyHalt);
        // - 只记首个致停命令：后续重放同一日志不再重复记录/刷指标。
        if (!m_bApplyHalted.load()) {
            m_strApplyHaltedOp = strOp;
            m_u64ApplyHaltedIndex = u64Index;
        }
    }
    m_bApplyHalted.store(true);
    // - 同步置位 Raft 层的短路标记：applyCommitted 直接返回 false，杜绝"引擎已 halt 但
    // Raft 层仍尝试推进 lastApplied 并反复重放同一条"（§5.8.3 第 1 步）。
    if (m_raft != nullptr) {
        m_raft->markApplyHalted();
    }
    // - sp_apply_halted 是持续 gauge（对齐 sp_failpoints_enabled 惯例）：node-3 静默跳过
    // 命令的窗口从此有指标可查，编排器与告警均可发现。
    Metrics::instance().setGauge("sp_apply_halted", 1);
    logWarn("engine.apply_halted",
            {{"node_id", m_config.m_strNodeId},
             {"op", strOp},
             {"index", u64Index},
             {"supported_command_version", cmd::kCurrentCommandVersion}});
    Json jsResult = {{"apply_halted", true}};
    if (!strOp.empty()) {
        jsResult["op"] = strOp;
    }
    return dumpJson(jsResult);
}

std::string DistributedEngine::applyHaltedOp() const {
    std::lock_guard<std::mutex> lkGuard(m_mtxApplyHalt);
    return m_strApplyHaltedOp;
}

uint64_t DistributedEngine::applyHaltedIndex() const {
    std::lock_guard<std::mutex> lkGuard(m_mtxApplyHalt);
    return m_u64ApplyHaltedIndex;
}

std::string DistributedEngine::applyCommandChecked(uint64_t u64Index,
                                                   const std::string &strCommand) {
    // 单一口径：无任期调用点委托带任期重载（任期 0 = 该命令不使用日志项任期），
    // 避免两处维护结构化失败判定。
    return applyCommandChecked(u64Index, strCommand, 0);
}

std::string DistributedEngine::applyCommandChecked(uint64_t u64Index,
                                                   const std::string &strCommand,
                                                   uint64_t u64EntryTerm) {
    std::string strResult = applyCommand(u64Index, strCommand, u64EntryTerm);
    // 落盘失败的失败结果不是业务裁决
    //
    // - 而是本节点无法推进状态机。
    // - 转为异常让 Raft 层不提交 lastApplied（下次重放同一条），杜绝"索引前进但状态丢失"。
    // - 判定依据是结构化字段 storage_failure / apply_halted，不再对结果字符串做子串匹配：
    // 子串匹配无法区分"落盘失败"与"业务条件恰好带database_unavailable 字样"，
    // 也随结果文案改动而静默失效。
    // - apply_halted（§5.8）走同一通道；fail-stop 语义要求 Raft 层不推进 lastApplied，
    // 与落盘失败在这一点上完全一致。
    // - 业务失败（not_found / invalid_state / 幂等删除的"记录不存在"等）一律返回成功形状，
    // 绝不进入这里。
    Json jsResult;
    try {
        jsResult = parseJsonStrict(strResult, "apply result");
    } catch (const std::exception &) {
        return strResult;  // 非 JSON（旧式命令的普通结果）：按业务结果返回
    }
    if (jsResult.is_object() && jsResult.value("storage_failure", false)) {
        throw std::runtime_error("状态机落盘失败，停止推进 apply");
    }
    if (jsResult.is_object() && jsResult.value("apply_halted", false)) {
        throw std::runtime_error("状态机因未知命令停止推进 apply");
    }
    return strResult;
}

std::string DistributedEngine::applyCommittedActivationChecked(
    uint64_t u64Index, const std::string &strCommand,
    const RaftLog::HistoricalApplyEvidence *pEvidence) {
    // 形状嗅探：只有 op 精确等于激活 op 才进入专用路径。解析失败、非对象或非激活 op 一律
    // 原样委托既有包装，保留 noop、旧命令与非激活命令的现有语义。
    bool bActivationShape = false;
    try {
        const Json jsCommand = parseJsonStrict(strCommand, "engine command");
        bActivationShape =
            jsCommand.is_object() && stringOrEmpty(jsCommand, "op") == lineage_cv13::kActivationOp;
    } catch (const std::exception &) {
        bActivationShape = false;
    }
    if (!bActivationShape) {
        return applyCommandChecked(u64Index, strCommand);
    }
    // 确定性停用：先 haltApply（首个致停命令仍由其记录）再抛异常；Raft 只凭异常阻止检查点。
    const auto fnHalt = [&](const char *szReason) -> std::string {
        haltApply(lineage_cv13::kActivationOp, u64Index);
        throw std::runtime_error(std::string("activation apply halted: ") + szReason);
    };
    // 已停用或状态机缺失：失败关闭，不接受任何证明。
    if (m_bApplyHalted.load() || m_meta == nullptr) {
        return fnHalt("apply_unavailable");
    }
    // Stage A：严格解码 + 规范再编码逐字节相同。合法但非规范的激活命令同样停用、不落证明。
    const std::optional<lineage_cv13::ActivationPayload> optPayload =
        lineage_cv13::decodeActivationPayload(strCommand);
    if (!optPayload.has_value()) {
        return fnHalt("activation_payload_invalid");
    }
    const std::optional<std::string> optCanonical =
        lineage_cv13::encodeActivationPayload(*optPayload);
    if (!optCanonical.has_value() || *optCanonical != strCommand) {
        return fnHalt("activation_payload_noncanonical");
    }
    // 证据必须来自实际提交路径，并与本次条目索引/任期/原始载荷逐项一致。
    if (pEvidence == nullptr) {
        return fnHalt("activation_evidence_missing");
    }
    const RaftLog::HistoricalApplyEvidence &evidence = *pEvidence;
    if (evidence.m_entry.m_u64Index != u64Index) {
        return fnHalt("activation_evidence_index_mismatch");
    }
    if (evidence.m_entry.m_u64Term == 0) {
        return fnHalt("activation_evidence_term_invalid");
    }
    if (evidence.m_context.m_u64EntryIndex != u64Index ||
        evidence.m_context.m_u64EntryTerm != evidence.m_entry.m_u64Term) {
        return fnHalt("activation_evidence_context_mismatch");
    }
    if (evidence.m_entry.m_strPayload != strCommand) {
        return fnHalt("activation_evidence_payload_mismatch");
    }
    // 前置配置必须是明确播种、已提交且严格早于本条目。
    const RaftConfState &predecessor = evidence.m_context.m_predecessorConf;
    if (!predecessor.m_bSeeded || predecessor.m_u64ConfIndex == 0 ||
        predecessor.m_u64ConfIndex != predecessor.m_u64CommittedIndex ||
        predecessor.m_u64ConfIndex >= u64Index) {
        return fnHalt("activation_evidence_predecessor_invalid");
    }
    // 角色集合与 conf_index 的匹配、成对键原子落盘与重放/冲突裁决全部由既有 B1.3 写入方
    // 权威执行；本方法不重复语义，也不单独写命令版本水位。
    switch (m_meta->persistFirstActivationForTest(strCommand, evidence.m_context)) {
        case MetaState::ActivationFixtureResult::kStored:
        case MetaState::ActivationFixtureResult::kReplayed:
            return "{}";  // 正常成功；kReplayed 不额外重写证明或水位
        case MetaState::ActivationFixtureResult::kConflict:
            return fnHalt("activation_pair_conflict");
        case MetaState::ActivationFixtureResult::kInvalid:
            return fnHalt("activation_pair_invalid");
        case MetaState::ActivationFixtureResult::kStorageFailure:
            // 可重试：本节点未落盘，不推进 lastApplied，但不停用状态机。
            throw std::runtime_error("激活成对落盘失败，重试 apply");
    }
    return fnHalt("activation_unknown_outcome");
}
}  // namespace engine
}  // namespace sp
