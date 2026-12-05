/**
 * @file lineage_adapters.h
 * @brief 平台内部事实到 native@1 投影的纯适配器。
 *
 * 约束：
 *   - 输入是已由引擎读取的现有业务对象；适配器不读状态机、文件、时钟或网络。
 *   - 输出必须是 lineage::validateNativeFact 可通过的完整 native_fact；缺失关联输出 gap。
 *   - 身份、摘要与 source/native 引用遵循 docs/data-lineage-design.md §10.2/§17.5。
 *
 * 源摘要口径（§17.5）：
 *   - PACKAGE_MANIFEST / WORKFLOW_HISTORY 的副本是“JCS(原对象) + LF”，sha256 由适配器
 *     自行计算，调用方无需提供。
 *   - 其余普通文件（转换报告、JSONL、QC 单集、冻结 snapshot）保持原文件字节，适配器
 *     无法从已解析对象还原这些字节，故必须经由 AdapterContext::m_jsSourceSha256 提供。
 *
 * 输入对象的字段名兼容平台既有别名（如 package_id/id、manifest_digest/digest）。
 * 上下文中形状不合法的冻结项按“未提供”处理，不用上下文错误否定业务对象本身。
 */
#pragma once

#include <functional>
#include <string>

#include "common/jsonutil.h"

