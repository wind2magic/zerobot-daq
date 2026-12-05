#pragma once

/**
 * @file ai_task_input.h
 * @brief AI 标注/QC 任务的固定输入形状、预览索引证据与 MetaState-only 复核（Pass 3）。
 *
 * 边界（docs/ai-annotation-qc-design.md §5、§6.1）：
 *   - 本模块不写 MetaState、不提交命令、不读时钟、不发起模型/Provider 调用。公开 HTTP
 *     不得把用户填写的时长传进来：`AiTaskInputRequest` 没有时长字段，时长只能来自
 *     `AiPreviewIndexEvidence`，而该证据由受信入口读取并核验预览索引后构造。
 *   - `readAiTaskInputWithPreviewEvidence` 只做 MetaState 复核，不读任何 Blob 正文。它供
 *     入口在已读取预览索引后定型，也供未来 apply 用命令携带的同一证据做二次复核；apply
 *     不得读副本本地 Blob，也不得把本地读取失败当成业务不匹配。
 *   - `parseAiPreviewIndexForEpisode` 是纯函数：对已核验的 `previews/index.json` 字节取
 *     `source` 与目标集的 `duration_us`，要求源包/版本/raw 映射逐字匹配；不看 fps、
 *     frame_count 或相机段时长，也不做缺失回退。
 *   - 状态区分：`kTransient` 只表示本节点本次读取/IO 暂时失败（可重试/换副本）；
 *     业务不匹配用 `kStale`/`kIncomplete`/`kUnauthorized`；Replicated state 损坏或无法
 *     解析用 `kUnavailable`。未来 apply 只应处理确定性状态，遇到 `kTransient` 必须停止并
 *     重试入口，而不是写业务拒绝。
 *   - 源版本、工作区、预览包/版本、标注基准与 QC 流转的校验边界同前：项目归属、
 *     PUBLISHED/未删除、Manifest 摘要、READY、raw 映射指纹、当前标签 revision、真实
 *     submission/摘要、QC 仅 AWAITING_REVIEW/NEEDS_CONFIRMATION。
 */

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "engine/ai_task_store.h"
#include "engine/metastate.h"

namespace sp::engine::ai {

/** @brief 入口证据 token 的字节上限；只记录/比较，不解释为数据。 */
inline constexpr std::size_t kAiTaskInputMaxEvidenceBytes = 512;

/**
 * @brief 固定输入读取的确定性结论类型。
 *
 * `kTransient` 只用于入口本地读取（预览索引/转换报告）失败；它不是业务事实。
 * `kStale`/`kIncomplete`/`kUnauthorized` 是可复制的业务不匹配；`kUnavailable` 表示
 * MetaState 记录损坏/无法解析，apply 不得据此写业务终态。
 */
enum class AiTaskInputStatus {
    kOk = 0,
    kInvalidRequest,
    kNotFound,
    kStale,
    kIncomplete,
    kUnauthorized,
    kTransient,
    kUnavailable,
};

/** @brief 状态码的稳定文本表示，供日志/测试断言；不面向最终用户。 */
const char *aiTaskInputStatusCode(AiTaskInputStatus eStatus);

/**
 * @brief 固定源请求：调用方已鉴权并选定精确的包/版本/集。
 *
 * 没有 duration/evidence 字段：时长只能通过 `AiPreviewIndexEvidence` 进入。
 */
struct AiTaskInputRequest {
    std::string m_strProjectId;
    std::string m_strPackageId;
    std::uint64_t m_u64SourceVersion = 0;
    std::string m_strSourceManifestDigest;
    std::uint64_t m_u64EpisodeIndex = 0;
    AiTaskKind m_eKind = AiTaskKind::kAnnotationCandidate;
};

/**
 * @brief 入口读取并核验预览索引后的冻结证据；apply 只复核这些值，不读 Blob。
 *
 * 这是服务端/命令证据，**不得**从公开 HTTP 请求体反序列化，也不得接受客户端自报时长。
 * `m_strPreviewManifestDigest` 是预览包版本记录的 `manifest_digest`，
 * `m_strIndexBlobId`/`m_strIndexSha256` 是预览 Manifest 中 `previews/index.json` 条目的
 * Blob 身份与对象元数据摘要。`m_u64EpisodeDurationUs` 是从该索引目标集 `duration_us`
 * 取得的真实值，不来自用户输入或 fps。
 */
struct AiPreviewIndexEvidence {
    std::string m_strPreviewPackageId;
    std::uint64_t m_u64PreviewVersion = 0;
    std::string m_strPreviewManifestDigest;
    std::string m_strIndexBlobId;
    std::string m_strIndexSha256;
    std::uint64_t m_u64EpisodeIndex = 0;
    std::uint64_t m_u64EpisodeDurationUs = 0;
};

/**
 * @brief 已解析的固定输入；字段按任务类型只填一支。
 *
 * 标注任务使用 `m_u64LabelRevision` 与可空的基准 `submission_id`/`annotation_digest`；
 * QC 任务使用 `m_strSubmissionId`、`m_strAnnotationDigest`、`m_u64Round`、`m_qcRef` 与
 * `m_strQcReportSha256`。另一支保持默认空值/0，调用方不得混用。
 */
struct AiTaskInput {
    std::string m_strProjectId;
    AiTaskKind m_eKind = AiTaskKind::kAnnotationCandidate;
    AiSourceRef m_source;
    std::uint64_t m_u64EpisodeIndex = 0;
    std::uint64_t m_u64EpisodeDurationUs = 0;
    /// 工作区 READY 时冻结的源原始映射指纹与预览身份/证据。
    std::string m_strWorkspaceRawDigest;
    std::string m_strPreviewPackageId;
    std::uint64_t m_u64PreviewVersion = 0;
    std::string m_strPreviewManifestDigest;
    std::string m_strPreviewIndexBlobId;
    std::string m_strPreviewIndexSha256;

