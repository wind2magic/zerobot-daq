#pragma once

/**
 * @file ai_result_validate.h
 * @brief AI 标注 v1 / `QC_SEGMENT_REVIEW` v2 成功结果的纯确定性校验与规范化投影。
 *
 * 边界（docs/ai-annotation-qc-design.md §8）：
 *   - 输入是调用方以受信上下文显式构造的 `AiResultFrozenContext`，而不是从公开 HTTP
 *     或 Worker 结果包反序列化的裸上下文。任务/窗口/Episode/类型、窗口边界、按 kind
 *     的标签白名单、允许 arm、预期 QC event、真实物料化证据（ID/模态/时间/定位/摘要）
 *     与允许的输入缺口全部由调用方冻结。
 *   - 只校验已经解析好的结果 JSON：envelope/items 闭键、身份精确匹配、时间安全整数与
 *     窗口边界、标签按 kind、arm 白名单、证据闭包与计数、QC event 精确覆盖一次、状态
 *     相关证据规则、文本 UTF-8 码点长度、置信度有限区间。空标注 items 与空标签白名单
 *     都是合法成功；未携带 `label_id` 的标注项必须由非空 `note` 承载 clip 标签文本。
 *   - 不读取原始 result 包、不信任 Worker 自建锚点、不生成 suggestion/finding ID，不做
 *     GC/上传/路由/发布，也不修改传入结果。服务端仍需在 apply 阶段独立复核租约、引用
 *     闭包、事务与可用性。
 *   - 成功输出是原始 envelope 的规范化副本（字段闭包与顺序确定）、其 JCS-SHA256 摘要，
 *     以及供下一阶段结果写入器使用的结构化投影（逐 item 身份/时间/证据 ID 与已引用
 *     证据的物化描述符）。错误只带稳定 code、静态文案和可选 item 下标，不回显字段值。
 */

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "common/jsonutil.h"

namespace sp::engine::ai {

/** @brief 与 worker `ai_window_result.k_max_items` 一致。 */
inline constexpr std::size_t kAiResultMaxItems = 500;
/** @brief 单 item 证据引用上限。 */
inline constexpr std::size_t kAiResultMaxEvidenceIdsPerItem = 128;
/** @brief 允许/结果 limitations 上限。 */
inline constexpr std::size_t kAiResultMaxLimitations = 5;
/** @brief 标注 rationale、QC message 等通用文本上限（Unicode 码点）。 */
inline constexpr std::size_t kAiResultMaxTextChars = 2048;
/** @brief QC conclusion 上限（Unicode 码点）。 */
inline constexpr std::size_t kAiResultMaxConclusionChars = 512;
/** @brief QC recommendation 上限（Unicode 码点）。 */
inline constexpr std::size_t kAiResultMaxRecommendationChars = 512;
/**
 * @brief 标注候选 `note` 的 UTF-8 字节上限。
 *
 * 与标注事件校验使用的 `ANNOTATION_MAX_NOTE_BYTES` 默认值（512）一致。纯校验器使用固定
 * 缺省上界，避免把节点本地配置带入可复制的校验结果；测试可经 `m_nMaxNoteBytes` 调小。
 */
inline constexpr std::size_t kAiResultMaxNoteBytes = 512;
/** @brief object_id 模式上限（ASCII 字符）。 */
inline constexpr std::size_t kAiResultMaxObjectIdChars = 64;
/** @brief 物化证据清单上限（与 worker `k_max_evidence_manifest_items` 一致）。 */
inline constexpr std::size_t kAiResultMaxEvidenceManifestItems = 128;
/** @brief 标注整窗累计证据引用上限。 */
inline constexpr std::size_t kAiResultMaxTotalEvidenceRefs = 32768;
/** @brief 安全整数上限 2^53-1；时间与计数都必须落在该范围内。 */
inline constexpr std::uint64_t kAiResultMaxSafeInteger = 9007199254740991ULL;
/** @brief 失败结果没有具体 item 下标时使用。 */
inline constexpr std::size_t kAiResultNoItem = static_cast<std::size_t>(-1);

/**
 * @brief 两条独立结果形状。
 *
 * `kAnnotationV1` 对应 worker `ANNOTATION_CANDIDATE` schema_version=1；
 * `kQcSegmentReviewV2` 对应 `QC_SEGMENT_REVIEW` schema_version=2。旧 `QC_ADVISORY`
 * 不在此模块内兼容。
 */
enum class AiResultTaskKind {
    kAnnotationV1 = 0,
    kQcSegmentReviewV2 = 1,
};

/** @brief 稳定结果分类；code 文本见 `aiResultStatusCode`。 */
enum class AiResultStatus {
    kOk = 0,
    kInvalidContext,
    kInvalidResult,
    kIdentity,
    kTime,
    kLabel,
    kArm,
    kEvidence,
    kLimit,
    kLimitations,
    kCoverage,
    kStatus,
};

/** @brief 稳定错误 code；只依赖枚举，不回显输入。 */
const char *aiResultStatusCode(AiResultStatus eStatus);

/** @brief 结果 envelope 的 task_kind 文本。 */
const char *aiResultTaskKindCode(AiResultTaskKind eKind);

/**
 * @brief 一条真实物料化证据的受信描述符。
 *
 * `m_strSha256` 是证据对象/文件摘要；本模块只校验 64 位小写十六进制并原样投影，不读正文。
 * frame 必须同时有 `m_optTimeUs` 与 `m_strLocator`；signal 可只带模态。
 */
struct AiResultEvidence {
    std::string m_strEvidenceId;
    std::string m_strModality;  ///< "frame" 或 "signal"
    std::optional<std::uint64_t> m_optTimeUs;
    std::optional<std::string> m_strLocator;
    std::string m_strSha256;
};

/** @brief 调用方冻结的标签：标签只在其 kind 下可用。 */
struct AiResultLabel {
    std::string m_strLabelId;
    std::string m_strKind;  ///< "interval" 或 "point"
};

/**
 * @brief 权威构造的冻结上下文；字段按任务类型只使用对应一支。
 *
 * `m_vLabels` 按 kind 列出精确标签；`m_vAllowedArms` 是 worker v1 的全局 arm 白名单
 * （标签本身不带独立 arm 约束，保持与 `ai_prompts.py` 一致）。`m_vExpectedEventIds`
 * 只用于 QC。`m_nMaxTotalEvidenceRefs` 只能下调到硬顶以内，用于调用方更严格的单窗预算。
 */
struct AiResultFrozenContext {
    AiResultTaskKind m_eTaskKind = AiResultTaskKind::kAnnotationV1;
    std::string m_strTaskId;
    std::string m_strEpisodeId;
    std::string m_strWindowId;
    std::uint64_t m_u64WindowStartUs = 0;
    std::uint64_t m_u64WindowEndUs = 0;

