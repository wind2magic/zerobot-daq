#pragma once

/**
 * @file command.h
 * @brief Raft 日志条目的命令编解码。
 *
 * 每条命令是一个 JSON 对象 {"op": "...", ...}，apply 在状态机上确定性执行。协议见
 * `docs/store-design.md` §3。
 *
 * 约束：
 *   - 命令是唯一的写入途径：本地文件状态不能单独改变对象可见性。
 *   - 未知 op 必须 fail-stop；noop 是唯一豁免（见 kNoop）。
 *   - 命令携带的判定输入（时间戳、边界、预期值）由 Leader 提供，apply 不读时钟、不读本机
 *     配置、不取随机数。
 */

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "common/jsonutil.h"
#include "engine/types.h"

namespace sp {
namespace engine {
namespace cmd {

// ---- 命令版本与滚动升级 ----
// 每条命令 JSON 带 "cv"（command version）字段，标识该命令所属的命令集版本。
//
// - 载体选 JSON 字段而非 proto 或握手：命令的存活周期跨越日志与快照两种载体，JSON 天然
//   随日志走、随命令塑造的状态走；proto 字段只覆盖 RPC 一跳，握手不覆盖重启后从日志重放
//   的场景（§5.8.4）。
// - kCurrentCommandVersion 是本节点二进制可理解的最高命令版本（§5.9.2），不是"给所有命令
//   统一注入的版本"。编码器按操作查 minimumCommandVersionForOp 只注入该操作的最低所需
//   版本，因此抬高本常量不会把旧业务命令一起标高，混跑门控也不会误挡全部写入
//   （§5.8.4/§5.9.2 点名的风险）。
// - 本常量只用于两处能力判定：apply 侧拒绝 cv 高于本值的命令（fail-stop），以及
//   Membership 上报本节点支持的最高版本。登记表不得引用它（见下）。
//
// 26 = 状态一致性评审整改族（Raft 锁定追加守卫、反馈旧包接管的确定性解释等）的固定复制
// 边界。独立字面量：Raft 锁定追加守卫与该族各显式兼容分支共用同一版本，不随未来最高支持
// 版本漂移。登记表仍按各 op 的历史最低版本登记（反馈接管保持 25），新编码方显式写 26。
inline constexpr uint64_t kStateConsistencyCommandVersion = 26;
// 27 = OpenAI 官方端点配置写入（`ai_config_set_v1`）的固定复制边界。
// - 独立字面量：只允许全体已提交 voter+learner 明确支持 27 时提交；旧节点重放该 op 因
//   cv 高于其最高支持版本 fail-stop，而不是把配置写入当未知命令静默跳过。
// - 12/13 仍保持休眠；26 及以下的历史 op 最低版本不变。
inline constexpr uint64_t kAiOpenAiCommandVersion = 27;
// 28 = AI 能力开关与 AI Worker 登记，以及带显式 protocol/output_mode 的配置写入
// （`ai_feature_set_v1` / `ai_worker_register_v1` / `ai_worker_update_v1` /
// `ai_config_set_v2`）的固定复制边界。
// - 独立字面量，不复用 cv27：cv27 的既有命令体（尤其是 `ai_config_set_v1` 的五个字段与
//   "仅 openai_response"语义）是已落盘历史，不得原地扩展解释。新 op/新字段一律走 cv28，
//   旧二进制重放这些命令因 cv 高于其最高支持版本 fail-stop 而不是静默跳过。
// - 26/27 的历史 op 最低版本不变；`kAiOpenAiCommandVersion` 仍固定为 27。
inline constexpr uint64_t kAiControlCommandVersion = 28;
// 29 = 隔离执行的任务创建（携带服务端冻结描述符）的固定复制边界；cv27/28 字节语义不变。
inline constexpr uint64_t kAiFrozenTaskCommandVersion = 29;
// 30 = AI 候选写入标注草稿的“来源”固定复制边界（`ai_annotation_import_v1`）。
//
// - 只追加：在单次 apply 内把服务端已持久化成功结果中的候选规范化为草稿事件，并同批写入
//   草稿级 ai_sources 侧记录；旧 cv1/7/10/26 的草稿/提交命令语义保持不变。
// - 独立字面量：全体 voter+learner 明确支持 30 才允许提交；旧节点重放该 op 因 cv 高于其
//   最高支持版本 fail-stop，而不是把来源写入当未知命令静默跳过。
// - cv27..29 的 AI op 最低版本不变；`kAiFrozenTaskCommandVersion` 仍固定为 29。
inline constexpr uint64_t kAiAnnotationProvenanceCommandVersion = 30;
// 31 = 带来源的草稿保存（`put_annotation_draft_ai`）的固定复制边界。
//
// - 只对已持久化 ai_sources 的草稿启用：服务端用纯对账器维护 ATTACHED/REMOVED、人工
//   编辑理由与 review_required，客户端不能自带 ai_sources。
// - 独立字面量：全体 voter+learner 明确支持 31 才允许提交；cv30 的来源导入语义不变，
//   旧 cv1/7 草稿命令也不得被解释成本命令。
inline constexpr uint64_t kAiAnnotationDraftCommandVersion = 31;
// 32 = 带来源的正式提交（`submit_annotation_episode_ai`）的固定复制边界。
//
// - 复用既有发布/Manifest/流转/规则 QC/幂等事务，只额外在同一个 WriteBatch 追加来源
//   采纳事实；不改变 cv7/10 提交语义，也不读取短生命周期 AI 任务。
// - 独立字面量：全体 voter+learner 明确支持 32 才允许提交。
inline constexpr uint64_t kAiAnnotationSubmitCommandVersion = 32;
// 33 = 生产单项目 AI 激活与专用 Worker 凭据签发的固定复制边界。
//
// - 只接受精确 cv33：项目激活写入/撤销、专用凭据签发/撤销、生产任务创建与生产来源导入；
//   管理写要求在线管理员授权上下文，任务/导入由各自 apply 复核 production_activation。
// - 激活记录材料变化必须使用严格更大的 authorization generation；同代际只允许等价
//   attestation 刷新或撤销。凭据命令只携带 SHA-256 摘要，明文令牌绝不进入 Raft/存储。
inline constexpr uint64_t kAiProductionCommandVersion = 33;
// 34 = 配置元数据扩展（`ai_config_set_v3`）的固定复制边界。
//
// - 只在配置写入显式携带 reasoning_effort / context_window_tokens /
//   max_output_window_tokens 时使用；省略这些字段的旧配置写入仍走 cv28
//   `ai_config_set_v2`，其字节语义保持不变。
// - 独立字面量：全体 voter+learner 明确支持 34 才允许提交；旧节点重放该 op 因 cv 高于其
//   最高支持版本 fail-stop，而不是把新字段当未知字段静默忽略。
inline constexpr uint64_t kAiConfigMetadataCommandVersion = 34;
// 35 = 独立 AI QC 项目激活与生产 QC 任务执行的固定复制边界。
//
// - 只接受精确 cv35：`ai_project_activation_set_qc_v1` / `ai_project_activation_disable_qc_v1`
//   独立键族与 `profile.kind=qc`；`ai_task_create_qc_v1` 以及 QC 执行共享 op 的 cv35 分支。
// - 标注 cv33 的 op/字节语义不变；QC 记录不可当作标注记录，反之亦然。
// - 独立字面量：全体 voter+learner 明确支持 35 才允许提交；旧节点重放 fail-stop。
inline constexpr uint64_t kAiQcActivationCommandVersion = 35;
// 36 = 整段 Episode QC 的固定复制边界（显式 opt-in，最多 20 秒，冻结全部标注）。
//
// - 独立 op：`ai_project_activation_set_qc_episode_v1` /
//   `ai_project_activation_disable_qc_episode_v1` / `ai_task_create_qc_episode_v1`。
// - cv35 短窗策略（≤5 秒/≤3 段）字节语义不变；cv36 只用于 `window_us>5s` 的整段策略。
// - 独立字面量：全体 voter+learner 明确支持 36 才允许提交；旧节点重放 fail-stop。
inline constexpr uint64_t kAiQcEpisodeCommandVersion = 36;
// 37 = 三路同步整段 QC 的固定复制边界（显式 opt-in，最多 20 秒、恰好 3 路相机）。
//
// - 独立 op：`ai_project_activation_set_qc_sync_episode_v1` /
//   `ai_project_activation_disable_qc_sync_episode_v1` /
//   `ai_task_create_qc_sync_episode_v1` / `ai_worker_credential_issue_qc_sync_episode_v1`。
// - 激活记录用 `camera_keys`（恰好 3 个互不相同的 feature 名）取代 `camera`；旧 cv35/36
//   记录与策略摘要逐字不变，不能由它们隐式放大成同步 scope。
// - 独立字面量：全体 voter+learner 明确支持 37 才允许提交；旧节点重放 fail-stop。
inline constexpr uint64_t kAiQcSyncEpisodeCommandVersion = 37;
// 38 = 标注工作区预览重绑（`rebind_annotation_preview_v1`）的固定复制边界。
//
// - 只用于本地诊断/维护场景：把已 READY 的工作区从旧预览版本切换到同包的下一个
//   PUBLISHED 版本，不改标注、审核、质量记录，也不删除任何历史预览版本。
// - 只接受精确 cv38；旧节点重放该 op 时因 cv 高于其最高支持版本 fail-stop，而不会把
//   工作区预览身份当成未知字段静默忽略。
// - 独立字面量：最高支持版本漂移不得抬高它；cv37 及更早命令的字节语义不变。
inline constexpr uint64_t kAnnotationRebindPreviewCommandVersion = 38;
// 39 = 会话项目切换的确定性存在性复核（`select_web_project_v2`）。
//
// - 旧 `select_web_project` 保持 cv=1 与既有 apply 语义（历史日志/混合版本逐字节重放）。
// - 新 op 在 apply 内基于复制状态（project/<seg>）复核项目存在；不存在统一 not_found，
//   不读本机配置、不读本机时钟。
// - 独立字面量 39：只有全体成员明确支持 39 才允许提交；旧二进制重放该 op 时先因 cv
//   高于其最高支持版本 fail-stop，而不会把旧 op 名当成同一条命令静默接受。
inline constexpr uint64_t kSelectWebProjectV2CommandVersion = 39;
// 40 = 训练冻结的逐集来源唯一性（`quality_workflow` 的 `snapshot-freeze` 操作）。
//
// - 复用历史 op `quality_workflow`（最低版本仍为 cv=7），由 storage lane 的编码器在
//   `snapshot-freeze` 写请求上显式写 cv40；其它 quality_workflow 写请求仍用 cv10。
// - 独立字面量 40：只有全体成员明确支持 40 才允许提交；旧节点重放该命令时因 cv 高于
//   其最高支持版本 fail-stop，不会把唯一来源判定当成旧语义静默接受。
// - apply 侧只接受 `quality_workflow` + `operation=snapshot-freeze` 的结构；低 cv 历史
//   quality_workflow 命令仍按各自历史语义重放。
inline constexpr uint64_t kTrainingFreezeUniqueSourceCommandVersion = 40;
// 41 = 固定复采提案承接与确认，同批写入任务 × 场景承诺。此版本只接受复采建议，
// 历史 cv41 复采命令的重放语义与绑定形状保持逐字节不变。
inline constexpr uint64_t kActiveLearningProposalCommandVersion = 41;
// 42 = 定向复采取消、缺额结项与额度结算。
inline constexpr uint64_t kRecollectionSettlementCommandVersion = 42;
// 43 = 固定待标注提案承接与确认。只承接 annotate_existing 建议，独立 op/版本；
// 不得把 cv41 的复采语义扩展到待标注，也不得让 cv43 执行复采入账。
inline constexpr uint64_t kActiveLearningAnnotationProposalCommandVersion = 43;
// 44 = 自动 Placement（P3）的固定复制边界。三条独立 op：
//   - placement_auto_begin：IDLE/COMPLETE -> PLANNING，持久化 prior 状态/节点与目标；
//   - placement_auto_start：PLANNING -> RUNNING，推进 epoch 并持久化自动标记与生效带宽；
//   - placement_auto_abort：PLANNING -> prior IDLE/COMPLETE，恢复原活动节点。
// 独立字面量：只有全体成员明确支持 44 才允许提交；旧 cv43 二进制重放这些 op 时因
// cv 高于其最高支持版本 fail-stop，而不是把自动迁移当成旧的手动迁移静默接受。
inline constexpr uint64_t kPlacementAutoCommandVersion = 44;
// 45 = 全局单调 atomic_outbox 激活边界。独立 op：
//   - lineage_atomic_outbox_activate_v1：一次性激活全局 marker；必须 atomic_outbox=true。
// 旧 cv44 二进制重放该 op 时因 cv 高于其最高支持版本 fail-stop；普通 lineage_admin 仍
// 保持 cv=11，不能用 cv45 的 lineage_admin 绕过激活语义。
inline constexpr uint64_t kAtomicOutboxCommandVersion = 45;
// 46 = 血缘投影（CV46）独立命令族 `lineage_projection_v1` 的固定复制边界。
// 只有全体成员明确支持 46 才允许提交 begin/page/finish/retire；旧 cv45 二进制重放该 op
// 时因 cv 高于其最高支持版本 fail-stop，不会把投影切换当成旧维护命令静默接受。
inline constexpr uint64_t kLineageProjectionCommandVersion = 46;
// 47 = Phase A report Blob 独立命令族（`lineage_report_blob_*`）的固定复制边界。
// 只有全体已提交 voter+learner 明确支持 47 才允许激活 gate 或提交 stage/commit/publish/
// purge；旧 cv46 二进制重放这些 op 时因 cv 高于其最高支持版本 fail-stop，而不是把新的
// 写前 hold/typed owner 语义当成历史 query publish/purge 静默接受。常量固定为 47，不随
// 未来最高版本漂移。
inline constexpr uint64_t kLineageReportBlobCommandVersion = 47;
// 48 = QC Worker readiness 登记与心跳的固定复制边界。两个独立 op：
//   - set_qc_worker_readiness_v1：管理员登记/停用 + generation CAS；
//   - qc_worker_heartbeat_v1：Program Bearer 心跳，Leader-only、30s 节奏。
inline constexpr uint64_t kQcWorkerReadinessCommandVersion = 48;
// 49 = 复采结项与取消闭环语义收紧的固定复制边界：
//   - 普通结项对带 recollection_allocation 的任务强制执行单安全结清校验；
//   - completed/cancelled 任务允许 cancel-request / cancel-confirm 补齐停单回执；
//   - active_learning/collection_task 范围检查纳入已结项/已取消任务的未结清执行单。
// 旧 cv<=48 命令保持原字节重放语义不变（历史 Raft 日志重放与旧节点结果一致）。
inline constexpr uint64_t kRecollectionStrictCloseCommandVersion = 49;
inline constexpr uint64_t kCurrentCommandVersion =
    kRecollectionStrictCloseCommandVersion;
// 块记录与上传分片引用原子登记；旧成员必须先升级，不能忽略新字段继续施加。
inline constexpr uint64_t kUploadPartAtomicCommandVersion = 8;
// 基线版本：无 cv 字段的存量日志按此处理。
//
// - 全部现有业务 op 都在 cv=1 集合内，因此升级后的集群重放全部历史日志不会 halt
//   （§5.8.4 的关键不变量）。
// - 旧二进制与 proto3 默认的版本上报值（0）也归一到基线：每个二进制至少支持 cv=1，这是
//   "未上报按最低处理"的安全下界（默认禁新命令，fail-closed）。
inline constexpr uint64_t kCommandVersionBaseline = 1;
// noop 是唯一合法的"未知 op 成功"例外（becomeLeader 追加，见 raftnode_internal.h 的
// kStrNoopCommand），fail-stop 必须显式豁免它。豁免清单只有这一个成员（§5.8.3）。
inline constexpr char kNoop[] = "noop";

// 命令集版本的字面登记值（§3.1 第 1 条）。这些常量各自固定，不随 kCurrentCommandVersion
// 一起抬高：否则把二进制最高版本从 2 提到 3 会把全部历史管理/索引命令也抬到 3，混跑门控
// （对端只上报 2）随即误挡旧命令。
//
//   - 2 = 既有管理/索引 op（cv=2 命令集，自 v2.x 起发布）。
//   - 3 = cv=3 新增 op（safe_blob_gc 启用与在 apply 内裁决引用的删除、回收命令）。
inline constexpr uint64_t kAdminIndexCommandVersion = 2;
inline constexpr uint64_t kBlobGcCommandVersion = 3;
// 修复任务命令固定为 cv=3，不随 kCurrentCommandVersion 漂移。
inline constexpr uint64_t kRepairTaskCommandVersion = 3;
// 3 = conversion_cancel_resolution 的启用命令。与上面各常量一样是独立字面量：只为把
// "cv=3 新增 op 固定为 3"写死，不随最高支持版本漂移。
inline constexpr uint64_t kCancelResolutionCommandVersion = 3;
// 索引 schema v2 与回填代次命令同属 cv=3 协议族，但单独命名：delete_chunks_v2 复用 cv=3
// 基础而各带功能标记，混用一个常量会让"某个 cv=3 特性的启用"看起来像另一个特性的边界。
//
// 值必须是与 kBlobGcCommandVersion 相同的字面 3（§3.1：同一 cv 只有一份完整协议规格）；
// 保持字面量以免随最高版本常量漂移。
inline constexpr uint64_t kChunkRefIndexV2CommandVersion = 3;
// 3 = admin_result_v1 启用命令（§9 第 8 条）。同样是独立字面量：只为把这一条复制边界命令
// 固定成 cv=3，不随 kCurrentCommandVersion 漂移。最高支持版本升高不得抬高本命令的最低
// 版本，否则混跑窗口里只支持 cv=2 的成员会被误判。
inline constexpr uint64_t kAdminResultCommandVersion = 3;
// 3 = 管理记录保留期回收的两条内部维护命令（reclaim_adminop 与 prune_admin_audit）。
// 同样是独立字面量，只把这一族固定为 cv=3，不随最高支持版本漂移。
//
// 回收会删除去重与审计记录，必须让所有节点先理解这两条命令再提交（旧二进制重放未知 op 会
// fail-stop），因此"先全量升级、再让维护循环发起回收"是启用顺序的前提。
inline constexpr uint64_t kAdminRetentionCommandVersion = 3;
// 11 = 血缘新增 op 与带自动登记扩展路径的固定命令版本（docs/data-lineage-design.md §14.3）。
// 独立字面量：血缘能力要求全部 voter/learner 先支持 11，最高支持版本升高不得抬高它。
inline constexpr uint64_t kLineageCommandVersion = 11;
// 24 = 血缘维护族（报告配额校正、导入租约续期、退役 building 代回收）的固定复制边界。
//
// - 独立字面量：维护命令只在新版全量成员理解后提交；旧二进制重放该 op 时按 cv 高于其
//   最高支持版本 fail-stop，而不是把维护动作当成旧 cv11 命令静默接受。
// - cv11 的历史命令（含 `lineage_import_state` 的 claim 一次性 60s 租约、
//   `lineage_query_purge` 的墓碑形状、`lineage_rebuild` 的阶段字段）保持字节级语义不变；
//   维护族只**新增**动作，不改旧 op 的语义。
inline constexpr uint64_t kLineageMaintenanceCommandVersion = 24;
/** @brief CV47 report Blob Phase B / adoption fixed ops. */
inline constexpr uint64_t kReportBlobCommandVersion = 47;
// 25 = 线上反馈 FULL raw 的复制预留/旧包接管（reserve_feedback_raw_v1）的历史最低登记版本。
//
// - 独立字面量：登记值固定为 25，不随 kCurrentCommandVersion 漂移，旧 cv25 日志因此仍被
//   识别为同一 op。
// - 新编码显式写 kStateConsistencyCommandVersion（26）：cv26 才接受完整的非抛异常接管载荷
//   校验；cv25 日志继续按历史语义解释，仅把旧实现会抛 JSON 异常的窄类确定性转为
//   invalid_request 并把持久化解释版本抬到 26（见 docs/distributed-operations.md R01）。
// - 预留索引在同一个 apply 内分配包/草稿版本并写入规范身份，跨 state-dir/重启/TTL
//   仍返回同一 pin；旧节点重放该 op 因 cv 高于最高支持版本 fail-stop。
inline constexpr uint64_t kFeedbackReservationCommandVersion = 25;
// 14 = 主动学习人工工作流（docs/active-learning-workflow-contract.md）：固定的 cv=14 复制
// 边界，独立 op 名 `active_learning_v1`。
//
// - 12/13 保持休眠：不复用、不激活、不作为“已支持”的能力标志。该命令族只登记 14，且
//   提交侧要求全部已提交 voter 与 learner 明确支持 14，成员变更在途时拒绝提交。
// - 独立字面量：最高支持版本漂移不得抬高它；旧二进制重放该 op 时因 cv 高于其最高支持版本
//   而 fail-stop，而不是把计划、占用或人工决定当成旧命令静默忽略。
inline constexpr uint64_t kActiveLearningCommandVersion = 14;
// 15 = 主动学习类型化结果记录（annotation/quality/training/validation）的独立复制边界，
// 独立 op 名 `active_learning_typed_result_v1`。
//
// - 只允许 operation=plan-record 且 kind 为上述四种类型；旧 cv=14 `active_learning_v1`
//   的 record 语义保持不变，即使旧记录偶然携带同名字段也不施加类型化判据。
// - 独立字面量：最高支持版本漂移不得抬高它；12/13 仍保持休眠。旧二进制重放该 op 时因
//   cv 高于其最高支持版本而 fail-stop，而不是把类型化结果当成旧 record 静默登记。
inline constexpr uint64_t kActiveLearningTypedResultCommandVersion = 15;
// 16 = 主动学习复采当前有效性复核（`recollection-recheck`）的独立复制边界，
// 独立 op 名 `active_learning_recollection_recheck_v1`。
//
// - 只允许 operation=recollection-recheck：对同一计划版本中一条已入账复采结果做显式
//   当前有效性复核，追加独立复核记录，不改写原交付、冻结计划正文、历史计数或占用。
// - 旧 cv=14/15 的 `active_learning_v1` / `active_learning_typed_result_v1` 语义与
//   字节级重放保持不变；旧 op 不得执行本操作，本 op 也不得执行旧操作。
// - 独立字面量：最高支持版本漂移不得抬高它；12/13 仍保持休眠。提交侧仍要求在途成员
//   配置为空，并由 16 的混跑门控确认全部已提交 voter/learner 明确支持。
inline constexpr uint64_t kActiveLearningRecollectionRecheckCommandVersion = 16;
// 17 = 采集任务与执行单管理（docs/collection-task-management-design.md §7）的独立复制
// 边界，独立 op 名 `collection_task_v1`。
//
// - 任务、执行单、固定 Episode 登记、项目级 episode/source 去重占用、结项与重开都是新的
//   复制状态；旧二进制不认识该 op，必须在提交前要求全部已提交成员明确支持 17，避免把
//   采集事实静默忽略或在 apply 时 fail-stop。
// - 独立字面量：最高支持版本漂移不得抬高它；旧主动学习/复采命令语义保持不变。
inline constexpr uint64_t kCollectionTaskCommandVersion = 17;
// 18 = 采集任务修订模型（`collection_task_v2`）的独立复制边界。
//
// - 只承载不可变任务修订体、当前修订指针、修订作用域计数，以及对已迁移任务执行的
//   常规写入（确认/分配/登记/刷新/处置/结项/重开/交接/回流）。旧 cv=17
//   `collection_task_v1` 的请求/apply/摘要保持原样；迁移后的任务拒绝新的 cv17 变更。
// - 独立字面量：最高支持版本漂移不得抬高它；旧任务仍走 cv=17。
inline constexpr uint64_t kCollectionTaskV2CommandVersion = 18;
// 19 = 采集任务→主动学习计划来源与人工计划反馈（`collection_task_plan_v1`）的独立
// 复制边界。旧 cv17/18 命令语义与字节重放保持不变；来源只在新命令中冻结。
inline constexpr uint64_t kCollectionTaskPlanCommandVersion = 19;
// 20 = 采集任务归属差异（hold/no_credit 审计）的独立复制边界。
inline constexpr uint64_t kCollectionTaskAttributionCommandVersion = 20;
// 21 = 采集任务归属纠正（resolve/credit overlay + correction-aware close）。
inline constexpr uint64_t kCollectionTaskAttributionV2CommandVersion = 21;
// 22 = 采集任务执行单人工报告（reported_done 汇总：attempt/saved/coverage）。
// 旧 cv17/18 回流命令不携带该汇总，也不改变其重放字节。
inline constexpr uint64_t kCollectionTaskOrderReportCommandVersion = 22;
// 23 = 采集任务完成生命周期（`collection_task_completion_v1`）的独立复制边界：
// pending_acceptance/resume/cancel、pending_reference 回流暂存与提升，以及已标记
// 生命周期任务上语义不同的常规写入。旧 cv17..22 对未受影响任务保持原字节语义。
inline constexpr uint64_t kCollectionTaskCompletionCommandVersion = 23;
// 3 = 三条元数据命令（delete_package_version、publish_version_v2、prepare_annotation_v2）。
// 同样是独立字面量：把 cv=3 的元数据域 op 固定为 3，不随 kCurrentCommandVersion 漂移。最高
// 支持版本升高不得抬高这些命令的最低版本，否则混跑窗口里只支持 cv=2 的成员会被误判为
// 不支持。
//
// 三条命令写同一份"标注工作区冻结原始映射"协议：删除走字段级墓碑，发布与准备走工作区条件
// 裁决。门控版本必须一致，否则会出现"发布已冻结、准备还没门控"的半套状态。
inline constexpr uint64_t kWorkspaceFreezeCommandVersion = 3;
// 3 = record_login_failure_v2（登录失败路径统一）。同样是独立字面量：只把这条新命令固定为
// cv=3，最高支持版本升高不得抬高它，否则混跑窗口里只支持 cv=2 的成员会被误判为支持；提交
// 侧因此只在全体成员确认支持 cv=3 后才放行。
inline constexpr uint64_t kLoginFailureV2CommandVersion = 3;
// 3 = 跨节点 GC 的四条命令。同样是独立字面量：只把这一族新命令固定为 cv=3，不随最高支持
// 版本漂移。
//
// 否则混跑窗口里只支持 cv=2 的成员会被误判为支持，启用标记就可能落在还不认识 pending 键
// 的节点上。四条命令共用同一份协议规格（标记 + 任务键 + 完整值 CAS），门控版本必须一致。
inline constexpr uint64_t kChunkGcV2CommandVersion = 3;
// 3 = 可恢复且有期限的上传装配（§6.1 到 §6.3）的启用命令与新增装配命令。同样是独立字面量。
//
// - 装配所有权（epoch、租约、总期限）是复制状态，启用命令就是它的复制边界。
// - 最高支持版本升高不得抬高这些命令的最低版本，否则混跑窗口里只支持 cv=2 的成员会被
//   误判。
// - 启用命令本身是 cv=3 op，因此"全集群明确支持 cv=3 才可能建立新语义边界"由提交侧混跑
//   门控保证。
inline constexpr uint64_t kUploadAssemblyCommandVersion = 3;
// 3 = 凭据顺序撤销（§7）的两条启用命令。同样是独立字面量：只把这一条复制边界命令固定为
// cv=3，不随 kCurrentCommandVersion 漂移。
//
// 最高支持版本升高不得抬高它，否则混跑窗口里只支持 cv=2 的成员会被误判为支持，撤销语义的
// 复制边界就可能落在还不认识顺序索引与水位新字段的节点上。
inline constexpr uint64_t kCredentialOrderCommandVersion = 3;
// 9 = 安全语义阈值的独立字面量。quality_workflow 在登记表里仍保持历史最低版本 7（旧日志
// 按旧语义重放）；生产写请求的编码版本见 kQualityWorkflowWriteCommandVersion。
//
// - 只有全体 voter 与 learner 明确支持 9 才能提交；旧成员、未知能力成员、离线未确认成员
//   一律 503 cluster_version_too_old。
// - 这些语义改变复制结果（配置校验、清单身份保护、撤回时间），不能无条件改写历史命令，
//   因此走独立版本，而不是抬高 kCurrentCommandVersion 后的默认编码。
inline constexpr uint64_t kQualityWorkflowSafetyCommandVersion = 9;
// 生产 quality_workflow 写请求的显式编码版本。禁止改用 minimumCommandVersionForOp
// （它返回历史最低 7）或 kCurrentCommandVersion（会随未来最高版本漂移）。
inline constexpr uint64_t kQualityWorkflowWriteCommandVersion = 10;
// 10 = 不可变项目质量配置与项目激活的复制边界。
//
// - 两条命令（create_quality_project_config / set_quality_project_activation）改变项目
//   级质检依据，必须让全体成员先理解新语义：提交侧要求所有已提交 voter/learner 明确支持
//   10，旧成员、未知能力成员、离线未确认成员一律 503 cluster_version_too_old。
// - 独立字面量：登记值与编码版本都固定为 10，不随 kCurrentCommandVersion 漂移；历史
//   quality_workflow 日志的最低版本仍是 7，旧 op 语义不变。
inline constexpr uint64_t kQualityProjectConfigCommandVersion = 10;
// 10 = 新版项目配置提交的显式命令版本。
//
// - 新提交命令 submit_annotation_episode_v3 冻结模式、配置 ID 与摘要、报告格式版本以及
//   generation/attempt，必须让全体成员先理解这些字段；提交侧门控与配置、激活命令同属
//   cv=10 复制边界。
// - 独立字面量，不随 kCurrentCommandVersion 漂移。旧提交 op 的最低版本仍是 7，
//   旧日志与旧模式提交的语义不变。
inline constexpr uint64_t kQualitySubmissionCommandVersion = 10;
// 10 = 能力感知领取（claim_conversion_v2）的复制边界。
//
// - 命令携带 Worker 能力声明，apply 在原子领取时复核任务冻结的 required_capabilities；
//   复核不改变任务记录，只决定这次领取是否生效，因此与配置、提交同属 cv=10 复制规格。
// - 独立字面量：登记值与编码版本都固定为 10，不随 kCurrentCommandVersion 漂移；旧
//   claim_conversion 的最低版本仍是基线 1，旧日志与旧 Worker 的语义不变。
inline constexpr uint64_t kClaimConversionCapabilityCommandVersion = 10;

// 操作到最低所需命令版本（§5.9.2/§3.1）：现有业务 op 全部为基线 cv=1；既有管理命令与
// §5.3 索引维护功能固定为 cv=2（字面量，见上）；cv=3 新增 op 固定为 3。
//
// - 未登记的 op 一律按基线处理。这正是旧业务命令永远带 cv=1、不随常量升级被误挡的保证。
// - 新增 op 时把 op 名加进下表，并同批实现其 apply 分支：未知 op 会 fail-stop，登记了却
//   没有 apply 分支等于在日志里埋雷。
// - 判别性：把下表任一 cv=2 项改回引用 kCurrentCommandVersion（提升后为 3），
//   testCommandVersionPerOpMinimumNotGlobal 的"历史管理 op 仍为 2"断言立即失败。
inline uint64_t minimumCommandVersionForOp(const std::string &strOp) {
    static const std::map<std::string, uint64_t> s_mapMinVersion = {
        {"put_upload_part_v2", kUploadPartAtomicCommandVersion},
        {"quality_workflow", 7},
        {"submit_annotation_episode_v2", 7},
        {"submit_annotation_episode_v3", kQualitySubmissionCommandVersion},
        {"placement_begin", 5},
        {"placement_advance", 5},
        {"placement_retire_ack", 5},
        {"placement_retire_complete", 5},
        // cv=44：自动 Placement 的 begin/start/abort。独立 op 名与版本边界；apply 分支
        // 与登记同批提交。
        {"placement_auto_begin", kPlacementAutoCommandVersion},
        {"placement_auto_start", kPlacementAutoCommandVersion},
        {"placement_auto_abort", kPlacementAutoCommandVersion},
        {"repair_control", 5},
        {"claim_repair_task_v2", 5},
        {"report_repair_task_v2", 5},
        // 上传记录删除：引入 blob-owner 归属语义，与 placement 族同属 cv=5 命令集。
        {"delete_upload", 5},
        // §5.9 管理命令（编码器/apply 分支见本文件与 distributed_engine.cpp）。
        {"create_project", kAdminIndexCommandVersion},
        {"revoke_token", kAdminIndexCommandVersion},
        {"revoke_all_tokens", kAdminIndexCommandVersion},
        {"set_web_user_disabled", kAdminIndexCommandVersion},
        {"revoke_user_sessions", kAdminIndexCommandVersion},
        {"revoke_user_project", kAdminIndexCommandVersion},
        // 复用业务写入逻辑的管理封装：独立 op 名使旧二进制在重放时 fail-stop，而不是
        // 把它当旧业务命令静默接受（绕过信封检查、去重与审计）。
        {"admin_create_web_user", kAdminIndexCommandVersion},
        {"admin_set_web_user_project", kAdminIndexCommandVersion},
        {"admin_put_token", kAdminIndexCommandVersion},
        // 管理记录保留期回收（内部维护命令）。登记表与 apply 分支同批提交：
        // 登记了却没有 apply 分支等于在日志里埋雷（未知 op 会 fail-stop）。
        {"reclaim_adminop", kAdminRetentionCommandVersion},
        {"prune_admin_audit", kAdminRetentionCommandVersion},
        // §5.3 反向索引：功能标记门控与补偿写。
        {"set_chunkref_index_enabled", kAdminIndexCommandVersion},
        {"repair_chunk_refs", kAdminIndexCommandVersion},
        // cv=3：索引 schema v2 启用 / 代次补偿写 / 代次完成标记。
        {"enable_chunkref_index_v2", kChunkRefIndexV2CommandVersion},
        {"repair_chunk_refs_v2", kChunkRefIndexV2CommandVersion},
        {"complete_chunkref_backfill_v2", kChunkRefIndexV2CommandVersion},
        // cv=3：safe_blob_gc 启用标记与在 apply 内裁决引用的
        // 删除 / 回收命令。三者与各自 apply 分支同批提交。
        {"enable_safe_blob_gc", kBlobGcCommandVersion},
        {"delete_object_if_unreferenced", kBlobGcCommandVersion},
        {"purge_object_if_unreferenced", kBlobGcCommandVersion},
        // §3.1 第 1/3 条：conversion_cancel_resolution 的启用命令。
        // 登记表与 apply 分支同批提交；启用命令本身是 cv=3 op，因此"全体成员明确支持
        // cv=3 才可能启用"由提交侧混跑门控保证，启用 apply 成功即一致的复制边界。
        {"enable_conversion_cancel_resolution", kCancelResolutionCommandVersion},
        // 复制功能标记的管理命令层启用入口（§4「已决」+ §5.3）。
        // 与各自"无信封"的 op（enable_safe_blob_gc / set_chunkref_index_enabled）分开，
        // 照 §5.9.2 的"管理封装用独立 op 名"约定：旧二进制重放时 fail-stop，而不是把带
        // 信封的管理命令当确定性标记写入静默接受（绕过去重/审计/操作者复核）；内部维护
        // 路径（回填完成写 backfill_complete）继续使用无信封的确定性 op。safe_blob_gc
        // 是复制边界命令，与边界 op 同批登记 cv=3；chunkref 索引标记属 §5.3 的 cv=2
        // 命令集（"全集群具备 cv=2 能力才可提交该标记"）。
        {"admin_enable_safe_blob_gc", kBlobGcCommandVersion},
        {"admin_enable_chunkref_index", kAdminIndexCommandVersion},
        // 第三个复制功能标记（conversion_cancel_resolution）：与无信封的
        // enable_conversion_cancel_resolution 同批登记 cv=3。两者写同一个标记、同一个 §3.1
        // 复制边界，管理封装只多了复核、去重与审计，门控版本不得因此漂移。
        {"admin_enable_conversion_cancel_resolution", kCancelResolutionCommandVersion},
        // §9 第 8 条：admin_result_v1 复制边界命令。字面 cv=3：只有全集群明确支持 cv=3 时
        // 提交侧门控才放行，边界因此与其它 cv=3 复制规格同批，不会出现"部分节点还没理解
        // 失败首结果落盘就开始写"的窗口。
        {"enable_admin_result_v1", kAdminResultCommandVersion},
        // cv=3：元数据域的工作区冻结协议。三条命令与各自 apply 分支同批
        // 登记；独立 op 名让旧二进制重放时 fail-stop（先因 cv=3 高于其最高支持版本而停止），
        // 而不是把它当旧的 put_package_version / publish_version / prepare_annotation 静默接受
        //（那会绕过字段级墓碑与工作区 raw 冻结的判据）。
        {"delete_package_version", kWorkspaceFreezeCommandVersion},
        {"publish_version_v2", kWorkspaceFreezeCommandVersion},
        {"publish_version_v3", 6},
        {"prepare_annotation_v2", kWorkspaceFreezeCommandVersion},
        // cv38：标注预览重绑。独立 op 名与精确版本边界；apply 分支与登记同批提交。
        {"rebind_annotation_preview_v1", kAnnotationRebindPreviewCommandVersion},
        // cv39：切换项目的确定性存在性复核。新 op 名让旧二进制先因版本门控 fail-stop，
        // 而不是把缺少复核的旧 op 当成同一条命令静默接受；旧 op 仍为 cv=1。
        {"select_web_project_v2", kSelectWebProjectV2CommandVersion},
        // 登录失败路径统一（与 apply 分支同批提交）。
        {"record_login_failure_v2", kLoginFailureV2CommandVersion},
        // cv=3：跨节点 GC 的启用标记、批量删除、回填与完成。四条命令与各自 apply 分支
        // 同批登记（登记了却没有 apply 分支等于在日志里埋雷）。
        {"enable_chunk_gc_v2", kChunkGcV2CommandVersion},
        {"delete_chunks_v2", kChunkGcV2CommandVersion},
        {"backfill_chunk_gc_pending", kChunkGcV2CommandVersion},
        {"complete_chunk_gc_pending", kChunkGcV2CommandVersion},
        // 退出路径：不可规范化墓碑的显式处置。同样是 cv=3 复制边界命令，处置会删除复制
        // 墓碑，必须让所有节点先理解它（旧二进制重放时 fail-stop）。
        {"dispose_chunk_gc_tombstone", kChunkGcV2CommandVersion},
        // §6.1 到 §6.3：可恢复且有期限的上传装配。启用命令建立新语义边界。
        //
        // - claim、renew、complete_v3、migrate 是边界之后唯一能推进装配所有权与完成态的
        //   路径。
        // - put_chunk_v3 与 put_object_v3 是装配块登记与对象提交的带代次形状；旧业务
        //   put_chunk / put_object 不带装配身份，迟到旧装配者因此走不到新判据之外。
        {"enable_resumable_upload_assembly", kUploadAssemblyCommandVersion},
        {"admin_enable_resumable_upload_assembly", kUploadAssemblyCommandVersion},
        {"claim_upload_assembly", kUploadAssemblyCommandVersion},
        {"renew_upload_assembly", kUploadAssemblyCommandVersion},
        {"complete_upload_v3", kUploadAssemblyCommandVersion},
        {"migrate_upload_assembly", kUploadAssemblyCommandVersion},
        {"put_chunk_v3", kUploadAssemblyCommandVersion},
        {"put_object_v3", kUploadAssemblyCommandVersion},
        // 修复任务：领取与回报的租约与重试判定在 apply 内完成，登记为 cv=3 复制边界命令
        //（旧二进制重放时 fail-stop，不会把新任务当普通 put_task）。
        {"claim_repair_task", kRepairTaskCommandVersion},
        {"report_repair_task", kRepairTaskCommandVersion},
        // §7：凭据顺序撤销的复制边界。两条启用命令与各自 apply 分支同批登记（登记了却
        // 没有 apply 分支等于在日志里埋雷）；独立 op 名让旧二进制重放时先因 cv=3 高于其
        // 最高支持版本而 fail-stop，而不是把撤销顺序语义当成旧的墙钟水位静默接受。
        {"enable_credential_order_v1", kCredentialOrderCommandVersion},
        {"admin_enable_credential_order_v1", kCredentialOrderCommandVersion},
        // cv=10：不可变项目质量配置与项目激活。复制语义（配置不可变、激活 CAS）只跟这条
        // 边界绑定，登记值与编码版本都固定为 10；两条命令与各自的 apply 分支同批提交。
        {"create_quality_project_config", kQualityProjectConfigCommandVersion},
        {"set_quality_project_activation", kQualityProjectConfigCommandVersion},
        // cv=10：能力感知领取。apply 分支与登记同批提交；旧 claim_conversion 不登记，
        // 保持基线 cv=1 与历史语义（旧二进制只认基线，才能在混跑窗口继续领取旧任务）。
        {"claim_conversion_v2", kClaimConversionCapabilityCommandVersion},
        // cv=45：独立原子 outbox 激活 op。登记与 apply 分支同批提交；旧二进制重放时
        // 先因版本上限 fail-stop，而不是把 marker 激活当普通 lineage_admin 静默接受。
        {"lineage_atomic_outbox_activate_v1", kAtomicOutboxCommandVersion},
        {"set_qc_worker_readiness_v1", kQcWorkerReadinessCommandVersion},
        {"qc_worker_heartbeat_v1", kQcWorkerReadinessCommandVersion},
        {"lineage_admin", kLineageCommandVersion},
        {"lineage_ingest", kLineageCommandVersion},
        {"lineage_import_commit", kLineageCommandVersion},
        {"lineage_conflict_resolve", kLineageCommandVersion},
        {"lineage_rebuild", kLineageCommandVersion},
        {"lineage_backfill_task", kLineageCommandVersion},
        {"lineage_outbox_ack", kLineageCommandVersion},
        {"lineage_review_drain", kLineageCommandVersion},
        {"lineage_import_state", kLineageCommandVersion},
        {"lineage_import_transition", kLineageCommandVersion},
        {"lineage_query_publish", kLineageCommandVersion},
        {"lineage_query_purge", kLineageCommandVersion},
        // cv=24：血缘维护族与清理 v2。报告配额校正 / 导入租约续期 / 退役 building 代回收
        // 都只经维护 op 提交；`lineage_query_purge_v2` 只新增"墓碑+计数同批"语义。
        {"lineage_maintenance_v1", kLineageMaintenanceCommandVersion},
        {"lineage_query_purge_v2", kLineageMaintenanceCommandVersion},
        // cv=47：report Blob Phase B / adoption fixed ops。与 apply 分支同批登记。
        {"lineage_report_blob_retire_gate_activate_v1", kReportBlobCommandVersion},
        {"lineage_report_blob_retire", kReportBlobCommandVersion},
        {"lineage_report_blob_retire_complete", kReportBlobCommandVersion},
        {"lineage_report_blob_adopt_scan", kReportBlobCommandVersion},
        {"lineage_report_blob_retire_scan", kReportBlobCommandVersion},
        // cv46：投影 begin/page/finish/retire。独立 op 名让旧二进制先因版本上限 fail-stop；
        // 登记表与 apply 分支同批提交。
        {"lineage_projection_v1", kLineageProjectionCommandVersion},
        // cv47：Phase A report Blob gate 激活与 stage/chunk-commit/publish/purge。
        // 全部固定为字面 47，登记与 apply 分支同批提交。
        {"lineage_report_blob_gate_activate_v1", kLineageReportBlobCommandVersion},
        {"lineage_report_blob_stage_v1", kLineageReportBlobCommandVersion},
        {"lineage_report_blob_chunk_commit_v1", kLineageReportBlobCommandVersion},
        {"lineage_report_blob_publish_v1", kLineageReportBlobCommandVersion},
        {"lineage_report_blob_purge_v1", kLineageReportBlobCommandVersion},
        // 主动学习人工工作流：旧 cv=14 唯一 op；类型化结果走独立 cv=15 op；
        // 复采当前有效性复核走独立 cv=16 op。
        {"active_learning_v1", kActiveLearningCommandVersion},
        {"active_learning_typed_result_v1", kActiveLearningTypedResultCommandVersion},
        {"active_learning_recollection_recheck_v1",
         kActiveLearningRecollectionRecheckCommandVersion},
        {"active_learning_proposal_v1", kActiveLearningProposalCommandVersion},
        {"active_learning_annotation_proposal_v1",
         kActiveLearningAnnotationProposalCommandVersion},
        {"active_learning_recollection_cancel_v1", kRecollectionSettlementCommandVersion},
        {"collection_task_recollection_settlement_v1", kRecollectionSettlementCommandVersion},
        // 采集任务与执行单管理：独立 cv=17 复制边界；登记与 apply 分支同批提交。
        {"collection_task_v1", kCollectionTaskCommandVersion},
        // 采集任务修订模型：cv=18；旧任务继续走 cv=17。
        {"collection_task_v2", kCollectionTaskV2CommandVersion},
        {"collection_task_plan_v1", kCollectionTaskPlanCommandVersion},
        {"collection_task_attribution_v1", kCollectionTaskAttributionCommandVersion},
        {"collection_task_attribution_v2", kCollectionTaskAttributionV2CommandVersion},
        {"collection_task_order_report_v1", kCollectionTaskOrderReportCommandVersion},
        {"collection_task_completion_v1", kCollectionTaskCompletionCommandVersion},
        // 线上反馈 FULL raw 预留/旧包接管：登记最低版本保持 cv=25；新编码显式用 26，
        // apply 同时接受 25（历史重放）与 26（完整校验）。
        {"reserve_feedback_raw_v1", kFeedbackReservationCommandVersion},
        // cv27：OpenAI 官方端点配置与 AI 任务创建。独立 op 名让旧二进制在重放时
        // fail-stop；apply 分支与登记同批提交。
        {"ai_config_set_v1", kAiOpenAiCommandVersion},
        {"ai_task_create_v1", kAiOpenAiCommandVersion},
        {"ai_task_claim_v1", kAiOpenAiCommandVersion},
        {"ai_window_begin_call_v1", kAiOpenAiCommandVersion},
        {"ai_window_result_v1", kAiOpenAiCommandVersion},
        {"ai_task_expire_v1", kAiOpenAiCommandVersion},
        // cv28：AI 能力开关、AI Worker 登记与显式协议/输出模式配置。独立 op 名与独立
        // 版本边界；apply 分支与登记同批提交。
        {"ai_feature_set_v1", kAiControlCommandVersion},
        {"ai_worker_register_v1", kAiControlCommandVersion},
        {"ai_worker_update_v1", kAiControlCommandVersion},
        {"ai_config_set_v2", kAiControlCommandVersion},
        {"ai_task_create_v2", kAiFrozenTaskCommandVersion},
        // cv30：AI 候选写入草稿来源。独立 op 名与独立版本边界；apply 分支与登记同批提交。
        // 只接受精确 cv30，低版本号不得按该 op 施加，旧 op 也不会被解释成本命令。
        {"ai_annotation_import_v1", kAiAnnotationProvenanceCommandVersion},
        // cv31：带来源的草稿保存。独立 op 名与精确版本边界。
        {"put_annotation_draft_ai", kAiAnnotationDraftCommandVersion},
        {"submit_annotation_episode_ai", kAiAnnotationSubmitCommandVersion},
        // cv33：生产单项目激活与专用凭据。只接受精确 cv33。
        {"ai_project_activation_set_v1", kAiProductionCommandVersion},
        {"ai_project_activation_disable_v1", kAiProductionCommandVersion},
        {"ai_worker_credential_issue_v1", kAiProductionCommandVersion},
        {"ai_worker_credential_revoke_v1", kAiProductionCommandVersion},
        {"ai_task_create_prod_v1", kAiProductionCommandVersion},
        {"ai_annotation_import_prod_v1", kAiProductionCommandVersion},
        // cv34：配置元数据扩展（reasoning/context/output window）。只接受精确 cv34。
        {"ai_config_set_v3", kAiConfigMetadataCommandVersion},
        // cv35：独立 QC 激活与生产 QC 任务。只接受精确 cv35。
        {"ai_project_activation_set_qc_v1", kAiQcActivationCommandVersion},
        {"ai_project_activation_disable_qc_v1", kAiQcActivationCommandVersion},
        {"ai_task_create_qc_v1", kAiQcActivationCommandVersion},
        {"ai_worker_credential_issue_qc_v1", kAiQcActivationCommandVersion},
        // cv36：整段 Episode QC 激活与任务创建。只接受精确 cv36。
        {"ai_project_activation_set_qc_episode_v1", kAiQcEpisodeCommandVersion},
        {"ai_project_activation_disable_qc_episode_v1", kAiQcEpisodeCommandVersion},
        {"ai_task_create_qc_episode_v1", kAiQcEpisodeCommandVersion},
        {"ai_worker_credential_issue_qc_episode_v1", kAiQcEpisodeCommandVersion},
        // cv37：三路同步整段 QC 激活、任务创建与凭据签发。只接受精确 cv37。
        {"ai_project_activation_set_qc_sync_episode_v1", kAiQcSyncEpisodeCommandVersion},
        {"ai_project_activation_disable_qc_sync_episode_v1", kAiQcSyncEpisodeCommandVersion},
        {"ai_task_create_qc_sync_episode_v1", kAiQcSyncEpisodeCommandVersion},
        {"ai_worker_credential_issue_qc_sync_episode_v1",
         kAiQcSyncEpisodeCommandVersion},
    };
    const auto iterMin = s_mapMinVersion.find(strOp);
    return iterMin == s_mapMinVersion.end() ? kCommandVersionBaseline : iterMin->second;
}

// 注入命令版本：命令对象缺 cv 时按该操作最低所需版本注入（缺 op、op 非字符串、未登记都
// 按基线 1）；已有 cv 一律保留。
//
// apply 侧对缺字段者同样按基线处理，因此老日志与测试缝直接投喂的命令都走同一语义，无需改
// 每个 encode* 函数签名。
inline Json withCommandVersion(const Json &jsCommand) {
    if (!jsCommand.is_object() || jsCommand.contains("cv")) {
        return jsCommand;
    }
    std::string strOp;
    if (const auto iterOp = jsCommand.find("op");
        iterOp != jsCommand.end() && iterOp->is_string()) {
        strOp = iterOp->get<std::string>();
    }
    Json jsOut = jsCommand;
    jsOut["cv"] = minimumCommandVersionForOp(strOp);
    return jsOut;
}

// 管理命令源（§5.9.4）：来源与操作者必须在受信入口构造，HTTP 不得提交 offline_queue。
inline constexpr char kAdminSourceOnline[] = "online";
inline constexpr char kAdminSourceOfflineQueue[] = "offline_queue";
// 管理命令 op 名（§5.9.2）。新增的 6 条缺失命令与 §5.3 索引命令同为 cv=2；下面的
// 三条"管理封装"复用既有业务写入逻辑，但用独立 op 名以便 (a) 标 cv=2、(b) 让旧二进制在
// 重放该命令时 fail-stop 而不是静默跳过信封检查（版本门控按 op 而非按实例，复用旧 op 名
// 会让带信封的管理命令被旧节点当旧业务命令处理、绕过去重与审计）。
inline constexpr char kCreateProject[] = "create_project";
inline constexpr char kRevokeToken[] = "revoke_token";
inline constexpr char kRevokeAllTokens[] = "revoke_all_tokens";
inline constexpr char kSetWebUserDisabled[] = "set_web_user_disabled";
inline constexpr char kRevokeUserSessions[] = "revoke_user_sessions";
inline constexpr char kRevokeUserProject[] = "revoke_user_project";
inline constexpr char kAdminCreateWebUser[] = "admin_create_web_user";
inline constexpr char kAdminSetWebUserProject[] = "admin_set_web_user_project";
inline constexpr char kAdminPutToken[] = "admin_put_token";

// ---- 管理记录保留期回收（cv=3，内部维护命令，不带管理信封）----
// 回收是维护动作而不是管理动作：它不写 adminop/ 首结果，也不写 admin_audit/ 审计（否则
// "回收产生待回收记录"递归），留痕写独立的 admin_reclaim/ 族。
//
//   - reclaim_adminop：按 Raft 日志压缩边界删除 adminop/ 去重记录。
//   - prune_admin_audit：按显式保留期删除 admin_audit/ 审计记录。
//
// 两条命令都携带全部判定输入（边界、余量、截断时刻、保留期），apply 只做确定性复核与
// 删除：不读时钟、不读本机快照边界、不做任何扫描式决策。
inline constexpr char kReclaimAdminOp[] = "reclaim_adminop";
inline constexpr char kPruneAdminAudit[] = "prune_admin_audit";

// 操作名（与 applyCommand 的分派一致）。
inline constexpr char kPutObject[] = "put_object";
inline constexpr char kDeleteObject[] = "delete_object";
inline constexpr char kPutChunk[] = "put_chunk";
// 自动 Placement（cv=44）：Leader 维护线程提交的三条状态转移命令。独立 op 名保证旧
// 二进制在重放时 fail-stop，而不是把手动 placement_begin 的语义套到自动尝试上。
inline constexpr char kPlacementAutoBegin[] = "placement_auto_begin";
inline constexpr char kPlacementAutoStart[] = "placement_auto_start";
inline constexpr char kPlacementAutoAbort[] = "placement_auto_abort";
inline constexpr char kAllocChunkGenerations[] = "alloc_chunk_generations";
inline constexpr char kPutPackageVersion[] = "put_package_version";
inline constexpr char kPutPackageMeta[] = "put_package_meta";
inline constexpr char kPutToken[] = "put_token";
inline constexpr char kPutUpload[] = "put_upload";
inline constexpr char kPutIdempotency[] = "put_idempotency";
inline constexpr char kPutTask[] = "put_task";
// 修复任务（cv=3）：领取与回报由 apply 做租约、持有者与重试上限的确定性判定，不接受
// 客户端传入"已接受"的结论。时间由命令携带（now_ms），apply 不读时钟。
inline constexpr char kClaimRepairTask[] = "claim_repair_task";
inline constexpr char kReportRepairTask[] = "report_repair_task";
inline constexpr char kPutConversion[] = "put_conversion";
inline constexpr char kDeleteTask[] = "delete_task";
inline constexpr char kPutNode[] = "put_node";
// GC 命令（维护循环发起，经 Raft 提交保证各节点一致）：
//
//   - delete_chunk：移除无引用块元数据；各节点本地副本文件由发起方另经 RPC 删除。
//   - purge_object：移除已完成数据回收的墓碑对象记录（§1 墓碑 -> GC 回收）。
inline constexpr char kDeleteChunk[] = "delete_chunk";
// 批量删除块（GC）：一条命令删一批，apply 只做一次引用枚举。
inline constexpr char kDeleteChunks[] = "delete_chunks";
// 墓碑回收确认：所有副本的物理删除都成功后清掉 chunkgc/<id>。
inline constexpr char kPurgeChunkGc[] = "purge_chunk_gc";
inline constexpr char kPurgeObject[] = "purge_object";
// ---- （cv=3）跨节点 GC：逐代清理任务与四条复制命令 ----
// 独立 op 名（不复用旧 delete_chunks / purge_chunk_gc）使旧二进制重放 fail-stop，而不是把
// 新语义当历史语义接受：旧二进制既不认识 pending 键，也不做完整值 CAS。
//
//   - enable_chunk_gc_v2：单向启用 feature/chunk_gc_v2（不提供关闭命令）。
//   - delete_chunks_v2：apply 内复核代际、记录值与引用，同批写墓碑与任务并删记录。
//   - backfill_chunk_gc_pending：按预期墓碑完整值 CAS 回填存量任务（保留原删除时刻）。
//   - complete_chunk_gc_pending：按预期任务完整值 CAS 完成指定代际（条件清墓碑）。
//
// 四条命令的 apply 都不接收本地路径、不读时钟、网络或文件状态：时间与预期值由 Leader
// 提供。
inline constexpr char kEnableChunkGcV2[] = "enable_chunk_gc_v2";
inline constexpr char kDeleteChunksV2[] = "delete_chunks_v2";
inline constexpr char kBackfillChunkGcPending[] = "backfill_chunk_gc_pending";
inline constexpr char kCompleteChunkGcPending[] = "complete_chunk_gc_pending";
// 退出路径：不可规范化墓碑的显式处置（cv=3）。只接受不可规范化的墓碑、做完整值 CAS、
// 写只读处置记录并删墓碑；不删块文件，也不构造任何清理任务或删除范围。
inline constexpr char kDisposeChunkGcTombstone[] = "dispose_chunk_gc_tombstone";
// 反向索引命令（cv=2 命令集）：
//
//   - set_chunkref_index_enabled：翻转功能标记 feature/chunkref_index。apply 内写标记，
//     确定性；encode 显式写 cv=2，提交经 §5.8 提交侧门控（全集群支持 cv=2 才放行），满足
//     "只有全集群具备第六 CF 能力后才提交 cv=2 标记"的裁决。
//   - repair_chunk_refs：审计或回填发现"主记录在、索引缺"时经 Raft 补写索引键。只补缺，
//     不删多余；apply 内以同键同值幂等重写（重放安全）。
inline constexpr char kSetChunkRefIndexEnabled[] = "set_chunkref_index_enabled";
inline constexpr char kRepairChunkRefs[] = "repair_chunk_refs";
// §4.1 反向索引 schema v2 与可推进回填的三条 cv=3 命令：
//
//   - enable_chunkref_index_v2：建立"新派生写规则"的复制边界并置回填代次。
//   - repair_chunk_refs_v2：携带代次、owner 与预期主引用的补偿写（apply 复核后补）。
//   - complete_chunkref_backfill_v2：携带预期代次的完成标记（apply 复核代次一致）。
//
// 独立 op 名（不复用 v1 命令）使旧二进制重放时 fail-stop，而不是把新语义当旧语义接受：
// 旧 set_chunkref_index_enabled 仍可写它自己的字段，但不得设置 v2 代次完成（§3.2）。
inline constexpr char kEnableChunkRefIndexV2[] = "enable_chunkref_index_v2";
inline constexpr char kRepairChunkRefsV2[] = "repair_chunk_refs_v2";
inline constexpr char kCompleteChunkRefBackfillV2[] = "complete_chunkref_backfill_v2";
// ---- （cv=3，§3.1 第 1 条 / §4.1） ----
//
//   - enable_safe_blob_gc：写复制功能标记 feature/safe_blob_gc。apply 成功即复制边界；启用
//     后迟到的旧 delete_object / purge_object 保守跳过，Manifest 与发布复核生效。
//   - delete_object_if_unreferenced / purge_object_if_unreferenced：携带 object_id 与来源
//     上下文（发起回收的 package_id 与 version），在 apply 内复核来源版本仍为 DELETED，并
//     按当前主记录扫描确认该 Blob 不再被其它版本引用后，才写对象墓碑或移除记录。
//
// 后两个 op 名与旧的无条件 delete_object / purge_object 分开，正是为了让新判据与历史语义
// 在混跑与重放时都不会互相污染。
inline constexpr char kEnableSafeBlobGc[] = "enable_safe_blob_gc";
// §4「已决」+ §5.3：两个功能标记的管理命令层启用入口。
//
// 此前 feature/safe_blob_gc 与 feature/chunkref_index 只有引擎方法与编码器、没有调用方，
// 启用动作无法开始，Manifest 与发布复核因此休眠、chunkrefs 回填永不启动。
inline constexpr char kAdminEnableSafeBlobGc[] = "admin_enable_safe_blob_gc";
inline constexpr char kAdminEnableChunkRefIndex[] = "admin_enable_chunkref_index";
// 第三个标记（§3.1 第 1/3 条 / §9）：与上面两条同构。管理封装用独立 op 名，旧二进制重放
// 时 fail-stop，而不是把带信封的管理命令当成确定性标记写入静默接受（那会绕过去重、审计与
// 操作者复核）。cv=3 与无信封的 enable_conversion_cancel_resolution 同批：两者写同一个
// 标记，只是入口不同，门控版本因此必须一致。
inline constexpr char kAdminEnableConversionCancelResolution[] =
    "admin_enable_conversion_cancel_resolution";
inline constexpr char kDeleteObjectIfUnreferenced[] = "delete_object_if_unreferenced";
inline constexpr char kPurgeObjectIfUnreferenced[] = "purge_object_if_unreferenced";
// ---- （cv=3，§3.1 第 1/3 条 / §9） ----
// enable_conversion_cancel_resolution：写复制功能标记
// feature/conversion_cancel_resolution。
//
// - apply 成功即复制边界：边界之后 apply 以当前记录的 cancel_requested 裁决失败终态
//   （RUNNING→FAILED 实际写 CANCELED）与租约回收（不重新排队）；边界之前重放旧日志维持
//   历史语义。
// - 它不改任何任务记录，只写标记，因此是纯边界命令。
inline constexpr char kEnableConversionCancelResolution[] = "enable_conversion_cancel_resolution";
// ---- （cv=3，§9 第 8 条） ----
// enable_admin_result_v1：写复制功能标记 feature/admin_result_v1，建立"确定性失败也落盘首
// 结果缓存与审计"的复制边界。
//
// - 复制边界只有这一个入口，且只有管理命令层形态（携带信封：复核当前操作者、按
//   admin_op_id 去重、标记与审计同批落盘），不存在同名的无信封版本。因此无需用 admin_ 前缀
//   区分：前缀的意义是防止旧二进制把带信封的管理命令当成无信封的确定性写入静默接受。
// - 该 op 登记 cv=3 时必须同批实现 apply 分支。
// - 启用 apply 必须在命令日志里先于任何要落盘失败首结果的管理命令，重放才处处一致：apply
//   读标记判定，边界之前的日志维持历史行为（不落盘，也不声称有首结果保证）。
inline constexpr char kEnableAdminResultV1[] = "enable_admin_result_v1";
// ---- （cv=3，元数据域的工作区冻结协议） ----
//
//   - delete_package_version：字段级版本墓碑。命令只带 project/package/version 与
//     deleted_at，apply 以状态机当前记录为底仅置 DELETED/deleted_at，不接收整份旧版本
//     JSON。旧的 put_package_version 写删除墓碑时携带 Leader 预读的整份（含旧 Manifest 与
//     旧 latest_version），与 setManifest 或 publish 交错时会把旧清单写回去。
//   - publish_version_v2：发布加标注工作区 raw 冻结检查。工作区存在且候选 raw 摘要与冻结值
//     不同即 409 invalid_state（工作区先建立则新发布被拒）；没有工作区的普通包保持原发布
//     规则。其余幂等、当前摘要、发布头与原子写入复用 applyPublishVersion。
//   - prepare_annotation_v2：建立工作区时核验"首期来源的 raw 摘要等于当前发布头 raw 摘要"
//     后才持久化固定来源（避免"准备预读、raw 发布、陈旧准备"交错建立坏工作区）；已存在
//     工作区不改固定来源。其余复用 applyPrepareAnnotation。
inline constexpr char kDeletePackageVersion[] = "delete_package_version";
inline constexpr char kPublishVersionV2[] = "publish_version_v2";
inline constexpr char kPublishVersionV3[] = "publish_version_v3";
inline constexpr char kPrepareAnnotationV2[] = "prepare_annotation_v2";
// 条件业务命令：校验与多键更新在状态机 apply 内一次完成，返回
// JSON 结果 {"ok":bool,"code":...,"message":...,"response":{...}}。Leader 预检只做快速
// 失败，真正裁决以 apply 为准（重放确定性：同日志得到同结果）。
inline constexpr char kAllocVersion[] = "alloc_version";
inline constexpr char kPublishVersion[] = "publish_version";
inline constexpr char kClaimConversion[] = "claim_conversion";
// 能力感知领取（cv=10）：独立 op 名让旧二进制重放时 fail-stop，而不是把能力声明当未知
// 字段忽略后按旧规则领取带能力要求的任务（docs/ai-annotation-qc-p1-p2-implementation-plan.md
// §5.1：禁止领取后再按旧规则降级执行）。
inline constexpr char kClaimConversionV2[] = "claim_conversion_v2";
inline constexpr char kTransitionConversion[] = "transition_conversion";
// 条件追加分片：在 apply 内按分片号原子校验并合并（并发/重放不丢进度、不绕过
// part_conflict），不整份覆盖会话 JSON。
inline constexpr char kPutUploadPart[] = "put_upload_part";
inline constexpr char kPutUploadPartV2[] = "put_upload_part_v2";
// 账号与会话命令（docs/ui-username-password-auth-design.md §5.2）。
//
// - 密码明文不进入这些命令的 JSON：只在服务节点校验后把 Argon2 哈希与会话元数据复制进
//   Raft。
// - 注册用户在状态机内校验用户名唯一后写入 user/id 与 user/name 两个键；i64CreatedAtMs 由
//   Leader 携带，apply 不得读本机时钟，否则同一日志在各节点得到不同记录。
inline constexpr char kCreateWebUser[] = "create_web_user";
inline constexpr char kSetWebUserProject[] = "set_web_user_project";
inline constexpr char kCreateWebSession[] = "create_web_session";
inline constexpr char kTouchWebSession[] = "touch_web_session";
inline constexpr char kSelectWebProject[] = "select_web_project";
// 带确定性存在性复核的切换项目命令（cv39）。旧 op 保留，历史日志重放语义不变。
inline constexpr char kSelectWebProjectV2[] = "select_web_project_v2";
inline constexpr char kRenewWebCsrf[] = "renew_web_csrf";
inline constexpr char kRevokeWebSession[] = "revoke_web_session";
inline constexpr char kRecordLoginAttempt[] = "record_login_attempt";
inline constexpr char kClearLoginAttempt[] = "clear_login_attempt";
inline constexpr char kRecordWebLoginFailure[] = "record_web_login_failure";
// 登录失败路径统一：未知用户/口令错误/禁用/锁定四类失败都提交这一条命令，
// apply 按当前用户名记录核验 expected 身份与口令哈希摘要，只有"匹配的启用未锁定用户且口令
// 验证失败"才计数并锁定；其余是无操作。旧 op 保留（升级前日志重放语义不变）。
inline constexpr char kRecordWebLoginFailureV2[] = "record_login_failure_v2";
// 成功登录清零失败计数（§8.3：计数只增不减会让锁定到期后一错即再锁）。
inline constexpr char kClearWebLoginFailures[] = "clear_web_login_failures";
// 登录成功后清零失败计数：限流窗口记录与用户记录里的失败计数、锁定截止时间必须在一个
// WriteBatch 内原子清理。
//
// 分成多条命令时，任一失败都会在会话已建立的情况下留下残留计数；旧的两个 op 保留，用于
// 重放升级前写入的日志。
inline constexpr char kClearLoginState[] = "clear_login_state";
// 限流记录回收：删除过期的 login-attempt 记录，避免任意用户名或来源在状态机里留下永不
// 回收的键。由维护循环发起、经 Raft 提交（各节点一致推进）。
inline constexpr char kDeleteLoginAttempt[] = "delete_login_attempt";
inline constexpr char kDeleteIdempotency[] = "delete_idempotency";
// 时间标注命令（docs/lerobot-annotation-design.md §4.4/§6）。所有时间戳由 Leader
// 携带（apply 不读本机时钟）；领取令牌明文不进入命令，只复制 SHA-256 摘要。
inline constexpr char kPutAnnotationWorkspace[] = "put_annotation_workspace";
inline constexpr char kPutAnnotationLabels[] = "put_annotation_labels";
inline constexpr char kClaimAnnotationEpisode[] = "claim_annotation_episode";
inline constexpr char kRenewAnnotationLease[] = "renew_annotation_lease";
inline constexpr char kReleaseAnnotationLease[] = "release_annotation_lease";
inline constexpr char kPutAnnotationDraft[] = "put_annotation_draft";
// 独立审核决策（不改事件）：ACCEPT / REJECT_DATA / ESCALATE（§4.4/§5）。
inline constexpr char kPutAnnotationReview[] = "put_annotation_review";
inline constexpr char kSubmitAnnotationEpisode[] = "submit_annotation_episode";
// 新版提交（cv=10）：命令携带冻结的项目质量配置引用与运行身份（§4.2）。
//
// 独立 op 名使旧二进制重放时 fail-stop，而不是把新字段当旧提交静默忽略。旧 op
// submit_annotation_episode_v2 保留，旧模式提交继续使用。
inline constexpr char kSubmitAnnotationEpisodeV3[] = "submit_annotation_episode_v3";
// 准备：在同一 apply 内创建 lerobot-v3-preview 转换任务、建立/推进工作区并写幂等
// 记录（§3.1）。准备任务的幂等键由网关派生，多个浏览器同时准备只得到同一任务。
inline constexpr char kPrepareAnnotation[] = "prepare_annotation";
// 本地诊断/维护：把 READY 工作区切换到同预览包的下一个已发布版本（cv38）。
inline constexpr char kRebindAnnotationPreviewV1[] = "rebind_annotation_preview_v1";

// ---- （cv=10）不可变项目质量配置与项目激活 ----
//
// - create_quality_project_config：apply 对规范化配置重算 SHA-256，config_id 取摘要前 32 位
//   小写十六进制，写 quality/project-config/<project>/<config_id>。配置创建后不可修改：
//   同内容重复创建返回原记录，不同内容得到新 ID，已存在的 ID 不覆盖。
// - set_quality_project_activation：expected_revision CAS 后写 quality/activation/<project>。
//   启用要求配置存在且摘要一致；暂停只翻转 enabled，保留配置引用，修订号照常递增。
// - 两条命令都只携带判定输入（配置正文、时间、操作者与预期修订号）：apply 不读时钟、
//   不取随机数，重放结果逐字节一致。
inline constexpr char kCreateQualityProjectConfig[] = "create_quality_project_config";
inline constexpr char kSetQualityProjectActivation[] = "set_quality_project_activation";

// ---- （cv=11）血缘能力开关与规范事实登记 ----
//
// - lineage_admin：条件更新全局功能开关；expected_revision 是 CAS 输入，apply 不读时钟，
//   修订号与时间由命令携带。
// - lineage_ingest：内部登记一批已规范化的 native_fact；apply 重新校验规范性与注册表，
//   事实/实体/边/项目序号在同一 WriteBatch 提交。不开放为 HTTP 写接口。
inline constexpr char kLineageAdmin[] = "lineage_admin";
// cv45：全局单调 atomic_outbox 激活。独立 op/精确版本，必须 atomic_outbox=true；
// 缺省/false 仍走 lineage_admin 的旧 CAS 语义，不能清除已激活 marker。
inline constexpr char kLineageAtomicOutboxActivateV1[] =
    "lineage_atomic_outbox_activate_v1";
inline constexpr char kQcWorkerReadinessSetV1[] = "set_qc_worker_readiness_v1";
inline constexpr char kQcWorkerHeartbeatV1[] = "qc_worker_heartbeat_v1";
inline constexpr char kLineageIngest[] = "lineage_ingest";
// 固定水位查询报告：发布把完整已枚举报告与摘要一次提交；清理写轻量墓碑，报告正文不再返回。
inline constexpr char kLineageImportCommit[] = "lineage_import_commit";
inline constexpr char kLineageConflictResolve[] = "lineage_conflict_resolve";
inline constexpr char kLineageRebuild[] = "lineage_rebuild";
inline constexpr char kLineageBackfillTask[] = "lineage_backfill_task";
inline constexpr char kLineageOutboxAck[] = "lineage_outbox_ack";
inline constexpr char kLineageReviewDrain[] = "lineage_review_drain";
// 主动学习人工工作流（cv=14）。单个 op、多 operation 的独立命令：所有写状态转换都经这一
// 条命令提交，以便统一做权限、CAS、守卫与占用复核，并在同一批写入幂等结果。
// 类型化结果记录（annotation/quality/training/validation）另走 cv=15 独立 op，只允许
// plan-record 且 kind 为上述类型；旧 cv=14 record 语义不受影响。
inline constexpr char kActiveLearningV1[] = "active_learning_v1";
inline constexpr char kActiveLearningTypedResultV1[] = "active_learning_typed_result_v1";
inline constexpr char kActiveLearningRecollectionRecheckV1[] =
    "active_learning_recollection_recheck_v1";
inline constexpr char kActiveLearningProposalV1[] = "active_learning_proposal_v1";
// 固定待标注提案承接（cv=43）：只承接 annotate_existing，独立于 cv41 复采提案。
inline constexpr char kActiveLearningAnnotationProposalV1[] =
    "active_learning_annotation_proposal_v1";
inline constexpr char kActiveLearningRecollectionCancelV1[] =
    "active_learning_recollection_cancel_v1";
inline constexpr char kCollectionTaskRecollectionSettlementV1[] =
    "collection_task_recollection_settlement_v1";
// 采集任务与执行单管理（cv=17）：任务生命周期、固定 Episode 登记、重新核验、处置、
// 结项与重开都只经这一条 op 提交；未知子操作在 apply 内拒绝。
inline constexpr char kCollectionTaskV1[] = "collection_task_v1";
// 采集任务修订模型（cv=18）：不可变任务修订体、当前指针、修订作用域计数，以及迁移后
// 任务的常规写入。旧 cv=17 op 的请求与 apply 语义保持字节级不变。
inline constexpr char kCollectionTaskV2[] = "collection_task_v2";
// 采集任务→主动学习计划来源与人工计划反馈（cv=19）。
inline constexpr char kCollectionTaskPlanV1[] = "collection_task_plan_v1";
// 采集任务归属差异（cv=20）。
inline constexpr char kCollectionTaskAttributionV1[] = "collection_task_attribution_v1";
// 采集任务归属纠正（cv=21）。
inline constexpr char kCollectionTaskAttributionV2[] = "collection_task_attribution_v2";
// 采集任务执行单人工报告（cv=22）：回流 reported_done 的 attempt/saved/coverage。
inline constexpr char kCollectionTaskOrderReportV1[] = "collection_task_order_report_v1";
// 采集任务完成生命周期（cv=23）：pending_acceptance/resume/cancel 与 pending 回流提升。
inline constexpr char kCollectionTaskCompletionV1[] = "collection_task_completion_v1";
inline constexpr char kLineageImportState[] = "lineage_import_state";
inline constexpr char kLineageImportTransition[] = "lineage_import_transition";
inline constexpr char kLineageReportBlobRetire[] = "lineage_report_blob_retire";
inline constexpr char kLineageReportBlobRetireComplete[] =
    "lineage_report_blob_retire_complete";
inline constexpr char kLineageReportBlobAdoptScan[] = "lineage_report_blob_adopt_scan";
inline constexpr char kLineageReportBlobRetireScan[] = "lineage_report_blob_retire_scan";
inline constexpr char kLineageReportBlobRetireGateActivateV1[] =
    "lineage_report_blob_retire_gate_activate_v1";
inline constexpr char kLineageQueryPublish[] = "lineage_query_publish";
inline constexpr char kLineageQueryPurge[] = "lineage_query_purge";
// cv24 报告清理：与 cv11 `lineage_query_purge` 同形输入，但在墓碑之外**同批**递减
// reports 配额。旧 cv11 路径保持原字节语义（只写墓碑），混跑/旧日志重放不受影响。
inline constexpr char kLineageQueryPurgeV2[] = "lineage_query_purge_v2";
// cv27：OpenAI 官方端点配置写入。只允许管理员会话；密钥不进入命令、存储或日志。
inline constexpr char kAiConfigSetV1[] = "ai_config_set_v1";
// cv27：AI 任务创建。正式写要求 annotation.edit/quality.review 与项目会话；当前外部
// POST 仍 fail-closed，命令仅供内部准入路径与测试。
inline constexpr char kAiTaskCreateV1[] = "ai_task_create_v1";
// cv27：AI 执行领取与单次 begin-call 授权；只接受专用项目 worker 身份。
inline constexpr char kAiTaskClaimV1[] = "ai_task_claim_v1";
inline constexpr char kAiWindowBeginCallV1[] = "ai_window_begin_call_v1";
// cv27：窗口失败/未知成本/耗尽结果与任务 FAILED 终结；成功语义仍未开放。
inline constexpr char kAiWindowResultV1[] = "ai_window_result_v1";
inline constexpr char kAiTaskExpireV1[] = "ai_task_expire_v1";
// cv28：全局 AI 能力开关写入（管理员会话 + revision CAS）。
inline constexpr char kAiFeatureSetV1[] = "ai_feature_set_v1";
// cv28：项目 AI Worker 登记与更新；服务会话身份由认证层派生，客户端只能提交 user/project。
inline constexpr char kAiWorkerRegisterV1[] = "ai_worker_register_v1";
inline constexpr char kAiWorkerUpdateV1[] = "ai_worker_update_v1";
// cv28：显式选择 protocol/output_mode 的配置写入；cv27 `ai_config_set_v1` 语义保持不变。
inline constexpr char kAiConfigSetV2[] = "ai_config_set_v2";
// cv34：追加 reasoning_effort/context_window_tokens/max_output_window_tokens 的配置写入；
// cv27/cv28 的既有字段与字节语义保持不变，密钥仍不进入白名单。
inline constexpr char kAiConfigSetV3[] = "ai_config_set_v3";
// cv29：携带服务端冻结执行描述符的隔离任务创建；cv27 形状不变。
inline constexpr char kAiTaskCreateV2[] = "ai_task_create_v2";
// cv30：把已持久化 AI 成功候选以服务端解析结果写入标注草稿，并同批写草稿级 ai_sources。
// 请求只含 task_id/suggestion_ids/租约/草稿修订号；候选内容、事件 ID 与来源均由 apply 从
// 复制状态解析，不接受客户端自带事件正文或来源。只追加，不替换人工事件。
inline constexpr char kAiAnnotationImportV1[] = "ai_annotation_import_v1";
// cv31：带来源的草稿保存；只接受服务端已持久化的 ai_sources，客户端只能提交事件、
// 可选 closed ai_edit_reasons 与租约/修订。对非 AI 草稿不使用本 op。
inline constexpr char kPutAnnotationDraftAi[] = "put_annotation_draft_ai";
// cv32：带来源的正式提交；复用既有 publish/QC/幂等，并在同一批追加采纳事实。
inline constexpr char kSubmitAnnotationEpisodeAi[] = "submit_annotation_episode_ai";
// cv33：生产单项目 AI 激活写入/撤销；记录材料变化需新 authorization generation。
inline constexpr char kAiProjectActivationSetV1[] = "ai_project_activation_set_v1";
inline constexpr char kAiProjectActivationDisableV1[] = "ai_project_activation_disable_v1";
// cv33：专用 Worker 凭据签发/撤销；命令只带摘要，明文令牌仅在创建响应出现一次。
inline constexpr char kAiWorkerCredentialIssueV1[] = "ai_worker_credential_issue_v1";
inline constexpr char kAiWorkerCredentialRevokeV1[] = "ai_worker_credential_revoke_v1";
// cv35：QC 专用 Worker 凭据签发；与标注 cv33 op 分离，避免混合版本错误接受 QC-only 记录。
inline constexpr char kAiWorkerCredentialIssueQcV1[] = "ai_worker_credential_issue_qc_v1";
// cv36：整段 QC 专用凭据签发；只在当前 QC 记录为宽策略时使用。
inline constexpr char kAiWorkerCredentialIssueQcEpisodeV1[] =
    "ai_worker_credential_issue_qc_episode_v1";
// cv37：三路同步整段 QC 专用凭据签发；只在当前 QC 记录为 camera_keys 策略时使用。
inline constexpr char kAiWorkerCredentialIssueQcSyncEpisodeV1[] =
    "ai_worker_credential_issue_qc_sync_episode_v1";
// cv33：生产任务创建；绑定激活记录的材料摘要与 authorization generation。
inline constexpr char kAiTaskCreateProductionV1[] = "ai_task_create_prod_v1";
// cv33：生产 AI 来源导入；复用 applyAiAnnotationImport 的精确生产政策复核。
inline constexpr char kAiAnnotationImportProdV1[] = "ai_annotation_import_prod_v1";
// cv35：独立 QC 项目激活写入/撤销与生产 QC 任务创建；不与标注 cv33 op 共用。
inline constexpr char kAiProjectActivationSetQcV1[] = "ai_project_activation_set_qc_v1";
inline constexpr char kAiProjectActivationDisableQcV1[] = "ai_project_activation_disable_qc_v1";
inline constexpr char kAiTaskCreateQcV1[] = "ai_task_create_qc_v1";
// cv36：整段 Episode QC（window_us>5s）激活/停用与任务创建。
inline constexpr char kAiProjectActivationSetQcEpisodeV1[] =
    "ai_project_activation_set_qc_episode_v1";
inline constexpr char kAiProjectActivationDisableQcEpisodeV1[] =
    "ai_project_activation_disable_qc_episode_v1";
inline constexpr char kAiTaskCreateQcEpisodeV1[] = "ai_task_create_qc_episode_v1";
// cv37：三路同步整段 QC（camera_keys，最多 20s，冻结全部标注）激活/停用与任务创建。
inline constexpr char kAiProjectActivationSetQcSyncEpisodeV1[] =
    "ai_project_activation_set_qc_sync_episode_v1";
inline constexpr char kAiProjectActivationDisableQcSyncEpisodeV1[] =
    "ai_project_activation_disable_qc_sync_episode_v1";
inline constexpr char kAiTaskCreateQcSyncEpisodeV1[] =
    "ai_task_create_qc_sync_episode_v1";
// 血缘维护族（cv=24）。单个 op、多 action：报告配额校正、导入租约续期与退役 building
// 代回收共用同一 apply 分支，未知 action 在 apply 内拒绝。
inline constexpr char kLineageMaintenanceV1[] = "lineage_maintenance_v1";
// cv46：血缘投影命令族。begin 由公开重建 API 以 admin 提交；page/finish/retire 由
// 同步公开路径或系统维护以 internal 提交。
inline constexpr char kLineageProjectionV1[] = "lineage_projection_v1";
// cv47：Phase A report Blob 独立命令族。gate 激活是全局管理动作；stage/chunk-commit/
// publish 由只读 trace/impact 路由在 gate 启用后提交（仍沿用 data.read 授权）；purge 是
// data.manage。每个 op 在 apply 内重新校验精确 gate/fence/幂等身份。
inline constexpr char kLineageReportBlobGateActivateV1[] =
    "lineage_report_blob_gate_activate_v1";
inline constexpr char kLineageReportBlobStageV1[] = "lineage_report_blob_stage_v1";
inline constexpr char kLineageReportBlobChunkCommitV1[] =
    "lineage_report_blob_chunk_commit_v1";
inline constexpr char kLineageReportBlobPublishV1[] = "lineage_report_blob_publish_v1";
inline constexpr char kLineageReportBlobPurgeV1[] = "lineage_report_blob_purge_v1";
/**
 * @brief 创建不可变项目质量配置（cv=10）。
 * @param jsConfig 配置正文；apply 再次校验并据此重算摘要与 config_id。
 * @param strActorId 受信入口解析出的操作者用户 ID；apply 复核权限。
 * @param strSessionDigest 操作者会话摘要；apply 复核会话仍然有效。
 * @param strCreatedAt RFC3339 创建时刻，由受信入口写入（apply 不读时钟）。
 * @param i64NowMs 受信入口取的本机毫秒时间，用于 apply 内会话有效期复核。
 * @param strIdempotencyTenant 幂等记录租户；空串与空键表示不写幂等记录。
 * @param strIdempotencyKey 幂等键；与指纹一起用于同编号重放与冲突判定。
 * @param strIdempotencyFingerprint 请求指纹（规范化 JSON 的 SHA-256）。
 */
std::string encodeCreateQualityProjectConfig(const std::string &strProjectId, const Json &jsConfig,
                                             const std::string &strActorId,
                                             const std::string &strSessionDigest,
                                             const std::string &strCreatedAt, int64_t i64NowMs,
                                             const std::string &strIdempotencyTenant,
                                             const std::string &strIdempotencyKey,
                                             const std::string &strIdempotencyFingerprint);
/**
 * @brief 启用或暂停项目质量配置（cv=10）。
 * @param u64ExpectedRevision 调用方看到的激活记录修订号；apply 内 CAS，不匹配即冲突。
 * @param bEnabled true 启用（要求配置存在且摘要一致）；false 暂停（只翻转开关）。
 * @param strUpdatedAt RFC3339 变更时刻，由受信入口写入（apply 不读时钟）。
 * @note 暂停不清空 config_id/config_digest：恢复启用时仍指向同一份不可变配置。
 */
std::string encodeSetQualityProjectActivation(
    const std::string &strProjectId, uint64_t u64ExpectedRevision, bool bEnabled,
    const std::string &strConfigId, const std::string &strConfigDigest,
    const std::string &strActorId, const std::string &strSessionDigest,
    const std::string &strUpdatedAt, int64_t i64NowMs, const std::string &strIdempotencyTenant,
    const std::string &strIdempotencyKey, const std::string &strIdempotencyFingerprint);
/**
 * @brief 条件更新血缘功能开关（cv=11）。
 * @param u64ExpectedRevision 调用方看到的修订号；0 表示首次创建。
 * @note apply 不读时钟；\p strUpdatedAt 仅作为记录字段由入口固化。
 */
std::string encodeLineageAdmin(bool bEnabled, uint64_t u64ExpectedRevision,
                               const std::string &strUpdatedAt, int64_t i64NowMs,
                               const std::string &strIdempotencyTenant = std::string(),
                               const std::string &strIdempotencyKey = std::string(),
                               const std::string &strIdempotencyFingerprint = std::string());
/**
 * @brief 一次性激活全局 atomic_outbox marker（cv=45）。
 *
 * @param u64ExpectedRevision 当前功能记录 revision；apply 内严格 CAS。
 * @param bEnabled 同一批次写入的功能开关值；marker 可与 enabled=false 共存。
 * @param u64LeaderTerm/u64LeaderEpoch/u64ExpectedConfIndex 提交侧同步探测时的
 *        Leader 身份与已提交配置索引；最终 append 围栏据此拒绝换任/配置变化。
 * @note apply 不读时钟；\p strUpdatedAt 仅作为记录字段由入口固化。
 */
std::string encodeLineageAtomicOutboxActivate(
    bool bEnabled, uint64_t u64ExpectedRevision, const std::string &strUpdatedAt,
    int64_t i64NowMs, uint64_t u64LeaderTerm, uint64_t u64LeaderEpoch,
    uint64_t u64ExpectedConfIndex, const std::string &strIdempotencyTenant,
    const std::string &strIdempotencyKey, const std::string &strIdempotencyFingerprint);
/**
 * @brief 激活 Phase A report Blob gate（cv=47，固定独立 op）。
 *
 * @param strExpectedMode `absent` 或 `exact`；`exact` 时 \p strExpectedValue 必须是当前
 *        marker 的原始字节（严格 CAS；损坏/异值一律冲突）。
 * @param strActivationId 32hex 激活身份；同幂等键重试必须保持不变。
 * @param strFingerprint 64hex 规范化激活输入指纹；写入 marker 与回执供严格回放。
 * @param u64LeaderTerm/u64LeaderEpoch/u64ExpectedConfIndex 提交侧同步探测的 Leader 身份与
 *        已提交配置索引；最终 append 围栏据此拒绝换任/配置变化。
 */
std::string encodeLineageReportBlobGateActivate(
    const std::string &strExpectedMode, const std::string &strExpectedValue,
    const std::string &strActivationId, const std::string &strFingerprint, int64_t i64NowMs,
    uint64_t u64LeaderTerm, uint64_t u64LeaderEpoch, uint64_t u64ExpectedConfIndex,
    const std::string &strIdempotencyTenant, const std::string &strIdempotencyKey);
/** @brief STAGE 命令（cv=47）：正文由受信路由构造，apply 重新校验全部身份/fence。 */
std::string encodeLineageReportBlobStage(Json jsFields);
/** @brief 精确 chunk inventory 登记（cv=47）；不使用普通代际分配路径。 */
std::string encodeLineageReportBlobChunkCommit(Json jsFields);
/** @brief PUBLISH（cv=47）：携带 durable 副本证明与 v2 回执头。 */
std::string encodeLineageReportBlobPublish(Json jsFields);
/** @brief 逻辑 PURGE（cv=47）：只写墓碑/配额/typed owner，不物理删除。 */
std::string encodeLineageReportBlobPurge(Json jsFields);
/**
 * @brief 登记一批已规范化的 native_fact（内部命令）。
 * @param vFacts 已通过 lineage::normalizeNativeFact 的事实；apply 再次校验。
 * @param u64CommandVersion 编码版本：缺省保持历史 cv=11；传
 *        cmd::kStateConsistencyCommandVersion 时显式写 cv=26，apply 走批内一致视图。
 */
std::string encodeLineageIngest(const std::string &strProjectId, const std::vector<Json> &vFacts,
                                const std::string &strCreatedAt,
                                uint64_t u64CommandVersion = kLineageCommandVersion);
/**
 * @brief 提交一次导入批（cv=11）：任务、逐项初始状态与已解析记录同批写入。
 * @param vRecords 已由 Leader 读取文件并解析出的记录（payload/subject/links）。
 * @param vItems   与索引顺序一致的逐项计划；record_index 指向 vRecords，-1 表示无记录。
 */
std::string encodeLineageImportCommit(const std::string &strProjectId,
                                      const std::string &strImportId,
                                      const std::string &strTransferId, const Json &jsSourceRef,
                                      const std::string &strCreatedAt, const Json &vRecords,
                                      const Json &vItems,
                                      uint64_t u64ExpectedEpoch = 0);
/** @brief 矛盾组人工决定（cv=11）：CAS revision、追加历史并推进登记序号。 */
std::string encodeLineageConflictResolve(const std::string &strProjectId,
                                         const std::string &strConflictId,
                                         uint64_t u64ExpectedRevision,
                                         const std::string &strDecision,
                                         const Json &jsSelectedSha256,
                                         const std::string &strReason,
                                         const std::string &strActorId,
                                         const std::string &strRecordedAt);
/**
 * @brief 外部取消/重试导入任务：action=cancel|retry。
 *
 * 新编码显式写 cv=26，并同时携带用户观察到的 expected_revision 与内部
 * import_meta.epoch；apply 在同一裁决内分别 CAS。历史 cv11 日志仍按旧语义重放。
 */
std::string encodeLineageImportTransition(const std::string &strProjectId,
                                          const std::string &strImportId,
                                          const std::string &strAction,
                                          uint64_t u64ExpectedRevision,
                                          uint64_t u64ExpectedEpoch,
                                          const std::string &strActorId, const std::string &strNow);
/**
 * @brief 导入任务状态推进（内部）：enqueue / claim / finish / fail。
 * @param strAction enqueue 写 QUEUED；finish 写 SUCCEEDED/PARTIAL 并落记录与逐项；
 *                  fail 写 FAILED。
 * @param u64CommandVersion 缺省保持历史 cv=11；finish 的新写方传
 *        cmd::kStateConsistencyCommandVersion，apply 以实际逐项裁决生成回执。
 */
std::string encodeLineageImportState(const std::string &strProjectId,
                                     const std::string &strImportId,
                                     const std::string &strAction, const Json &jsTask,
                                     const Json &jsRecords, const Json &jsItems,
                                     uint64_t u64ExpectedEpoch,
                                     uint64_t u64CommandVersion = kLineageCommandVersion);
/**
 * @brief 内部排空待复核队列：项目 + 本轮上限 + 触发时刻。
 *
 * 新编码显式写 cv=26，apply 走只结清实际裁决项、同批持久化的 consistent 路径；
 * 历史 cv11 日志仍走旧 processReviewQueue。
 */
std::string encodeLineageReviewDrain(const std::string &strProjectId, size_t nLimit,
                                     const std::string &strNow);
/** @brief 确认已投影的 outbox 条目（cv=11，内部维护）；写入已处理墓碑。 */
std::string encodeLineageOutboxAck(const std::string &strProjectId, const Json &vOutboxIds);
/** @brief 保存补登记维护任务（cv=11，内部维护）；扫描在 Leader 完成后提交。 */
std::string encodeLineageBackfillTask(const std::string &strProjectId, const Json &jsTask);
/** @brief 分阶段重建：prepare/process/finish（cv=11，内部维护）。 */
std::string encodeLineageRebuildPhase(const std::string &strProjectId,
                                      const std::string &strRebuildId,
                                      const std::string &strPhase, uint64_t u64Cursor,
                                      uint64_t u64Batch, const std::string &strNow);
/** @brief 从规范事实重建实体/边索引（cv=11，内部维护）。 */
std::string encodeLineageRebuild(const std::string &strProjectId, const std::string &strRebuildId,
                                 const std::string &strCreatedAt,
                                 const std::string &strCompletedAt);
/** @brief 发布固定水位报告（cv=11，正文走 Blob）：头部与 Blob 引用进入命令。 */
std::string encodeLineageQueryPublishBlob(const std::string &strProjectId,
                                          const std::string &strQueryId,
                                          const std::string &strReportBlobId,
                                          const std::string &strReportSha256,
                                          const Json &jsHeader, const std::string &strObservedAt);
/** @brief 发布固定水位报告（cv=11）；报告正文与摘要进入同一命令。 */
std::string encodeLineageQueryPublish(const std::string &strProjectId,
                                      const std::string &strQueryId, const Json &jsReport,
                                      const std::string &strObservedAt);
/** @brief 清理报告（cv=11）：expected_revision CAS 后写墓碑。 */
std::string encodeLineageQueryPurge(const std::string &strProjectId,
                                    const std::string &strQueryId,
                                    uint64_t u64ExpectedRevision, const std::string &strReason,
                                    const std::string &strPurgedAt);
/** @brief cv24 清理：墓碑与 reports 计数递减同批落盘；旧 cv11 路径不变。 */
std::string encodeLineageQueryPurgeV2(const std::string &strProjectId,
                                      const std::string &strQueryId,
                                      uint64_t u64ExpectedRevision, const std::string &strReason,
                                      const std::string &strPurgedAt);
// ---- （cv=24）血缘维护族 ----
//
// 所有动作都只携带判定输入，apply 不读时钟、本机配置或 Raft 任期：
//   - reconcile_report_quota：按项目前缀重新统计**逻辑可见**报告数（purged=false）并覆盖
//     配额计数；旧墓碑只计为不可见，不复活、不删除报告键。
//   - renew_import_lease：Leader 心跳续期；epoch/attempt 必须仍是当前值，term 单调不减。
//   - reclaim_generation：只回收**退役 building 代**（staging 前缀），不删除 canonical
//     实体/边；要求 building 指针为空且没有 RUNNING 的 REBUILD 任务。
std::string encodeLineageReconcileReportQuota(const std::string &strProjectId,
                                              const std::string &strNow,
                                              const std::string &strReason);
std::string encodeLineageRenewImportLease(const std::string &strProjectId,
                                          const std::string &strImportId, uint64_t u64ExpectedEpoch,
                                          uint64_t u64ExpectedAttempt, uint64_t u64Term,
                                          uint64_t u64NowMs, uint64_t u64LeaseMs);
/**
 * @brief cv24 租约终结：finish/fail 必须同时通过 epoch/attempt/term 与已签发截止时间围栏。
 *
 * - `expected_lease_until_ms` 是调用方持有的一次性签发截止时间；与副本内值不等即拒绝，
 *   防止旧 worker 在续期/接管后仍终结任务。
 * - `now_ms <= lease_until_ms` 在 apply 内复核；过期即 `lineage_lease_expired`。
 */
std::string encodeLineageCompleteImportLease(const std::string &strProjectId,
                                             const std::string &strImportId,
                                             const std::string &strOutcome, const Json &jsTask,
                                             const Json &jsRecords, const Json &jsItems,
                                             uint64_t u64ExpectedEpoch, uint64_t u64ExpectedAttempt,
                                             uint64_t u64Term, uint64_t u64ExpectedLeaseUntilMs,
                                             uint64_t u64NowMs);
std::string encodeLineageReclaimGeneration(const std::string &strProjectId,
                                           uint64_t u64TargetGeneration, uint64_t u64ExpectedActive,
                                           uint64_t u64ExpectedBuilding, uint64_t u64Term,
                                           uint64_t u64MaxKeys, const std::string &strNow);
// 注册用户：状态机内校验用户名唯一后写入 user/id 与 user/name 两个键。
// 登录时升级低参数口令哈希（§3.3）：expected_old_hash 用于 CAS。
inline constexpr char kUpdateWebPasswordHash[] = "update_web_password_hash";
std::string encodeUpdateWebPasswordHash(const std::string &strUserId,
                                        const std::string &strNewHash,
                                        const std::string &strExpectedOldHash);
std::string encodeCreateWebUser(const std::string &strUserId, const std::string &strUsername,
                                const std::string &strUsernameNormalized,
                                const std::string &strPasswordHash,
                                const std::string &strDisplayName, int64_t i64CreatedAtMs,
                                bool bAdmin = false);
/** @brief 授予或更新项目权限（can_write）。 */
std::string encodeSetWebUserProject(const std::string &strUserId, const std::string &strProjectId,
                                    bool bCanWrite);
/** @brief 创建会话：写 web-session/<digest>。i64CreatedAtMs 由命令携带（确定性）。 */
std::string encodeCreateWebSession(const std::string &strDigest, const std::string &strUserId,
                                   const std::string &strProjectId, const std::string &strKind,
                                   const std::string &strScope, int64_t i64CreatedAtMs,
                                   int64_t i64AbsoluteExpiresMs, const std::string &strCsrfDigest);
/** @brief 刷新 last_seen_at（仅当距上次超过 60 秒，由 apply 依据命令带入的时间戳判定）。 */
std::string encodeTouchWebSession(const std::string &strDigest, int64_t i64NowMs);
std::string encodeSelectWebProject(const std::string &strDigest, const std::string &strProjectId);
/** @brief cv39 切换项目：apply 内确定性复核项目存在；旧 op 字节语义不变。 */
std::string encodeSelectWebProjectV2(const std::string &strDigest,
                                     const std::string &strProjectId);
std::string encodeRenewWebCsrf(const std::string &strDigest, const std::string &strCsrfDigest);
std::string encodeRevokeWebSession(const std::string &strDigest);
std::string encodeRecordLoginAttempt(const std::string &strDimension, const std::string &strSubject,
                                     int64_t i64NowMs, int nMaxCount);
std::string encodeClearLoginAttempt(const std::string &strDimension, const std::string &strSubject);
/**
 * @brief 登录成功后清零失败计数：限流窗口与用户失败计数、锁定截止时间一次原子清理。
 * @note 调用方必须检查提交结果，失败时记指标与告警日志。
 */
std::string encodeClearLoginState(const std::string &strDimension, const std::string &strSubject,
                                  const std::string &strUserId);
/**
 * @brief 登录失败计数加一；达上限时由 apply 依据携带的时间戳设置锁定。
 *
 * 计数在 apply 内自增（Raft 串行化保证原子），命令不携带"新计数"：Leader 的陈旧读会丢
 * 更新。
 */
std::string encodeRecordWebLoginFailure(const std::string &strUserId, int nMaxFailures,
                                        int64_t i64LockSeconds, int64_t i64NowMs);
/**
 * @brief 登录失败路径统一：以规范化用户名为键定位当前记录，apply 核验 expected 身份与口令
 *        哈希摘要后再计数。
 *
 * 载荷不复制口令、会话值或未哈希口令，只带不可逆摘要。
 */
std::string encodeRecordLoginFailureV2(const std::string &strUsernameNormalized, int64_t i64NowMs,
                                       const std::string &strExpectedUserId,
                                       const std::string &strExpectedPasswordHashDigest,
                                       bool bPasswordVerified, int nMaxFailures,
                                       int64_t i64LockSeconds);
/** @brief 成功登录清零失败计数（§8.3）：清用户记录里的连续失败计数与锁定截止时间。 */
std::string encodeClearWebLoginFailures(const std::string &strUserId);
/**
 * @brief 限流记录回收（维护循环经 Raft 提交）：删除指定维度的 login-attempt 记录。
 *
 * 携带扫描时看到的窗口起点，apply 内不匹配即跳过（GC 不得删新鲜数据）。
 */
std::string encodeDeleteLoginAttempt(const std::string &strDimension, const std::string &strSubject,
                                     int64_t i64ExpectedWindowStartMs);
// 幂等记录回收（保留期，api.md 幂等约定）：删除指定（租户, 键）的记录；携带扫描时看到的
// 创建时间，apply 内不匹配即跳过（GC 不得删期间被重写的记录）。
// 回收已过期/已撤销的 Web 会话（§8）：expected_last_seen_at_ms 用于 CAS。
inline constexpr char kDeleteWebSession[] = "delete_web_session";
std::string encodeDeleteWebSession(const std::string &strSessionKey,
                                   int64_t i64ExpectedLastSeenAtMs);
std::string encodeDeleteIdempotency(const std::string &strTenant, const std::string &strKey,
                                    int64_t i64ExpectedCreatedAtMs);
/**
 * @brief 管理记录保留期回收（cv=3，内部维护命令；维护循环经 Raft 提交）。
 *
 * - reclaim_adminop：携带 Leader 观察到的快照边界切片（boundary_index）与安全余量
 *   （safety_margin）。apply 只删除"记录里的 apply_index + safety_margin <=
 *   boundary_index"的去重记录。判定输入全部随命令走，apply 不读本机快照边界，各节点结果
 *   一致。
 * - prune_admin_audit：携带截断时刻（cutoff_ms）与保留天数（retention_days，必须 > 0）。
 *   apply 只删除 now_ms <= cutoff_ms 的审计记录；删不掉的（时间不可解析或未过期）保留。
 */
std::string encodeReclaimAdminOp(const std::vector<std::string> &vAdminOpIds,
                                 uint64_t u64BoundaryIndex, uint64_t u64SafetyMargin,
                                 int64_t i64NowMs);
std::string encodePruneAdminAudit(const std::vector<std::string> &vAdminOpIds, int64_t i64CutoffMs,
                                  int64_t i64RetentionDays, int64_t i64NowMs);

// ---- 时间标注（docs/lerobot-annotation-design.md §4.4/§6）----
/**
 * @brief 工作区写入：携带完整记录 JSON（含 Leader 取的 updated_at_ms）。
 * @note apply 用状态机内 source_version（首次准备时固定）裁决，避免并发准备覆盖来源版本。
 */
std::string encodePutAnnotationWorkspace(const std::string &strProjectId,
                                         const std::string &strPackageId,
                                         const std::string &strWorkspaceJson,
                                         const std::string &strExpectedRawDigest,
                                         uint64_t u64ExpectedPrepRevision);
/**
 * @brief 预览重绑（cv38）：把 READY 工作区从旧预览版本切到同包的下一个已发布版本。
 *
 * - 命令携带 Leader 已核验的不可变摘要与 CAS 期望值；apply 只复核状态机元数据与摘要字段，
 *   不读取 Blob 正文。
 * - 只覆盖工作区的 preview_version/index_blob_id/updated_at/prep_revision，其余字段原样保留。
 */
std::string encodeRebindAnnotationPreviewV1(
    const std::string &strProjectId, const std::string &strPackageId,
    const std::string &strPreviewPackageId, uint64_t u64ExpectedPreviewVersion,
    uint64_t u64PreviewVersion, const std::string &strExpectedIndexBlobId,
    const std::string &strNewIndexBlobId, uint64_t u64ExpectedPrepRevision,
    const std::string &strExpectedRawDigest, const std::string &strSourcePackageId,
    uint64_t u64SourceVersion, const std::string &strOldManifestDigest,
    const std::string &strNewManifestDigest, const std::string &strOldIndexSha256,
    const std::string &strNewIndexSha256, int64_t i64NowMs);
/** @brief 标签集 CAS 写入：expected_revision 必须等于当前 revision（§5）。 */
std::string encodePutAnnotationLabels(const std::string &strProjectId, uint64_t u64ExpectedRevision,
                                      const std::string &strLabelsJson);
/** @brief 领取：轮换令牌摘要，写租约与到期时间（时间戳由命令携带）。 */
std::string encodeClaimAnnotationEpisode(const std::string &strProjectId,
                                         const std::string &strPackageId, uint64_t u64EpisodeIndex,
                                         const std::string &strUserId,
                                         const std::string &strLeaseDigest,
                                         int64_t i64LeaseExpiresMs, int64_t i64NowMs,
                                         const std::string &strEpisodeJson);
/** @brief 续租：同一令牌摘要（常量时间比较在 apply 内）前提下延长到期时间。 */
std::string encodeRenewAnnotationLease(const std::string &strProjectId,
                                       const std::string &strPackageId, uint64_t u64EpisodeIndex,
                                       const std::string &strLeaseDigest,
                                       int64_t i64LeaseExpiresMs, int64_t i64NowMs);
/** @brief 释放：校验令牌摘要后清空租约（不修改草稿）。 */
std::string encodeReleaseAnnotationLease(const std::string &strProjectId,
                                         const std::string &strPackageId, uint64_t u64EpisodeIndex,
                                         const std::string &strLeaseDigest);
/** @brief 草稿保存：校验令牌与 expected_revision，原子递增修订号并写草稿（§4.2）。 */
std::string encodePutAnnotationDraft(const std::string &strProjectId,
                                     const std::string &strPackageId, uint64_t u64EpisodeIndex,
                                     const std::string &strLeaseDigest, uint64_t u64ExpectedRevision,
                                     const std::string &strEventsJson,
                                     const std::string &strEpisodeJson, int64_t i64NowMs);
/**
 * @brief AI 候选写入草稿（cv30，`ai_annotation_import_v1`）。
 *
 * 请求只带任务 ID 与候选 ID；事件正文、确定性事件 ID、来源记录与合并后的草稿都由 apply
 * 从复制状态（任务/窗口/成功结果/标签/草稿）解析，不接受客户端自带。时间与限额由 Leader
 * 放进命令，apply 不读时钟与本机配置。
 *
 * @param vSuggestionIds 1..100 个唯一 32 位小写十六进制候选 ID。
 * @param u64MaxEvents 合并后事件数上限（Leader 取本机配置后固化）。
 * @param u64MaxNoteBytes 备注字节上限（同上）。
 * @param u64MaxDraftBytes 合并后草稿 JSON 字节上限（同上）。
 * @param u64EpisodeDurationUs episode 时长；0 表示未知。
 */
std::string encodeAiAnnotationImport(
    const std::string &strProjectId, const std::string &strPackageId,
    uint64_t u64EpisodeIndex, const std::string &strLeaseDigest, uint64_t u64ExpectedRevision,
    const std::string &strTaskId, const std::vector<std::string> &vSuggestionIds,
    uint64_t u64MaxEvents, uint64_t u64MaxNoteBytes, uint64_t u64MaxDraftBytes,
    uint64_t u64EpisodeDurationUs, const std::string &strIdempotencyKey,
    const std::string &strFingerprint, int64_t i64IdempotencyCreatedAtMs, int64_t i64NowMs);
/**
 * @brief 带来源的草稿保存（cv31，`put_annotation_draft_ai`）。
 *
 * 不接受客户端 ai_sources；apply 读取该 episode 已持久化来源并用纯对账器维护状态。
 * `strEditReasonsJson` 是可选 `{event_id:reason}` 对象文本。
 */
std::string encodePutAnnotationDraftAi(
    const std::string &strProjectId, const std::string &strPackageId,
    uint64_t u64EpisodeIndex, const std::string &strLeaseDigest, uint64_t u64ExpectedRevision,
    const std::string &strEventsJson, const std::string &strEpisodeJson,
    const std::string &strEditReasonsJson, uint64_t u64MaxEvents, uint64_t u64MaxNoteBytes,
    uint64_t u64MaxDraftBytes, uint64_t u64EpisodeDurationUs, int64_t i64NowMs);
/**
 * @brief 独立审核记录：Leader 填好正文（review_id、reviewer_id、decision 等），apply 校验
 *        租约与 qc_stale 后分配 review_seq 并落盘（与 episode 记录的 review_seq 同一次
 *        apply）。
 * @note 标注路径由 Leader 按本机配置确定性算出后随命令携带：apply 内不得读配置重新计算，
 *       否则 ANNOTATION_PATH_PREFIX 不同的副本会对同一条日志算出不同的 qc_stale 判定
 *       （分叉）。
 */
std::string encodePutAnnotationReview(const std::string &strProjectId,
                                      const std::string &strPackageId, uint64_t u64EpisodeIndex,
                                      const std::string &strLeaseDigest,
                                      const std::string &strAnnotationPath,
                                      const std::string &strLegacyAnnotationPath,
                                      const std::string &strReviewJson,
                                      const std::string &strIdempotencyKey,
                                      const std::string &strFingerprint,
                                      int64_t i64IdempotencyCreatedAtMs, int64_t i64NowMs);

/**
 * @brief 提交：在单个 apply 内合并 Manifest、分配并发布新版本、推进发布头、更新 episode
 *        发布版本、清空草稿与租约并写幂等记录（§6 第 4 步）。
 *
 * - 源包发布头与 episode 发布版本在 apply 内二次校验。
 * - created_at、submission_id 与 Manifest 条目上限由 Leader 携带：apply 内不读时钟、不取
 *   随机数、不读本机配置（store-design §3）。
 */
std::string encodeSubmitAnnotationEpisode(const std::string &strProjectId,
                                          const std::string &strPackageId,
                                          uint64_t u64EpisodeIndex,
                                          const std::string &strLeaseDigest,
                                          uint64_t u64DraftRevision,
                                          uint64_t u64BasePublishedVersion,
                                          uint64_t u64ExpectedLatestVersion,
                                          const std::string &strExpectedRawDigest,
                                          const std::string &strAnnotationPath,
                                          const std::string &strLegacyAnnotationPath,
                                          const std::string &strReviewJson,
                                          const std::string &strAnnotatorId,
                                          const std::string &strBlobId, uint64_t u64BlobSize,
                                          const std::string &strBlobSha256,
                                          const std::string &strPublishedAt,
                                          const std::string &strCreatedAt,
                                          const std::string &strSubmissionId,
                                          uint64_t u64MaxManifestEntries,
                                          const std::string &strIdempotencyKey,
                                          const std::string &strFingerprint,
                                          int64_t i64IdempotencyCreatedAtMs, int64_t i64NowMs);

std::string encodePutObject(const ObjectRecord &record);
std::string encodeDeleteObject(const std::string &strObjectId, uint64_t u64CommitIndex);
/**
 * @brief 块提交。
 *
 * - 可选 strChunkRefObjectId/nChunkRefIndex：装配路径逐块提交时同时写独立的
 *   `object/<id>/chunk/<index>` ChunkRef 记录（同一 apply 日志条目），GC 的引用集合因此
 *   覆盖"装配中的已提交块"。
 * - 缺省（空/-1）不写，保持既有命令形状。
 */
std::string encodePutChunk(const ChunkRecord &record,
                           const std::string &strChunkRefObjectId = std::string(),
                           int nChunkRefIndex = -1,
                           const std::string &strUploadProjectId = std::string(),
                           const std::string &strUploadId = std::string(),
                           int nUploadPartNumber = -1);
/**
 * @brief 在写块文件之前分配代际（store-design §11 的"副本落盘与旧代际删除竞态窗口"）。
 *
 * - 代际由 Raft 状态机分配并持久（水位 `chunkgen/<chunk_id>`），返回
 *   {"generations":{"<chunk_id>":N,...}}。
 * - 调用方拿到 N 后写入文件并随 ReplicateChunk 下发，副本把它与实际文件绑定；删除时按
 *   "文件标记大于待回收代际则拒绝"判定，因此即使元数据尚未提交，在途的旧代际删除也不会
 *   删掉新副本。
 * - 同一对象的多个块合并为一条命令，摊薄 Raft 往返。
 */
std::string encodeAllocChunkGenerations(const std::vector<std::string> &vChunkIds);
std::string encodePutPackageVersion(const std::string &strPackageId, uint64_t u64Version,
                                     const std::string &strJson);
/**
 * @brief 条件写：仅当前状态为 strRequireState 时写入，否则 apply 返回 invalid_state。
 * @note 先读后写必须条件化：Leader 的预读可能已陈旧，并发发布会在预读之后推进状态。
 *
 * cv=3 字段级版本墓碑：只携带定位与 Leader 决定的时间戳，不携带版本正文。apply 以状态机
 * 当前记录为底写 DELETED/deleted_at，因此与 setManifest 或 publish 交错时不回写旧
 * Manifest，也不重设已经 DELETED/PURGED 的时间。
 */
std::string encodeDeletePackageVersion(const std::string &strProjectId,
                                       const std::string &strPackageId, uint64_t u64Version,
                                       const std::string &strDeletedAt);
/**
 * @brief 带标注工作区 raw 冻结检查的发布命令（cv=3）。
 *
 * 字段与 publish_version 相同；独立 op 名使它受 cv=3 提交侧门控保护（全集群具备 cv=3 才
 * 放行）。
 */
std::string encodePublishVersionV2(const std::string &strProjectId,
                                   const std::string &strPackageId, int nVersion,
                                   const std::string &strManifestDigest,
                                   const std::string &strVersionJson,
                                   const std::string &strPackageJson,
                                   const std::string &strIdempotencyKey);
/** @brief 按实际输入版本的清单授权 carry（cv=6），支持多代派生；历史 v2 判据保持不变。 */
std::string encodePublishVersionV3(const std::string &strProjectId,
                                   const std::string &strPackageId, int nVersion,
                                   const std::string &strManifestDigest,
                                   const std::string &strVersionJson,
                                   const std::string &strPackageJson,
                                   const std::string &strIdempotencyKey);
/** @brief 同上，额外携带与业务同批落盘的 outbox 条目（cv=11）。 */
std::string encodePublishVersionV3WithOutbox(const std::string &strProjectId,
                                             const std::string &strPackageId, int nVersion,
                                             const std::string &strManifestDigest,
                                             const std::string &strVersionJson,
                                             const std::string &strPackageJson,
                                             const std::string &strIdempotencyKey,
                                             const Json &jsLineageOutbox);
std::string encodePutPackageVersionIfState(const std::string &strPackageId, uint64_t u64Version,
                                           const std::string &strJson,
                                           const std::string &strRequireState);
std::string encodePutPackageMeta(const std::string &strPackageId, const std::string &strJson,
                                 const std::string &strIdempotencyTenant = std::string(),
                                 const std::string &strIdempotencyKey = std::string(),
                                 int nIdempotencyStatus = 201,
                                 const std::string &strIdempotencyResponse = std::string());
std::string encodePutToken(const std::string &strDigest, const std::string &strJson);
std::string encodePutIdempotency(const std::string &strTenant, const std::string &strKey,
                                  int nStatus, const std::string &strResponse);
std::string encodePutTask(const TaskRecord &record);
std::string encodePutConversion(const std::string &strTaskId, const std::string &strJson,
                                const std::string &strIdempotencyTenant = std::string(),
                                const std::string &strIdempotencyKey = std::string(),
                                int nIdempotencyStatus = 201,
                                const std::string &strIdempotencyResponse = std::string());
/** @brief 上传会话写入（含幂等）：幂等键已存在则 apply 返回缓存，不重复创建会话。 */
std::string encodePutUpload(const std::string &strUploadId, const std::string &strProjectId,
                            const std::string &strJson,
                            const std::string &strIdempotencyTenant,
                            const std::string &strIdempotencyKey, int nIdempotencyStatus,
                            const std::string &strIdempotencyResponse);
std::string encodeDeleteTask(const std::string &strTaskId);
/**
 * @brief 条件追加分片：状态机内按分片号校验后追加，不整份覆盖会话。
 *
 * - 同号同内容幂等，同号异内容 part_conflict；并发分片请求因此不会互相覆盖进度。
 * - 不携带会话正文：apply 以状态机内当前会话为准（命令里的陈旧快照会被覆盖）。
 */
std::string encodePutUploadPart(const std::string &strUploadId, const std::string &strProjectId,
                                int nPartNumber, uint64_t u64PartSize,
                                const std::string &strPartSha256);
std::string encodePutNode(const NodeRecord &record);
/**
 * @brief GC：移除块元数据（维护循环确认无对象引用后提交）。
 *
 * 本地副本文件由发起方另经 RPC 删除，不经 Raft（文件是节点本地状态）。
 */
std::string encodeDeleteChunk(const std::string &strChunkId);
/**
 * @brief 批量删除块：每项带调用方看到的代际，apply 内复核引用与代际后才真删。
 *
 * i64NowMs 由 Leader 放进命令：apply 不得读时钟（确定性）。
 */
std::string encodeDeleteChunks(const std::vector<std::pair<std::string, uint64_t>> &vChunks,
                               int64_t i64NowMs);
std::string encodePurgeChunkGc(const std::string &strChunkId);

// ---- （cv=3）跨节点 GC ----
// 一条待删块的声明（delete_chunks_v2 的 item）。
//
// m_strRecordDigest 是调用方看到的 chunk/<id> 原始存储值的 SHA-256（完整记录值 CAS）：代际
// 相同但记录内容变了（同内容并发重传、字段修正）同样算"变化"，apply 必须跳过而不是按旧
// 内容删。
struct ChunkGcDeleteItem {
    std::string m_strChunkId;
    uint64_t m_u64Generation = 0;
    std::string m_strRecordDigest;
};
/**
 * @brief 一次性启用新的跨节点 GC 协议（写 feature/chunk_gc_v2）。
 *
 * 单向命令：不提供关闭参数，apply 收到关闭意图即 invalid_request。已启用时幂等。
 */
std::string encodeEnableChunkGcV2();
/**
 * @brief 批量删除：复核代际、记录值摘要与引用后删块，并同批写墓碑与 pending 任务。
 *
 * - 在一个 WriteBatch 里删除满足条件的块，同批推进 max_gc。
 * - 变化或仍被引用的项记为 skipped。
 * - i64DeletedAtMs 由 Leader 提供（apply 不读时钟），为该批新墓碑与任务的删除时刻。
 */
std::string encodeDeleteChunksV2(const std::vector<ChunkGcDeleteItem> &vItems,
                                 int64_t i64DeletedAtMs);
/**
 * @brief 回填：按完整墓碑值 CAS 为存量墓碑补 pending 任务。
 *
 * - 每项 = (chunk_id, 调用方看到的完整墓碑值 JSON 文本)。
 * - 值不同则 skipped；同代已有不同任务则 pending_conflict（整条命令不落盘）。
 * - 保留墓碑里的原 deleted_at_ms，不凭回填时钟重新定龄。
 */
std::string encodeBackfillChunkGcPending(
    const std::vector<std::pair<std::string, std::string>> &vItems);
/**
 * @brief 完成：按预期任务完整值 CAS 删除指定代际的 pending。
 *
 * 仅当对应墓碑的四字段投影与任务一致（且无未知字段）时才同批清墓碑。
 */
std::string encodeCompleteChunkGcPending(const std::string &strChunkId, uint64_t u64Generation,
                                         const std::string &strExpectedTaskJson,
                                         const std::string &strTaskDigest);
/**
 * @brief 显式处置不可规范化墓碑（退出路径，cv=3）：人工确认后经 Raft 施加。
 *
 * - 每项 = (chunk_id, 调用方看到的完整墓碑值, 动作 delete|quarantine, 人工理由)。
 * - apply 只接受不可规范化的墓碑（可规范化的必须走回填），做完整值 CAS，并在同一批写
 *   只读处置记录 chunkgc_disposed/<id> 与删墓碑。
 * - 不动任何块文件。
 */
struct ChunkGcDisposalItem {
    std::string m_strChunkId;
    std::string m_strExpectedTombstone;  // 墓碑原文（完整值 CAS）
    std::string m_strAction;             // delete | quarantine
    std::string m_strReason;             // 人工理由（写进处置记录，便于事后审计）
};
std::string encodeDisposeChunkGcTombstone(const std::vector<ChunkGcDisposalItem> &vItems,
                                          int64_t i64DisposedAtMs);
/**
 * @brief GC：移除已完成数据回收的墓碑对象记录。
 *
 * 本命令不携带来源上下文，是无条件删除路径。safe_blob_gc 启用后它的 apply 会保守跳过（见
 * distributed_engine.cpp 的 kDeleteObject/kPurgeObject 注释）；回收流程改用
 * encodeDeleteObjectIfUnreferenced 与 encodePurgeObjectIfUnreferenced。
 */
std::string encodePurgeObject(const std::string &strObjectId);
// ---- （cv=3） ----
/** @brief 启用或停用 safe_blob_gc 复制功能标记（apply 内只写 feature/safe_blob_gc）。 */
std::string encodeEnableSafeBlobGc(bool bEnabled);
/**
 * @brief 启用或停用 conversion_cancel_resolution 复制功能标记（cv=3）。
 *
 * apply 内只写 feature/conversion_cancel_resolution。显式写 cv=3 与登记表一致，且让该命令
 * 在任何中转路径上也携带正确版本（提交侧门控据此拒绝混跑窗口里的提交）。
 */
std::string encodeEnableConversionCancelResolution(bool bEnabled);
/**
 * @brief 条件删除：来源版本仍为 DELETED 墓碑且该 Blob 无其它引用时，才写对象墓碑。
 *
 * 来源上下文由维护端携带：apply 不读时钟、不读本机配置，判据完全来自复制状态。
 */
std::string encodeDeleteObjectIfUnreferenced(const std::string &strObjectId,
                                             const std::string &strSourcePackageId,
                                             uint64_t u64SourceVersion);
/**
 * @brief 条件回收：同一来源上下文下，对象已是删除墓碑且复核后仍无引用时，移除对象记录与
 *        其反向索引键。
 */
std::string encodePurgeObjectIfUnreferenced(const std::string &strObjectId,
                                            const std::string &strSourcePackageId,
                                            uint64_t u64SourceVersion);
/**
 * @brief 翻转 chunkref 反向索引功能标记（cv=2）。
 *
 * - bEnabled 置索引维护开关，bBackfillComplete 置回填完成标志。
 * - encode 显式写 cv=2（见 minimumCommandVersionForOp），提交因此受 §5.8 提交侧门控：
 *   只有全集群都支持 cv=2 才放行。
 */
std::string encodeSetChunkRefIndexEnabled(bool bEnabled, bool bBackfillComplete);
// 反向索引补偿写的一条 owner：某块被谁引用。
// owner_kind = "o"（对象，owner_id = object_id）或 "s"（上传会话分片，
// project_id/upload_id 双段 owner，index 为分片号）。
struct ChunkRefOwner {
    std::string m_strChunkId;
    std::string m_strOwnerKind;
    std::string m_strOwnerId;    // kind=o 时是 object_id
    std::string m_strProjectId;  // kind=s 时是 project_id
    std::string m_strUploadId;   // kind=s 时是 upload_id
    uint32_t m_u32Index = 0;
};
/**
 * @brief repair_chunk_refs（cv=2）：回填或审计发现"主记录在、索引缺"时经 Raft 补写索引键。
 * @note apply 内以同键同值幂等重写（重放安全）；只补缺，不删多余。
 */
std::string encodeRepairChunkRefs(const std::vector<ChunkRefOwner> &vOwners);

// ---- （cv=3 §4.1） ----
/**
 * @brief 启用新索引 schema 并建立回填代次（cv=3）。
 *
 * 代次单调不减，apply 拒绝小于当前代次的请求。该命令即"启用之后的派生写规则"的复制边界：
 * 边界之后所有新增与修改引用都在同一批维护新索引，完成证明
 * （complete_chunkref_backfill_v2）只覆盖这个边界之后仍存在的旧来源。
 */
std::string encodeEnableChunkRefIndexV2(uint64_t u64Generation);
/**
 * @brief 代次补偿写：owner 携带 chunk_id、owner 键与 index。
 *
 * apply 必须按当前复制状态复核该 owner 仍声明这一引用后才补写：扫描结束到 apply 之间
 * owner 可能已被 purge，照命令直接写会留下"无人声明"的孤立索引（永久挡住该块的回收）。
 * 代次不匹配时整条命令跳过。
 */
std::string encodeRepairChunkRefsV2(uint64_t u64Generation,
                                     const std::vector<ChunkRefOwner> &vOwners);
/**
 * @brief 带预期代次的完成标记。
 *
 * apply 仅在当前 v2 代次等于 u64Generation 且已启用时置位；否则保持未完成（迟到的旧代次
 * 完成请求不得把新代次标成完整）。
 */
std::string encodeCompleteChunkRefBackfillV2(uint64_t u64Generation);
// 条件过期上传会话：仅当状态机内仍是 OPEN 且 expires_at 不晚于命令携带的 now_rfc3339 时才
// 置 EXPIRED。整份覆盖会丢掉并发写入的分片进度，甚至把已 COMPLETE 的会话改回 EXPIRED，
// 因此读改写的前置条件必须进状态机复核。
inline constexpr char kExpireUpload[] = "expire_upload";
/**
 * @brief 装配阶段与会话状态机：按命令携带的时间过期会话。
 *
 * - now_ms 与 assembling_ttl_ms 由 Leader 携带，apply 内不读时钟、不读本机配置
 *   （确定性）；缺省 -1 表示旧格式命令（只处理 OPEN），保持跨版本重放逐字节兼容。
 * - bForce 与 strReason（cv=3 边界之后才生效）：用于不可恢复的校验失败等"必须结束会话"
 *   的场景，由 Leader 显式强制过期并记录理由（首次仍维持原 HTTP 码，后续请求得到 410
 *   终态）。
 * - 缺省 false 与空串保持历史形状，边界之前的日志逐字节重放结果不变。
 */
std::string encodeExpireUpload(const std::string &strUploadId, const std::string &strProjectId,
                               const std::string &strNowRfc3339, int64_t i64NowMs = -1,
                               int64_t i64AssemblingTtlMs = -1, bool bForce = false,
                               const std::string &strReason = std::string());
// 装配开始：条件 CAS，当前会话须为 OPEN → ASSEMBLING，并记录
// assembling_started_ms（过期判定用）与 assembler_node_id（诊断用）。
// 时间戳由 Leader 在命令里带入：apply 内不得读时钟（确定性）。
inline constexpr char kBeginAssemble[] = "begin_assemble";
std::string encodeBeginAssemble(const std::string &strUploadId, const std::string &strProjectId,
                                int64_t i64NowMs, const std::string &strAssemblerNodeId);
// 装配完成：条件 CAS，当前须为 ASSEMBLING → COMPLETE。装配本身（读写本地块文件）不进
// apply，apply 必须确定性；本命令只做状态流转与装配块引用记录的清理。
inline constexpr char kCompleteUpload[] = "complete_upload";
// 删除上传记录（未并入数据包的文件）：同一条 apply 移除会话、对象记录与其引用索引；
// 已归属数据包的 Blob 由 blob-owner 记录挡住，必须走数据包删除。
inline constexpr char kDeleteUpload[] = "delete_upload";
/**
 * @brief 装配完成：条件 CAS，当前须为 ASSEMBLING 到 COMPLETE。
 *
 * strCompletedAt 是 Leader 写入的 RFC3339 完成时刻（apply 不读时钟）。旧日志没有该字段，
 * apply 会留空，不臆造完成时间。
 */
std::string encodeCompleteUpload(const std::string &strUploadId, const std::string &strProjectId,
                                 const std::string &strCompletedAt = std::string());
std::string encodeDeleteUpload(const std::string &strProjectId, const std::string &strUploadId);
/**
 * @brief 会话字段级合并：只更新允许变化的字段（分片进度、到期时间、装配起点）。
 *
 * 状态字段一律忽略：状态流转只由专用命令（begin_assemble、complete_upload、
 * expire_upload）推进，整份覆盖可以把 EXPIRED 改回 COMPLETE。
 */
inline constexpr char kMergeUploadSession[] = "merge_upload_session";
std::string encodeMergeUploadSession(const std::string &strUploadId,
                                     const std::string &strProjectId,
                                     const std::string &strFieldsJson);

// ---- 可恢复且有期限的上传装配（cv=3，§6.1 到 §6.3） ----
/**
 * @brief 边界命令：写功能标记 feature/resumable_upload_assembly。
 *
 * - 启用之后，装配所有权（assembly_epoch、租约、总期限）与完成态只由下面这些专用命令
 *   推进。
 * - begin_assemble、complete_upload、merge_upload_session 的装配字段在同一份日志里一律按
 *   "无代次"拒绝或忽略。
 * - 边界之前重放旧日志维持历史语义（标记缺失即为未启用）。
 */
inline constexpr char kEnableResumableUploadAssembly[] = "enable_resumable_upload_assembly";
std::string encodeEnableResumableUploadAssembly(bool bEnabled);
/**
 * @brief 装配领取（claim）：条件 CAS，携带 expected_epoch、owner、now_ms、租约时长与总装配
 *        期限。
 *
 * 时间与时长全部由 Leader 取值写入命令：apply 不读时钟、不读本机配置。
 *
 *   - OPEN 未到期：原子进入 ASSEMBLING，分配 epoch=1 与租约（总期限 = now + ttl）。
 *   - OPEN 已到期：置 EXPIRED，返回 upload_expired。
 *   - ASSEMBLING 租约有效、对象未提交：assembly_in_progress（不重复 claim）。
 *   - ASSEMBLING 租约失效：expected_epoch CAS 接管，epoch+1，不重置总期限。
 *   - 对象已完整提交：只补完成（调用方随后提交 complete_upload_v3）。
 *   - COMPLETE：幂等（返回同一 blob_id、size 与 sha256）。
 *   - EXPIRED：拒绝（不回到 ASSEMBLING 或 COMPLETE）。
 */
inline constexpr char kClaimUploadAssembly[] = "claim_upload_assembly";
std::string encodeClaimUploadAssembly(const std::string &strProjectId,
                                      const std::string &strUploadId, uint64_t u64ExpectedEpoch,
                                      const std::string &strOwner, int64_t i64NowMs,
                                      int64_t i64LeaseDurationMs, int64_t i64AssemblyTtlMs);
/**
 * @brief 续期：只延长当前 epoch 的租约，不重置首次装配起点与总 ASSEMBLING_TTL。
 *
 * 已过期的租约拒绝续期（旧装配者失去所有权后只能重新 claim）。
 */
inline constexpr char kRenewUploadAssembly[] = "renew_upload_assembly";
std::string encodeRenewUploadAssembly(const std::string &strProjectId,
                                      const std::string &strUploadId, uint64_t u64ExpectedEpoch,
                                      const std::string &strOwner, int64_t i64NowMs,
                                      int64_t i64LeaseDurationMs);
/**
 * @brief 带代次的完成提交。
 *
 * 要求当前仍为 ASSEMBLING 且 epoch 匹配，并按命令时间复核期限；对象已完整提交时只做状态
 * 推进（同项目、大小、摘要与块引用匹配后原子置 COMPLETE）。
 */
inline constexpr char kCompleteUploadV3[] = "complete_upload_v3";
std::string encodeCompleteUploadV3(const std::string &strProjectId, const std::string &strUploadId,
                                   uint64_t u64ExpectedEpoch, const std::string &strOwner,
                                   int64_t i64NowMs);
/**
 * @brief 显式迁移：为旧会话补齐可证明的装配时间字段（起点、总期限、OPEN 的到期时间）。
 *
 * 缺失或无法解析的字段不由自动路径臆造：apply 无显式输入时拒绝并报告可诊断状态。
 */
inline constexpr char kMigrateUploadAssembly[] = "migrate_upload_assembly";
std::string encodeMigrateUploadAssembly(const std::string &strProjectId,
                                        const std::string &strUploadId, int64_t i64NowMs,
                                        int64_t i64AssemblyTtlMs,
                                        int64_t i64AssemblingStartedMs = -1,
                                        const std::string &strExpiresAt = std::string());
/**
 * @brief 装配块登记（带代次）：与 put_chunk 同一 apply 语义，额外携带装配身份。
 *
 * 要求当前仍为 ASSEMBLING、epoch 匹配、期限与租约未过。迟到的旧装配者在这里就被挡住，
 * 不必等到 complete 才比较 epoch。
 */
inline constexpr char kPutChunkV3[] = "put_chunk_v3";
std::string encodePutChunkV3(const ChunkRecord &record, const std::string &strChunkRefObjectId,
                             int nChunkRefIndex, const std::string &strProjectId,
                             const std::string &strUploadId, uint64_t u64AssemblyEpoch,
                             int64_t i64NowMs);
/**
 * @brief 装配对象提交（带代次）：同 put_object 的校验，另要求装配身份匹配、对象与装配会话
 *        一致（同项目、大小、摘要、块引用）。
 *
 * 旧 put_object 若指向一个有装配临时引用的 Blob，启用后同样被拒
 * （assembly_epoch_required），堵住迟到旧装配者的另一条路径。
 */
inline constexpr char kPutObjectV3[] = "put_object_v3";
std::string encodePutObjectV3(const ObjectRecord &record, const std::string &strProjectId,
                              const std::string &strUploadId, uint64_t u64AssemblyEpoch,
                              int64_t i64NowMs);
/**
 * @brief 条件分配版本：归属校验、发布头校验、分配 next_version 与写版本在 apply 内原子完成。
 *
 * 命令携带幂等键：apply 在同一 WriteBatch 内写幂等记录，业务结果与幂等缓存要么一起落盘
 * 要么都不落盘。两步提交（本地先写、再单独提交命令）会在两者之间崩溃，留下"响应已缓存但
 * 集群日志无记录"或反之的分叉。
 */
std::string encodeAllocVersion(const std::string &strProjectId, const std::string &strPackageId,
                               int nExpectedParentVersion, const std::string &strVersionJson,
                               const std::string &strIdempotencyKey);
/**
 * @brief 条件发布：归属、摘要、发布头校验与版本/PUBLISHED、包头 latest 联动在 apply 内原子
 *        完成。
 *
 * - 命令携带调用方声明的 manifest_digest：apply 以状态机当前版本为准校验，不信任命令里的
 *   版本体。setManifest 与 publishVersion 并发时，旧发布请求不能覆盖新 Manifest（重放
 *   确定性：同日志得到同结果）。
 * - 命令同样携带幂等键：apply 在同一 WriteBatch 内写幂等记录，避免与业务结果分叉。
 */
std::string encodePublishVersion(const std::string &strProjectId, const std::string &strPackageId,
                                 int nVersion, const std::string &strManifestDigest,
                                 const std::string &strVersionJson,
                                 const std::string &strPackageJson,
                                 const std::string &strIdempotencyKey);
/** @brief 条件领取：QUEUED 到 RUNNING 归属 worker，apply 内原子完成（重放返回同一结果）。 */
std::string encodeClaimConversion(const std::string &strProjectId, const std::string &strTaskId,
                                  const std::string &strWorkerId, const std::string &strTaskJson);
/**
 * @brief 能力感知领取（cv=10）：在旧领取命令上携带 Worker 能力声明。
 * @param jsCapabilities Worker 声明的 `converters/modes/report_schema_versions/
 *        qc_rule_versions/extractor_versions`；原样写入命令，匹配规则在 apply 内共用。
 * @return 命令 JSON；除 `op`、`cv` 与新增的 `capabilities` 外与旧领取命令同形。
 * @note 任务未要求能力时仍可用旧命令领取；本命令只是让带要求的任务有可核验的声明来源。
 */
std::string encodeClaimConversionV2(const std::string &strProjectId, const std::string &strTaskId,
                                    const std::string &strWorkerId, const std::string &strTaskJson,
                                    const Json &jsCapabilities);
/**
 * @brief 条件流转：心跳、完成、失败、取消在 apply 内按状态机校验后落盘。
 *
 * - bRecovery=true 表示由维护循环发起（租约到期回收）：允许 RUNNING 到 QUEUED 或 FAILED，
 *   且不校验 worker 归属（原持有者已失联）。
 * - i64ExpectedLeaseExpiresMs >= 0 时命令携带回收快照的租约与持有者，apply 内做 CAS：
 *   扫描到提交之间持有者可能已心跳续租，按陈旧快照落盘会把在跑任务重排或误判 FAILED。
 * - 默认 -1 表示不携带该字段：升级前写入的旧格式命令必须保持原有放行语义，否则跨版本
 *   节点重放同一日志会得到不同状态。
 * - i64NowMs >= 0（仅回收路径携带）：Leader 侧判定"租约已到期"所用的时刻。apply 内要求
 *   状态机记录的 lease_expires_ms <= now_ms 才允许回收；老命令缺该字段时跳过时间校验，
 *   保持重放兼容。
 * - bClearStaleFailure 为 true 时命令额外携带 `clear_stale_failure`：apply 在成功落盘时
 *   清掉流转里的上一代 `error`/`error_code`/不可重试标记。缺省 false 不写字段，与升级前的
 *   命令逐字节兼容（旧日志重放得到与当初相同的记录）。该字段只由质检完成回报按需设置。
 * - bIssueSetExceededReviewLimit 为 true 时命令额外携带
 *   `quality_issue_set_exceeded_review_limit`：apply 只在命令标记为 JSON 布尔 true、合并后
 *   任务终态确为 FAILED、且任务 JSON（`jsNext`）的 `error_code` 精确等于
 *   `quality_issues_exceed_review_limit` 时，把该精确错误码复制进**持久化的任务记录**
 *   （`task/conv/...`），随后既有的流转投影据此得到 `NEEDS_CONFIRMATION` 与不可重试标记。
 *   它只复制这一个任务字段、不复写任务终态、不改取消裁决、不改响应形状。
 *   缺省 false（或该字段不是布尔 true）不写字段、不做复制，旧日志重放形状与升级前一致；
 *   只由质检完成回报在 `QcReviewLimitError` 分支按需设置。
 * @note 该字段与 clear_stale_failure 一样不提升命令 cv：两者只被新构建写出，旧日志与
 *       混跑窗口内旧构建写出的命令都不带它们，apply 侧一律按旧形状处理。
 */
std::string encodeTransitionConversion(const std::string &strProjectId,
                                       const std::string &strTaskId,
                                       const std::string &strTaskJson,
                                       bool bRecovery = false,
                                       int64_t i64ExpectedLeaseExpiresMs = -1,
                                       const std::string &strExpectedWorkerId = std::string(),
                                       int64_t i64NowMs = -1,
                                       bool bClearStaleFailure = false,
                                       bool bIssueSetExceededReviewLimit = false,
                                       const Json &jsLineageFacts = Json::array(),
                                       uint64_t u64CommandVersion = 0);

// ---- 共用管理命令层（cv=2） ----
/**
 * @brief 管理信封：与业务字段同处一个 JSON 对象。
 *
 * 在线入口与停机引导队列共用同一批管理命令，两条路径都必须携带信封。apply 内据此完成权限
 * 复核、adminop/ 去重与 admin_audit/ 审计；业务更新、结果与 adminop/ 记录在同一 MetaState
 * WriteBatch 落盘。
 *
 * 字段：
 *
 *   - admin_op_id：去重键（在线由网关按操作者、方法、资源确定性派生；离线写死随机值）。
 *   - operator_user_id：操作者用户 ID，必须由受信入口构造，不接受客户端自报。
 *   - session_digest：操作者会话摘要（在线）；离线队列为空。
 *   - source："online" 或 "offline_queue"；HTTP 不得提交 offline_queue。
 *   - now_ms：会话有效期判定用的时刻，由 Leader 或引导入口填入，apply 不读时钟。
 *   - fingerprint：规范化请求指纹（见 adminCommandFingerprint），由编码器写入。
 *
 * 安全：令牌明文、密码与会话明文不进入命令、adminop/、审计或日志。put_token 只携带摘要与
 * 非敏感元数据；create_web_user 只携带 Argon2 口令哈希。
 *
 * 时间戳来源（§5.9.2）：在线命令的 now_ms 由 Leader 填入，不接受客户端自报；apply 只按
 * 命令携带的时间戳判定会话有效期，不读本机时钟或随机数（确定性、重放幂等）。
 */
struct AdminEnvelope {
    std::string m_strAdminOpId;
    std::string m_strOperatorUserId;
    std::string m_strSessionDigest;
    std::string m_strSource = "online";
    int64_t m_i64NowMs = 0;
};

/**
 * @brief 规范化请求指纹（§5.9.4）：剔除信封字段后的命令对象取 canonicalJson 的 SHA-256。
 *
 * 编码侧与 apply 侧共用同一实现，"同键同指纹回放缓存、同键异指纹 409"的判定因此一致。
 */
std::string adminCommandFingerprint(const Json &jsCommand);

/**
 * @brief 把已构造的业务命令包上管理信封，并标注调用方给定的 cv。
 *
 * 离线引导与运维队列（受信入口）和在线管理编码器共用同一形状；HTTP 在线入口不得直接调用
 * 它来伪造 source。
 */
Json withAdminEnvelopeVersion(Json jsCommand, const AdminEnvelope &env,
                              uint64_t u64CommandVersion);

// ---- 在线管理入口的信封构造与确定性派生 ----
/**
 * @brief 由操作者、方法、规范化资源与幂等键确定性派生在线管理的去重键。
 *
 * 这些是受信入口（HTTP 网关）唯一可用的构造原语：把"来源恒为 online"与"admin_op_id 由
 * 作用域与幂等键确定性派生"两项约束收进类型与函数，HTTP 侧没有任何参数可以提交
 * offline_queue，也没有第二个构造点。
 *
 * 作用域 = 操作者 + 方法 + 规范化资源。映射是纯函数，不含时间与随机数，因此同一管理请求
 * 的重试与重放恒得到同一个去重键，不同操作者、方法、资源或键互不串扰。
 */
std::string adminOpIdForOnline(const std::string &strOperatorUserId, const std::string &strMethod,
                               const std::string &strResource, const std::string &strIdempotencyKey);
/**
 * @brief 构造在线管理信封：source 固定为 kAdminSourceOnline。
 *
 * HTTP 不能提交 offline_queue。时间戳由服务端填入（引擎在受信节点取本机时钟，不来自客户端
 * 自报）。
 */
AdminEnvelope makeOnlineAdminEnvelope(const std::string &strAdminOpId,
                                      const std::string &strOperatorUserId,
                                      const std::string &strSessionDigest, int64_t i64NowMs = 0);
/**
 * @brief 由（admin_op_id, 用途）确定性派生 32 位十六进制资源 ID。
 *
 * 服务端生成的项目与用户 ID 必须在同键重试时保持不变，否则重试会构造出不同指纹而被误判为
 * idempotency_conflict（§5.9.4 的"重试仍是同一命令"）。盐与唯一性来自 admin_op_id 本身。
 */
std::string deriveAdminResourceId(const std::string &strAdminOpId, const std::string &strKind);

/** @brief 创建项目（cv=2 的管理命令）。 */
std::string encodeCreateProject(const std::string &strProjectId, const std::string &strProjectName,
                                const AdminEnvelope &env);
/** @brief 单令牌吊销：幂等（记录不存在也算成功）。 */
std::string encodeRevokeToken(const std::string &strDigest, const AdminEnvelope &env);
/** @brief 项目级全部令牌吊销：写撤销水位（不扫描或重写无界令牌集）。 */
std::string encodeRevokeAllTokens(const std::string &strProjectId, const AdminEnvelope &env);
/** @brief 启用或禁用用户；禁用时同一批次推进该用户的会话撤销水位。 */
std::string encodeSetWebUserDisabled(const std::string &strUserId, bool bDisabled,
                                     const AdminEnvelope &env);
/** @brief 原子撤销某用户的全部会话（写会话撤销水位，不扫描无界会话集）。 */
std::string encodeRevokeUserSessions(const std::string &strUserId, const AdminEnvelope &env);
/** @brief 撤销项目授权：删除 user/project/<user>/<project> 键，不把 can_write 置 false。 */
std::string encodeRevokeUserProject(const std::string &strUserId, const std::string &strProjectId,
                                    const AdminEnvelope &env);

/** @brief 复用既有业务写入逻辑的管理封装：在线与队列统一经此完成权限、去重与审计。 */
std::string encodeCreateWebUserAdmin(const std::string &strUserId, const std::string &strUsername,
                                     const std::string &strUsernameNormalized,
                                     const std::string &strPasswordHash,
                                     const std::string &strDisplayName, bool bAdmin,
                                     int64_t i64CreatedAtMs, const AdminEnvelope &env);
std::string encodeSetWebUserProjectAdmin(const std::string &strUserId,
                                         const std::string &strProjectId, bool bCanWrite,
                                         const AdminEnvelope &env);
std::string encodePutTokenAdmin(const std::string &strDigest, const std::string &strJson,
                                const AdminEnvelope &env);

/**
 * @brief 复制功能标记的管理命令层启用（§4「已决」+ §5.3）。
 *
 * - 与其它管理命令一样携带信封，apply 内复核操作者、去重、审计后再写标记。
 * - cv 按登记表标：safe_blob_gc 为 cv=3，chunkref_index 为 cv=2。
 * - 只有"启用"这一种构造：撤销标记会让已写入 cv=3 的集群失去新判据，属回滚流程
 *   （§3.1 第 5 条），不提供在线撤销原语。
 */
std::string encodeAdminEnableSafeBlobGc(const AdminEnvelope &env);
/** @brief CV47 Phase B single-direction activation; Phase A + chunk_gc_v2 checked in apply. */
std::string encodeLineageReportBlobRetireGateActivate(
    const std::string &strExpectedMode, const std::string &strExpectedValue,
    const std::string &strActivationId, const std::string &strFingerprint,
    int64_t i64NowMs, uint64_t u64Term, uint64_t u64LeaderEpoch,
    uint64_t u64ConfIndex, const std::string &strIdemTenant,
    const std::string &strIdemKey);
/** @brief Bounded legacy adoption page. */
std::string encodeLineageReportBlobAdoptScan(uint64_t u64Limit);
/** @brief Bounded PURGED candidate page (cursor only; caller issues retire). */
std::string encodeLineageReportBlobRetireScan(uint64_t u64Limit, int64_t i64NowMs);
/** @brief Phase B retire plan/apply command for one typed PURGED report. */
std::string encodeLineageReportBlobRetire(const std::string &strProjectId,
                                          const std::string &strQueryId,
                                          const std::string &strBlobId,
                                          int64_t i64NowMs);
/** @brief Phase B completion with exact chunk/generation and per-replica outcomes. */
std::string encodeLineageReportBlobRetireComplete(
    const std::string &strProjectId, const std::string &strBlobId,
    const std::string &strChunkId, uint64_t u64ChunkGeneration,
    uint64_t u64OwnerGeneration, const std::string &strExpectedRetireValue,
    const std::string &strExpectedOwnerValue, const std::vector<Json> &vReplicaOutcomes);
std::string encodeAdminEnableChunkRefIndex(const AdminEnvelope &env);
/**
 * @brief 第三个标记的管理命令层启用：cv 同样是字面 3（kCancelResolutionCommandVersion）。
 *
 * 与无信封的启用命令一致；同样只有"启用"这一种构造（撤销属回滚流程，见上）。
 */
std::string encodeAdminEnableConversionCancelResolution(const AdminEnvelope &env);
/**
 * @brief admin_result_v1 复制边界的管理命令层启用入口（cv=3）。
 *
 * - 与其它复制功能标记同形：只有"启用"这一种构造（撤销会让已落盘的失败首结果失去判据，
 *   属回滚流程）。
 * - 激活响应与持久化标记都记录历史缺口：边界之前的确定性失败与审计无法补造，旧失败键不
 *   享有首结果保证（重发必须用新的 admin_op_id）。
 */
std::string encodeEnableAdminResultV1(const AdminEnvelope &env);
/**
 * @brief resumable_upload_assembly 复制边界的管理命令层启用入口（cv=3 字面量）。
 *
 * 与无信封的 enable_resumable_upload_assembly 写同一个标记，只多复核、去重与审计，门控
 * 版本不得因此漂移。只有"启用"这一种构造（撤销属回滚流程，§3.1 第 5 条）。
 */
inline constexpr char kAdminEnableResumableUploadAssembly[] =
    "admin_enable_resumable_upload_assembly";
std::string encodeAdminEnableResumableUploadAssembly(const AdminEnvelope &env);
/**
 * @brief credential_order_v1（撤销按 Raft 顺序裁决）的复制边界命令。
 *
 * 两条 op 写同一个标记 feature/credential_order_v1：enable_credential_order_v1 是离线引导
 * 与队列路径的形状，admin_enable_credential_order_v1 是在线管理路径的形状。两者都携带管理
 * 信封，因而都受权限复核、adminop/ 去重与 admin_audit/ 审计约束（与 admin_result_v1 的
 * "无信封 op 也走 applyAdminCommand"约定一致）。
 *
 * 只有"启用"这一种构造：撤销标记会让已按顺序语义写入的集群失去判据，属回滚流程（§3.1
 * 第 5 条；禁止旧版原地降级）。
 */
inline constexpr char kEnableCredentialOrderV1[] = "enable_credential_order_v1";
inline constexpr char kAdminEnableCredentialOrderV1[] = "admin_enable_credential_order_v1";
std::string encodeEnableCredentialOrderV1(const AdminEnvelope &env);
std::string encodeAdminEnableCredentialOrderV1(const AdminEnvelope &env);

}  // namespace cmd
}  // namespace engine
}  // namespace sp
