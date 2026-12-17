#pragma once

/**
 * @file ai_annotation_provenance.h
 * @brief AI 标注来源（草稿级 `ai_sources`）的纯对账与提交采纳派生。
 *
 * 边界（docs/ai-annotation-qc-design.md §10.2）：
 *   - 输入只有三份**已验证的**服务端数据：已持久化的 `ai_sources` 快照、本次完整草稿
 *     事件数组、可选的 `ai_edit_reasons={event_id:reason}`。不接受客户端自带来源记录，
 *     不读存储、时钟、配置、网络或模型，也不生成/改写事件。
 *   - 对账保持来源的不可变字段（task/window/suggestion/result 摘要、规范化源事件、源/导入
 *     摘要、import_action、edge_confirmed、frozen baseline_target）原样；只维护
 *     ATTACHED/REMOVED 活跃状态、人工编辑理由及其适用的内容修订。
 *   - `event_id` 是唯一关联键：删除只把来源标为 REMOVED 并保留原始字段；只有同一
 *     `event_id` 重新出现才恢复 ATTACHED（撤销场景）。改名为新 `event_id` 视为删除旧来源
 *     加新增人工事件，绝不把旧来源挂到新 id 上。
 *   - 内容比较使用同一套归一化：只取 kind/label_id/start_us/end_us/attrs/note，忽略显示名；
 *     attrs 缺省/null 等价空对象，null 成员省略；note 缺省/null 等价空串；`label_id`
 *     缺省/空串表示 clip 标签尚未提升，归一化时不写该键。
 *   - 编辑理由只在其记录时的内容摘要仍等于当前内容摘要时保留；内容再次变化而又没有新理由
 *     的来源标为 `review_required`（允许保存草稿，但提交必须失败）。理由必须是合法 UTF-8
 *     且 ≤512 字节；理由指向不存在的事件或没有来源的事件一律拒绝。
 *   - 所有结构、基数（不超过草稿事件上限）、摘要一致性与理由校验都在构造输出前完成，失败
 *     时输出为空（fail closed），不返回部分对账结果。
 *   - 本模块不核对 `baseline_target` 是否仍是当前提交基准；版本化 apply 必须另行从当前
 *     元数据重算并比较。本模块只保留冻结基准。
 */

#include <cstddef>
#include <map>
#include <string>
#include <vector>

#include "common/jsonutil.h"

namespace sp::engine::ai {

/** @brief 与草稿事件上限一致的硬顶（ANNOTATION_MAX_EVENTS_PER_EPISODE 默认 500）。 */
inline constexpr std::size_t kAiProvenanceMaxEvents = 500;
/** @brief 单条编辑理由的 UTF-8 字节上限（§10.2）。 */
inline constexpr std::size_t kAiProvenanceMaxReasonBytes = 512;
/** @brief 没有具体条目下标时使用。 */
inline constexpr std::size_t kAiProvenanceNoIndex = static_cast<std::size_t>(-1);

/** @brief 稳定结果分类；code 文本见 `aiProvenanceStatusCode`。 */
enum class AiProvenanceStatus {
    kOk = 0,
    kInvalidInput,
    kInvalidEvent,
    kInvalidSource,
    kDuplicateEvent,
    kDuplicateSource,
    kLimit,
    kReasonInvalid,
    kReasonUnknownEvent,
    kStateConflict,
    kReasonRequired,
};

/** @brief 稳定错误 code；只依赖枚举，不回显输入。 */
const char *aiProvenanceStatusCode(AiProvenanceStatus eStatus);

/** @brief 单条草稿事件的来源状态摘要；没有来源的事件各布尔为 false。 */
struct AiProvenanceEventSummary {
    bool m_bHasSource = false;
    bool m_bAttached = false;
    bool m_bAltered = false;
    bool m_bReviewRequired = false;
};

/**
 * @brief 对账结果。
 *
 * 成功时 `m_jsSources` 是可直接持久化的新 `ai_sources` 数组（保持原条目顺序；每条新增
 * `state`/`reason`/`review_required`，理由非空时带 `reason_event_digest`），
 * `m_mapEvents` 给出版本化 apply / UI 可直接使用的事件级摘要。
 * 失败时 `m_jsSources` 为空数组、`m_mapEvents` 为空，仅带稳定 code、静态文案与可选下标。
 */
struct AiProvenanceReconciliation {
    AiProvenanceStatus m_eStatus = AiProvenanceStatus::kInvalidInput;
    std::string m_strCode;
    std::string m_strMessage;
    std::size_t m_nEventIndex = kAiProvenanceNoIndex;
    std::size_t m_nSourceIndex = kAiProvenanceNoIndex;
    Json m_jsSources = Json::array();
    std::map<std::string, AiProvenanceEventSummary> m_mapEvents;
};

/**
 * @brief 纯对账：保存草稿时同步 `ai_sources`。
 *
 * @param jsStoredSources 服务端已持久化的 `ai_sources` 数组；只读。
 * @param jsEvents        本次完整且已通过事件校验的草稿事件数组；只读。
 * @param jsEditReasons   可选 `{event_id: reason}` 对象；null/缺省等价空对象。只读。
 * @return 成功时含新快照与事件摘要；任一条非法则整体失败且不回显部分结果。
 * @note 不修改任何输入；不读存储；不比较 baseline 与当前元数据。
 */
AiProvenanceReconciliation reconcileAiAnnotationProvenance(
    const Json &jsStoredSources, const Json &jsEvents,
    const Json &jsEditReasons = Json());

/** @brief 一条仍存在的来源事件在提交时对应的采纳动作。 */
struct AiAnnotationAdoptionDecision {
    std::string m_strEventId;
    std::string m_strSourceEventDigest;
    std::string m_strCurrentEventDigest;
    std::string m_strAction;  ///< "ACCEPT" 或 "ADJUST"
    std::string m_strReason;  ///< ADJUST 时的理由；ACCEPT 为空
};

/**
 * @brief 提交派生结果。
 *
 * 只有仍存在且状态一致的来源事件会产生决策；`ACCEPT` 表示内容等于原候选，
 * `ADJUST` 表示内容已变且当前内容修订带有理由。任一调整来源缺少当前修订的理由时整体
 * 返回 `kReasonRequired`，不返回部分决策（对应 submit 的 422 ai_invalid_result）。
 */
struct AiAnnotationAdoptionDerivation {
    AiProvenanceStatus m_eStatus = AiProvenanceStatus::kInvalidInput;
    std::string m_strCode;
    std::string m_strMessage;
    std::size_t m_nEventIndex = kAiProvenanceNoIndex;
    std::size_t m_nSourceIndex = kAiProvenanceNoIndex;
    std::vector<AiAnnotationAdoptionDecision> m_vAdoptions;
};

/**
 * @brief 纯派生：正式提交时按同一份事件/来源计算 ACCEPT/ADJUST。
 *
 * - 只读取已持久化 `ai_sources` 与本次提交事件，不合成、不补造来源。
 * - 事件不存在（已删除）不产生采纳事实；改名后的新事件没有来源，也不产生事实。
 * - 内容归一化摘要等于 `source_event_digest` 即 ACCEPT；否则要求当前内容修订的编辑理由，
 *   有理由为 ADJUST，无理由返回 `kReasonRequired`。
 * - 不比较 baseline、不写存储；版本化 apply 仍需自行复核基准、租约与事务。
 */
AiAnnotationAdoptionDerivation deriveAiAnnotationAdoptions(
    const Json &jsStoredSources, const Json &jsEvents);

}  // namespace sp::engine::ai
