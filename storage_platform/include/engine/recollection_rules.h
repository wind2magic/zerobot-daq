#pragma once

/**
 * @file recollection_rules.h
 * @brief 主动学习复采预览的纯规则核心（`docs/active-learning-recollection-design.md`）。
 *
 * 边界：
 *   - 本模块只消费调用方已经核对、归一化并固定时点的证据、策略、库存投影和状态依据；
 *     不读取 HTTP/Raft/RocksDB/Blob/文件系统，不读时钟，不写计划、预留或审计。
 *   - 调用方必须在进入本模块前完成固定 artifact 的字节校验、项目隔离、权限与 schema
 *     预审；本模块不会从客户端自填的 `complete`、`weak`、`usable`、`qualified` 等布尔
 *     状态推导事实，也不会编造已消费/可复用来源数。
 *   - 所有比例使用整数 bps（万分之一）计算。策略、证据和库存投影都受有界上限约束；
 *     超限一律确定性拒绝，不截断后继续计算。
 *   - 输出只取决于固定输入与状态依据。调用时间、请求 ID 等瞬时字段不进入输入摘要；
 *     同一固定输入可重复得到同一 `input_digest`、`proposal_id` 与 `proposal_digest`。
 *   - 复采目标 `recollection_target` 仍是计划确认时的人工决定。本模块只给出预览建议；
 *     即使输出 `recollect_demo` 也不会创建计划、占用额度或改变数据资格。
 */

#include <cstddef>
#include <cstdint>
#include <string>

#include "common/jsonutil.h"
#include "engine/storage_engine.h"

namespace sp::engine {

/// 预览规则与输出规范化算法标识；改变建议语义或归一化方式时必须升级。
inline constexpr char kRecollectionRulesAlgorithm[] = "recollection_preview_v1";

/// `jsPolicy.schema_version` 唯一支持的版本。
inline constexpr std::uint64_t kRecollectionRulesSchemaVersion = 1;

/// 单次预览允许的策略/证据/库存分组数上限，与主动学习分组上限一致。
inline constexpr std::size_t kRecollectionRulesMaxGroups = 64;

/// 整份报告引用上限，含逐案例附件和恢复链。
inline constexpr std::size_t kRecollectionRulesMaxEvidenceRefs = 4096;

/// 分组内可核验来源、批次、逐案例、失败码及消费条目上限；与证据最大 episode 数一致。
inline constexpr std::size_t kRecollectionRulesMaxSources = 512;
inline constexpr std::size_t kRecollectionRulesMaxConsumed = 512;
inline constexpr std::size_t kRecollectionRulesMaxCaseIds = 512;
inline constexpr std::size_t kRecollectionRulesMaxFailureCodes = 256;

/// 标识符与自由文本的 UTF-8 字节上限。
inline constexpr std::size_t kRecollectionRulesMaxIdBytes = 128;
inline constexpr std::size_t kRecollectionRulesMaxStringBytes = 4096;

/// bps 比例的合法闭区间上限（100%）。
inline constexpr std::uint64_t kRecollectionRulesMaxBps = 10000;

/**
 * @brief 只读计算一份复采预览。
 *
 * @param jsEvidence 已固定/归一化的训练评估证据投影，形如：
 *        `{complete, reasons[], checkpoint_ref, evaluation_config_ref, evidence_refs[],
 *          groups[{task_id, scene_id,
 *                  expected_sources[], valid_sources[], failed_sources[], valid_batches[],
 *                  cases[{case_id, episode_id, source_group_id, result,
 *                         failure_codes[], locator, evidence_refs[]}],
 *                  consumed[{episode_id, source_group_id, collection_batch_id, episode_ref,
 *                            input_roles[], sampling_exposures, annotation_ref}],
 *                  sampling_issues}]}`。
 *        四个来源/批次字段都是规范化 ID 数组：去重后 `.size()` 即分母、失败数、
 *        有效来源数和有效批次组数。`reasons` 的审计缺口优先于薄弱判定；
 *        正 `sampling_exposures` 的消费条目才进入 C，并按 `source_group_id` 去重。
 *        `evidence_refs` 保留归一化层给出的 `kind` 元数据与固定 pin。
 * @param jsPolicy 已由负责人确认并绑定摘要的 v1 策略：
 *        `{schema_version:1, groups[{task_id, scene_id, evaluation_config_ref,
 *          min_valid_sources, min_valid_batches, min_conclusion_coverage_bps,
 *          weak_failure_rate_bps, training_coverage_target, max_new_qualified,
 *          instruction}]}`。`evaluation_config_ref` 必须与证据顶层固定配置逐字节（规范
 *        JSON）一致。
 * @param jsInventoryGroups 现有 `buildPlanGroups` 投影（可含调用方注入的额外字段）：
 *        `[{task_id, scene_id, status, selected[], exclusions[],
 *           reuse_recommendations[], active_recollection}]`。只有 `status="complete"`
 *        才可作为完整库存依据；`selected` 视为待标注候选池，`reuse_recommendations`
 *        视为已审核未用候选池。两者都会再次按 C（含证据顶层全局已消费来源）排除，
 *        且只按 `source_group_id` 去重计数。缺失/不完整库存不会自动当作 R=0。
 * @param jsBasis 调用方计算的状态依据：至少 `project_id`，并携带请求 pin 及
 *        inventory/feedback guard digest。瞬时请求 ID/调用时间不参与摘要。
 *
 * @return 200 时正文含固定摘要、单一顶层 `evidence_status:{complete,reasons}`、
 *         有界 `training`/`evaluation` 摘要、`basis`（手动交接的固定 pin/guard）、
 *         顶层 `evidence_refs` 与总体 `decision`/`reason_codes`。逐组输出
 *         `decision`、`reason_codes`、`counts`、`can_generate_request`、精确
 *         `cases`/`consumed`、库存复用/待标注候选对象及 `proposal_id`/
 *         `proposal_digest`；分组摘要包含 `input_digest`，不同固定输入不会复用
 *         proposal ID。`recollect_demo` 且建议数量大于 0 时另给
 *         `acquisition_spec`/`acceptance_spec`。失败正文为
 *         `{"error":{"code","message"}}`；本函数不抛异常。
 *
 * 决策顺序遵循设计文档：先证据缺口/一致性/采样问题，再判断薄弱；
 * 薄弱且覆盖不足时依次复用、待标注库存、新采；覆盖已达标仍弱则调查。
 * 已有同范围执行中的复采承诺时，不生成新的可执行复采请求。
 */
EngineResult buildRecollectionPreview(const Json &jsEvidence, const Json &jsPolicy,
                                      const Json &jsInventoryGroups, const Json &jsBasis);

}  // namespace sp::engine