    // 标注候选目标。
    std::uint64_t m_u64LabelRevision = 0;
    std::optional<std::string> m_optBaseSubmissionId;
    std::optional<std::string> m_optBaseAnnotationDigest;

    // AI QC 目标。
    std::string m_strSubmissionId;
    std::string m_strAnnotationDigest;
    std::uint64_t m_u64Round = 0;
    AiQcRef m_qcRef;
    std::string m_strQcReportSha256;
    /// 冻结的已发布 annotation JSONL 条目与 Blob 摘要；QC 任务由入口从流转移入。
    std::string m_strAnnotationPath;
    std::string m_strQcAnnotationBlobId;
    std::string m_strQcAnnotationSha256;
    /// 窗口内完整覆盖的冻结 segment；不进入基础 input digest，单独随命令冻结。
    std::vector<AiQcSegment> m_vQcSegments;

    /// 上述字段（不含本字段）的规范 JCS-SHA256；同一输入在任何节点得到同一值。
    std::string m_strInputDigest;
};

struct AiTaskInputResult {
    AiTaskInputStatus m_eStatus = AiTaskInputStatus::kUnavailable;
    std::string m_strCode;
    std::string m_strMessage;
    AiTaskInput m_input;
};

/** @brief 入口读取已核验 Blob 正文的只读回调；apply 不得使用。 */
using AiTaskInputBlobReader =
    std::function<bool(const std::string &, std::string &, std::uint64_t, bool *)>;

/**
 * @brief 只用 MetaState 与入口证据复核并冻结输入。
 *
 * 会二次确认：预览包/版本属于项目且 PUBLISHED、预览版本 Manifest 摘要等于证据、预览
 * Manifest 的 `previews/index.json` 条目 Blob 等于证据、该 Blob 的对象记录属于项目、
 * COMMITTED 且 `sha256` 等于证据；不读取 Blob 正文。随后复用同一套源/工作区/标签/
 * 标注基准/QC 流转校验。
 */
AiTaskInputResult readAiTaskInputWithPreviewEvidence(MetaState &meta,
                                                     const AiTaskInputRequest &request,
                                                     const AiPreviewIndexEvidence &evidence);

/**
 * @brief MetaState-only 复核冻结 QC 标注工件引用。
 *
 * 要求源版本仍 PUBLISHED/未删除、Manifest 摘要匹配、恰好一个 `annotation` 条目且
 * path/blob_id 与冻结值逐字一致、对象属于项目、COMMITTED 且 sha256 等于冻结摘要。
 * 不读取 Blob 正文；供 create apply 与 GET stale 使用。
 */
AiTaskInputResult verifyAiQcAnnotationRef(MetaState &meta, const std::string &strProjectId,
                                          const AiSourceRef &source,
                                          const std::string &strAnnotationPath,
                                          const std::string &strBlobId,
                                          const std::string &strSha256);

/**
 * @brief 从冻结的已发布 annotation JSONL 提取窗口内完整 segment。
 *
 * 只接受与窗口有交集且完全落在 `[start_us,end_us)` 的事件；边界切割、缺标签/
 * 非映射字段、重复事件、空结果均返回确定性拒绝，不静默忽略。读取正文需要入口
 * 提供的 Blob 回调，apply 不得调用。
 */
AiTaskInputResult readAiQcSegmentsForWindow(MetaState &meta, const AiTaskInput &input,
                                            std::uint64_t u64StartUs,
                                            std::uint64_t u64EndUs,
                                            const AiTaskInputBlobReader &fnReadBlob,
                                            std::vector<AiQcSegment> &vSegments,
                                            bool bRequireAllEvents = false,
                                            bool bQcSyncEpisode = false);

/**
 * @brief 纯解析请求：预览绑定的源包/工作区版本与 raw 指纹由入口从已核验状态传入。
 *
 * `m_u64PreviewSourceVersion` 是工作区首次准备时固定的版本，不是 AI 任务随后的标注版本；
 * 预览索引的 `source.version` 必须与它一致。
 */
struct AiPreviewIndexParseRequest {
    std::string m_strProjectId;
    std::string m_strPackageId;
    std::uint64_t m_u64PreviewSourceVersion = 0;
    std::string m_strWorkspaceRawDigest;
    std::uint64_t m_u64EpisodeIndex = 0;
};

struct AiPreviewIndexParseResult {
    AiTaskInputStatus m_eStatus = AiTaskInputStatus::kUnavailable;
    std::string m_strCode;
    std::string m_strMessage;
    std::uint64_t m_u64EpisodeDurationUs = 0;
    /// 预览索引 `source.version`（= 预览生成时固定的源版本，可与任务 source.version 不同）。
    std::uint64_t m_u64SourceVersion = 0;
    /// 目标集 `cameras` 映射：camera_key → 预览内相对路径（按 key 升序）。
    std::vector<std::pair<std::string, std::string>> m_vCameraPaths;
};

/**
 * @brief 从预览索引字节中取目标集的真实时长与成员关系。
 *
 * 要求 `schema_version=1`、`source.package_id/version/raw_digest` 与请求逐字一致、目标集
 * 恰好出现一次且 `duration_us` 为正有界整数。不使用 fps、frame_count、相机段时长，也不
 * 在字段缺失时估算。纯函数，不读状态、不读时钟、不抛异常。
 */
AiPreviewIndexParseResult parseAiPreviewIndexForEpisode(
    const std::string &strIndexBytes, const AiPreviewIndexParseRequest &request);

/** @brief 按固定字段顺序计算输入摘要；不读外部状态。 */
std::string aiTaskInputDigest(const AiTaskInput &input);

/**
 * @brief 构建冻结执行描述符的请求（入口侧，不在 apply 内调用）。
 *
 * `m_input`/`m_evidence` 与创建入口一致；`m_strCameraKey` 指定单一相机；
 * 模型 Profile 字段来自管理员配置冻结值；`m_vIntervalLabelIds`/`m_vPointLabelIds`/
 * `m_vArms` 是操作者选择的标签与机械臂语义。
 */
struct AiFrozenDescriptorRequest {
    AiTaskInputRequest m_input;
    AiPreviewIndexEvidence m_evidence;
    std::string m_strTaskId;
    std::string m_strWindowId;
    std::uint64_t m_u64StartUs = 0;
    std::uint64_t m_u64EndUs = 0;
    std::string m_strCameraKey;
    /// 三路同步整集 QC 的相机键，按授权顺序；非空时必须恰好三项且 `m_strCameraKey` 为空。
    std::vector<std::string> m_vCameraKeys;
    /// 三路同步整集：要求 window=0..集时长、全部冻结段（含 0 点）且 <=20s。
    bool m_bQcSyncEpisode = false;
    std::string m_strProtocol;
    std::string m_strOutputMode;
    std::string m_strBaseUrl;
    std::string m_strModel;
    std::string m_strExpectedResponseModel;
    std::uint64_t m_u64MaxOutputTokens = 0;
    std::optional<double> m_optTemperature;
    std::string m_strChatTokenField;
    std::vector<std::string> m_vIntervalLabelIds;
    std::vector<std::string> m_vPointLabelIds;
    std::vector<std::string> m_vArms;
    /// 整段 Episode QC：要求窗口覆盖全部事件，不可表示边界显式拒绝。
    bool m_bQcWholeEpisode = false;
};

/**
 * @brief 用固定预览索引正文与 MetaState 构建冻结执行描述符。
 *
 * 安全边界：
 *   - 只接受任务创建时冻结的预览包/版本/Manifest 摘要与索引 Blob/摘要；索引正文由调用方
 *     提供的只读回调读取（入口/Worker 侧，apply 不得调用），读后立即校验 SHA-256。
 *   - `preview_source_version` 取自**已校验的索引正文** `source.version`，绝不读取最新
 *     预览或当前工作区作为回退；索引 `source.package_id` 与 `raw_digest` 必须等于任务源。
 *   - 相机必须出现在目标集 `cameras` 映射中，且其路径在冻结预览版本 Manifest 里解析出
 *     Blob 身份；对象必须属于项目、COMMITTED 且摘要一致。
 *   - 标注标签必须与冻结 label revision 的当前标签集一致（revision 不符即 stale），
 *     `label_names` 精确覆盖 interval∪point；QC 段必须来自冻结 annotation 工件且带完整
 *     语义，整段落在窗口内。
 *   - 失败返回确定性状态：输入/描述符不合法为 kInvalidRequest/kIncomplete，冻结状态变化
 *     为 kStale，本地读取失败为 kTransient。
 */
AiTaskInputResult buildAiFrozenExecutionDescriptor(
    MetaState &meta, const AiFrozenDescriptorRequest &request,
    const AiTaskInputBlobReader &fnReadBlob,
    AiFrozenExecutionDescriptor &descriptor);

}  // namespace sp::engine::ai