namespace sp::engine::lineage {

/**
 * @brief 适配器共享上下文：入库 episode 映射、成功转换来源与已冻结证据。
 *
 * m_jsEpisodeMap 支持三种形状（只使用显式字段，绝不从文件名/标签推断）：
 *   1. 数组：[{path, role?, file_sha256?, episode_id, package_ref?}]；
 *   2. 对象：{ingest_mapping: [...]}（source-context.json 的整段上下文）；
 *   3. 对象：{"<path>": "<episode_id>"} 或 {"<path>": {episode_id, file_sha256?, ...}}。
 * 匹配只看 path/role/file_sha256 显式字段；role 非空时只匹配同角色条目，避免同摘要的
 * 辅助文件被误判入库。同一 Manifest 条目解析出多个不同 episode_id 视为歧义，只登记 gap。
 *
 * m_jsConversionSources 形如 source-context.json 的 conversion 段：
 *   {state, source_ref: {package_id, version, manifest_digest?},
 *    result_ref: {package_id, version, manifest_digest}}。
 * 只读取已冻结的固定包版本；缺字段不反推。
 */
struct AdapterContext {
    Json m_jsEpisodeMap = Json::object();
    Json m_jsConversionSources = Json::object();
    /**
     * @brief 普通文件原字节摘要：{"<source.path>": "<64 位小写十六进制>"}。
     *
     * 用于转换报告、正式 JSONL、QC 单集、冻结 snapshot/splits 与快照成员证据文件；
     * 缺失时相应适配器报错（source.sha256 是 Schema 必填，不能伪造）。
     */
    Json m_jsSourceSha256 = Json::object();
    /**
     * @brief 已冻结的 annotation/qc/review 实体引用。
     *
     * 两种形状：
     *   1. 扁平对象或数组：键为规范证据键
     *      "annotation/<id>/v<ver>/episode/<idx>"、"qc/<id>/v<ver>/episode/<idx>"、
     *      "review/<review_id>"；值为 entity_ref，或带 subject 的 native_fact；
     *   2. 按成员证据文件分组：{"<evidence_file>": {"annotation": ref, "qc": ref,
     *      "review": ref}}。
     * review 的 QC 摘要与 snapshot 的 QC 摘要无法从证据正文重算，必须由已投影事实冻结。
     */
    Json m_jsEvidenceRefs = Json::object();
    /**
     * @brief 已解析的快照成员证据正文：{"<evidence_file>": <证据对象>}。
     *
     * 证据对象即冻结目录中的逐集证据 JSON（lerobot/annotation/qc/review 段），由引擎
     * 读取后提供；适配器不读文件。
     */
    Json m_jsSnapshotEvidence = Json::object();
};

/**
 * @brief 已提交 Blob 的最小事实投影。
 *
 * 由调用方按引擎对象记录填入；适配器层不读状态机、文件或网络。
 */
struct BlobFact {
    std::string m_strProjectId;
    std::string m_strSha256;
    bool m_bCommitted = false;
};

/** @brief 按 blob_id 查询已提交 Blob 事实；记录不存在返回 false。 */
using BlobFactLookup = std::function<bool(const std::string &strBlobId, BlobFact &out)>;

/** @brief 线上反馈原始包严格识别结果。 */
enum class OnlineFeedbackStatus {
    kOrdinary, /**< 未携带线上反馈标签的普通包。 */
    kResolved, /**< 标签、Manifest 与 Blob 身份完全一致。 */
    kInvalid,  /**< 携带标签但身份不完整、不一致或不可达。 */
};

/** @brief 线上反馈原始包唯一的 raw HDF5 事实。 */
struct OnlineFeedbackSource {
    std::string m_strEpisodeId;
    std::string m_strPath;
    std::string m_strSha256;
};

/**
 * @brief 从线上反馈原始包 Manifest 解析唯一 episode 映射。
 *
 * 只有同时满足以下条件才返回 kResolved 并写入 ctx.m_jsEpisodeMap：
 *   - metadata.tags 同时给出非空 online_feedback_episode_id 与
 *     online_feedback_raw_sha256；
 *   - entries 恰好有一个 role=raw 的 .hdf5/.h5 条目，路径是安全的相对原路径；
 *   - 该条目的 Blob 已提交、属于当前项目，实际 Blob 摘要与标签摘要一致；
 *   - 条目若自带 sha256，必须与 Blob 实际摘要一致。
 *
 * 未携带任一标签时返回 kOrdinary，不从文件名或角色推断。标签不完整、重复 raw、
 * Blob 缺失/跨项目/未提交或摘要不一致时返回 kInvalid，并清空 ctx.m_jsEpisodeMap。
 */
OnlineFeedbackStatus resolveOnlineFeedbackPackageContext(
    const std::string &strProjectId, const Json &jsVersionManifest,
    const BlobFactLookup &fnLookup, AdapterContext &ctx, OnlineFeedbackSource &source,
    std::string &strError);

/**
 * @brief 在内存副本中核对/补齐转换报告的 source 固定包身份。
 *
 * - 报告 source 已声明 package_id/version 时必须与权威任务来源一致，否则失败；
 * - 只声明其中一项视为畸形，不猜测另一项；
 * - 两项都缺时，仅 bFillMissing=true 才从权威来源补入 package_id/version。
 *
 * 始终返回新副本，不修改原始报告对象或它对应的已发布字节；除补入的两个字段外，
 * 不重写报告其他字段。
 */
bool prepareConversionReportSource(const Json &jsReport, const Json &jsAuthoritativeSource,
                                   bool bFillMissing, Json &jsOut, std::string &strError);

/**
 * @brief 转换报告是否精确指向线上反馈原始包的唯一 HDF5。
 *
 * 要求 provenance.hdf5_digest 等于实际固定 Blob 摘要，且 episode_map 恰有一项、
 * 其 path 等于原始包的唯一 raw HDF5 路径。任一不符都返回 false，不建立 derived_from。
 */
bool conversionReportMatchesOnlineFeedbackSource(const Json &jsReport,
                                                 const std::string &strRawPath,
                                                 const std::string &strRawSha256);

/**
 * @brief 已发布包版本的 Manifest 投影。
 *
 * @param jsPackageMeta     固定包版本身份 {package_id|id, version, manifest_digest|digest}。
 * @param jsVersionManifest 已发布 Manifest 原对象（entries/metadata）。
 * @param ctx               入库映射；仅显式 episode_id 才建 stored_as。
 * @return false 表示输入非法或关系数超过单事实上限（应先规范化再分片）。
 */
bool projectPlatformPackage(const Json &jsPackageMeta, const Json &jsVersionManifest,
                            const AdapterContext &ctx, Json &jsFact, std::string &strError);

/**
 * @brief 成功转换的投影。
 *
 * @param jsConversionReport      conversion/report.json 的已解析对象。
 * @param jsResultVersionManifest 结果包固定版本身份（必要时可含 result_ref 包装）。
 * @param ctx                     成功转换来源与入库映射；state/status 非成功时返回错误。
 * @return false 表示失败任务、引用不一致或缺少源字节摘要，不伪造 converted_to。
 */
bool projectPlatformConversion(const Json &jsConversionReport,
                               const Json &jsResultVersionManifest, const AdapterContext &ctx,
                               Json &jsFact, std::string &strError);

/**
 * @brief 正式标注提交的投影。
 *
 * @param jsAnnotationVersion 标注固定身份 {package_id, version, episode_index,
 *                            annotation_digest}，可带 manifest_digest/source_ref；
 *                            manifest_digest 缺失时按同包同版本从转换结果来源补齐。
 * @param jsEpisodeEntry      正式 JSONL 中 locator 选中的行；可选 line 指定行号（默认 1）。
 * @return false 表示缺少标注身份或固定包版本摘要。
 */
bool projectPlatformAnnotation(const Json &jsAnnotationVersion, const Json &jsEpisodeEntry,
                               const AdapterContext &ctx, Json &jsFact, std::string &strError);

/**
 * @brief 固定 QC 结果的投影；主体摘要取完整单集对象 JCS，绝不取索引汇总行。
 *
 * @param jsQcIndexEntry  QC 结果包固定版本：可直接给 {package_id, version,
 *                        manifest_digest}，也可给含 result_ref 的 qc/index.json；
 *                        source 段只是被检来源包，不用于 source_ref。
 * @param jsQcEpisode     qc/episodes/{episode_index:06d}.json 的完整对象。
 * @param jsAnnotationRef 被检标注引用；支持 entity_ref、qc_ref 或证据 annotation 段。
 * @return false 表示缺少固定包版本或单集文件字节摘要。
 */
bool projectPlatformQc(const Json &jsQcIndexEntry, const Json &jsQcEpisode,
                       const Json &jsAnnotationRef, const AdapterContext &ctx, Json &jsFact,
                       std::string &strError);

/**
 * @brief 追加审核记录的投影。
 *
 * @param jsReviewBody workflow/reviews/{review_id}.json 的完整正文。
 * @param ctx          已冻结的 QC 实体引用（QC 摘要不在 review 正文内）。
 * @return false 表示正文缺少构成 WORKFLOW_HISTORY 的固定身份字段。
 */
bool projectPlatformReview(const Json &jsReviewBody, const AdapterContext &ctx, Json &jsFact,
                           std::string &strError);

/**
 * @brief 冻结快照的投影。
 *
 * @param jsSnapshot snapshot.json 的已解析对象（episodes/splits_file/splits_sha256）。
 * @param jsSplits   固定 splits.json；成员 split 只按 episode_id 映射，不重新划分。
 * @param ctx        导出文件字节摘要、成员证据正文及已冻结证据引用。
 * @return false 表示缺少 snapshot_id 或导出文件字节摘要。
 */
bool projectPlatformSnapshot(const Json &jsSnapshot, const Json &jsSplits,
                             const AdapterContext &ctx, Json &jsFact, std::string &strError);

}  // namespace sp::engine::lineage