    std::vector<std::string> m_vAllowedLimitations;
    std::vector<AiResultEvidence> m_vEvidence;

    // 标注 v1。
    std::vector<AiResultLabel> m_vLabels;
    std::vector<std::string> m_vAllowedArms;
    /// 标注候选 `note` 的 UTF-8 字节上限；缺省与 `ANNOTATION_MAX_NOTE_BYTES` 默认值一致。
    std::size_t m_nMaxNoteBytes = kAiResultMaxNoteBytes;

    // QC_SEGMENT_REVIEW v2。
    std::vector<std::string> m_vExpectedEventIds;

    std::size_t m_nMaxTotalEvidenceRefs = kAiResultMaxTotalEvidenceRefs;
};

/** @brief 已引用证据的物化投影；摘要/定位/时间原样来自冻结上下文。 */
struct AiResultEvidenceProjection {
    std::string m_strEvidenceId;
    std::string m_strModality;
    std::optional<std::uint64_t> m_optTimeUs;
    std::optional<std::string> m_strLocator;
    std::string m_strSha256;
};

/**
 * @brief 供下一阶段结果写入器使用的单 item 结构化投影。
 *
 * `m_nSourceIndex` 是模型结果中的原始下标（0 起），用于继续按模型顺序生成 suggestion/
 * finding 序号；本模块不生成平台 ID。未使用的任务分支字段保持默认空值。
 */
struct AiResultItemProjection {
    std::size_t m_nSourceIndex = 0;
    std::string m_strKind;     ///< 标注 kind；QC 为空
    /// 标注标签；为空表示 clip 标签尚未提升为项目标签（由 note 承载标签文本）。QC 为空。
    std::string m_strLabelId;
    std::string m_strEventId;  ///< QC event；标注为空
    std::string m_strStatus;   ///< QC status；标注为空
    std::optional<std::uint64_t> m_optStartUs;
    std::optional<std::uint64_t> m_optEndUs;
    std::optional<std::string> m_strArm;
    std::optional<std::string> m_strObjectId;
    std::optional<std::string> m_strRationale;
    /// 标注候选自由文本备注；缺省表示结果未提供（导入时写成空 note）。
    std::optional<std::string> m_strNote;
    std::optional<std::string> m_strConclusion;
    std::optional<std::string> m_strRecommendation;
    std::optional<double> m_optConfidence;
    std::vector<std::string> m_vEvidenceIds;
};

/**
 * @brief 校验输出：成功时带规范化 envelope、JCS-SHA256 与结构化投影。
 *
 * 失败时 `m_jsNormalized`/`m_strCanonicalJson`/`m_strDigest` 为空，`m_vItems` 与
 * `m_mapReferencedEvidence` 不保留部分结果；`m_nItemIndex` 仅在 item 级失败时有效。
 */
struct AiResultValidation {
    AiResultStatus m_eStatus = AiResultStatus::kInvalidContext;
    std::string m_strCode;
    std::string m_strMessage;
    std::size_t m_nItemIndex = kAiResultNoItem;

    AiResultTaskKind m_eTaskKind = AiResultTaskKind::kAnnotationV1;
    std::string m_strTaskId;
    std::string m_strEpisodeId;
    std::string m_strWindowId;

    std::size_t m_nEvidenceRefCount = 0;
    std::vector<AiResultItemProjection> m_vItems;
    std::map<std::string, AiResultEvidenceProjection> m_mapReferencedEvidence;

    /// 仅含 envelope 闭键的规范化副本；数组顺序保留，对象键由 canonicalJson 排序。
    Json m_jsNormalized;
    std::string m_strCanonicalJson;
    /// `sha256Hex(canonicalJson(m_jsNormalized))`，64 位小写十六进制。
    std::string m_strDigest;
};

/**
 * @brief 纯校验并规范化一份已解析的 AI 结果。
 *
 * @param jsResult 已解析结果；只读，函数不修改它。
 * @param context 调用方冻结的受信上下文。
 * @return 成功时含规范化 envelope/摘要/投影；失败时只含稳定 code/静态文案/下标。
 * @note 不解析原始 HTTP 响应、不读文件/时钟/环境、不调用模型、不抛业务异常。
 */
AiResultValidation validateAiResult(const Json &jsResult,
                                    const AiResultFrozenContext &context);

}  // namespace sp::engine::ai
