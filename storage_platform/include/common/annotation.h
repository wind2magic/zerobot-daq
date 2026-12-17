#pragma once

/**
 * @file annotation.h
 * @brief 时间标注的后端中立契约：校验、JSONL 序列化与 Manifest 判定。
 *
 * 约束：
 *   - 放在 common/ 而不是引擎内：校验与序列化必须对同一份输入得出完全相同的校验结论、
 *     JSONL 字节与路径（§7 兼容层）。两个后端都调用这里，避免各写一份事件/标签校验
 *     导致换后端后行为漂移。
 *   - 未知键一律拒绝，避免自由字段退化成垃圾桶。
 *   - 定义见 docs/lerobot-annotation-design.md §3/§4。
 */

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>

#include "common/jsonutil.h"

namespace sp {

// JSONL 的 schema_version 与在源包中的固定命名空间（§4.3/§11.1）。
// v2 起：首行固定 episode 记录（总是存在，空事件集也写），事件带 record/attrs。
inline constexpr int kAnnotationJsonlSchemaVersion = 2;
inline constexpr int kAnnotationJsonlSchemaVersionV1 = 1;
inline constexpr const char *kAnnotationRole = "annotation";
// 行记录的判别键（§11.1）。
inline constexpr const char *kAnnotationRecordEpisode = "episode";
inline constexpr const char *kAnnotationRecordEvent = "event";
// 事件 attrs 白名单（§11.1）：未知键或非法值一律 422。
inline constexpr const char *kAnnotationAttrArm = "arm";
inline constexpr const char *kAnnotationAttrObjectId = "object_id";
// 事件 kind（§4.2）。
inline constexpr const char *kAnnotationKindInterval = "interval";
inline constexpr const char *kAnnotationKindPoint = "point";

/**
 * @brief JSONL 的固定相对路径。
 * @param strPrefix 路径前缀，v1/v2 命名空间都由调用方给出。
 * @return <prefix>episode-{index:06d}.jsonl。
 */
std::string annotationJsonlPath(const std::string &strPrefix, uint64_t u64EpisodeIndex);

/**
 * @brief 由 v1 前缀推导 v2 命名空间（§11.1）。
 * @return 非 "v1/" 结尾的前缀原样返回。
 * @note 配置只给 ANNOTATION_PATH_PREFIX=v1 前缀；迁移期内 v1/v2 双路径并存。
 */
std::string annotationPathPrefixV2(const std::string &strPrefixV1);

/**
 * @brief 提交该 episode 后 Manifest 需要的净条目数（§4.3 容量预检）。
 *
 * - 提交只新增一条 v2 条目，并移除该 episode 的 v1 条目（惰性迁移）与旧 v2 条目
 *   （同路径替换）。
 * - 因此只有 v1 的迁移场景在满容量时不增加条目数；按"新增 1 条"计算会误报 413。
 * - strLegacyV1 为空表示该部署没有 v1 前缀。
 */
std::size_t annotationRequiredEntryCount(const Json &jsEntries, const std::string &strPathV2,
                                         const std::string &strLegacyV1);

/**
 * @brief 是否为失败原因词表中的合法取值。
 * @note 固定词表见方案 §6.3，共 11 项，服务端校验，不接受自造取值；Web 工作台
 *       （`web/src/annotation/model.ts::kFailureReasonList`）维护同一份列表。
 */
bool isAnnotationFailureReason(const std::string &strReason);

/** @brief v1 上转换或未提供时统一的 episode 形状：各字段为 null（§11.1）。 */
Json emptyAnnotationEpisodeFields();

/**
 * @brief 校验 episode 记录（§11.1）。
 *
 * - 字段白名单：instruction/outcome/failures/ontology_version。
 * - `instruction.source ∈ {annotator,dataset,station_sidecar}`，`outcome` 只四个取值。
 * - `failures[]` 不超过 16 项，每项只含 reason/at_us。
 * - u64DurationUs 供时长相关字段做上界校验。
 * @param strError 返回 false 时填入可定位原因。
 */
bool validateAnnotationEpisode(const Json &jsEpisode, uint64_t u64DurationUs,
                               std::string &strError);

/**
 * @brief 校验审核上下文（§5）。
 *
 * - 字段白名单、决策取值、rule_ids ≤16、reason ≤512 字节、qc_ref 形状。
 * - 服务端填写字段一律不接受客户端提供：reviewer_id/annotator_id/双摘要/submission_id/
 *   review_id/review_seq/created_at/recorded_at。
 * - bEventDecision=true 为 submit 的 review（ADJUST/RELABEL），false 为独立审核接口
 *   （ACCEPT/REJECT_DATA/ESCALATE）。
 */
bool validateAnnotationReview(const Json &jsReview, bool bEventDecision, std::string &strError);

/**
 * @brief 校验事件数组（§4.2/§11.1）。
 *
 * - u64DurationUs 为 0 表示时长未知，此时只做下界与 kind 校验。
 * - 未知键一律拒绝，草稿与提交同一口径，避免"草稿里有、发布后没有"。
 * - `record` 必须缺省或 "event"。
 * - `label_id` 可选：缺省/空串表示 clip 标签尚未提升为项目标签，由 `note` 承载标签
 *   文本；显式给出时必须是 32 位小写十六进制。
 * - `attrs` 只接受 arm ∈ {left,right,both} 与 ≤64 字符的 object_id（`[A-Za-z0-9_.:-]`）。
 * @param nMaxEvents    每 episode 的事件数上限。
 * @param nMaxNoteBytes 备注的 UTF-8 字节上限。
 */
bool validateAnnotationEvents(const Json &jsEvents, uint64_t u64DurationUs, int nMaxEvents,
                              size_t nMaxNoteBytes, std::string &strError);

/**
 * @brief 由 episode 记录与草稿事件序列化为 v2 JSONL（§11.1）。
 *
 * - 首行恒为 episode 记录，事件为空也写；零字节 Blob 不能表示已提交空集。
 * - 其后事件按 (start_us,end_us,event_id) 升序，每行一条，行尾 LF，UTF-8。
 * - 事件保留 `attrs` 并写 `record:"event"`。
 * @param mapLabelNames label_id 到固化名称的映射；提交时调用方已确认这些标签仍 active，
 *                      任一事件缺少名称即失败，不静默写空名。
 * @param strError      返回 false 时填入可定位原因。
 */
bool serializeAnnotationJsonl(uint64_t u64EpisodeIndex, const Json &jsEpisode,
                              const Json &jsEvents,
                              const std::map<std::string, std::string> &mapLabelNames,
                              std::string &strOut, std::string &strError);

/**
 * @brief JSONL 解析结果，读取历史版本用。
 * @note v2 取首行 episode 记录；v1 上转换（§11.1/§4.3）时事件照旧，episode 各字段为
 *       null 且不写回。
 */
struct AnnotationJsonlDoc {
    int m_nSchemaVersion = kAnnotationJsonlSchemaVersionV1;
    bool m_bHasEpisodeRecord = false;
    Json m_jsEpisode = Json();      // v1 上转换时各字段为 null
    Json m_jsEvents = Json::array();
};

/**
 * @brief 解析标注 JSONL。
 * @throws err::internal（500）：坏行。已发布数据不应损坏。
 */
AnnotationJsonlDoc parseAnnotationJsonl(const std::string &strJsonl);

/**
 * @brief 校验标签列表（§4.1）。
 *
 * - 最多 nMaxLabels 个；名称非空且 ≤64 个 Unicode 标量；颜色 #RRGGBB。
 * - label_id 为空（待分配）或 32 位十六进制。
 * - 名称按 case-fold 唯一，label_id 唯一；active 必须是布尔。
 */
bool validateAnnotationLabels(const Json &jsLabels, int nMaxLabels, std::string &strError);

/**
 * @brief 校验 Manifest 条目结构。
 * @note 只检查结构，不追溯应用新的路径/ID 规则；条目为对象，role/path/blob_id 为字符串。
 *       失败返回 false 并填充可定位原因。
 */
bool validateAnnotationManifestEntries(const Json &jsEntries, std::string &strError);

/**
 * @brief 从版本 Manifest 的 entries 识别 LeRobot v3 数据集根（§3.1）。
 *
 * - 成功时 strRoot 为根目录，可为空表示 Manifest 根。
 * - 要求 meta/info.json、episodes/data 的 parquet 与 videos/<camera>/ 下的 .mp4 都属同一
 *   raw 根。
 * @param strReason 失败时填入原因。
 */
bool detectLeRobotV3DatasetRoot(const Json &jsEntries, std::string &strRoot,
                                std::string &strReason);

/**
 * @brief raw 条目（path -> blob_id）的规范化摘要（§3.2 原始映射指纹）。
 * @throws sp::Error(invalid_manifest)：entries 形状非法，不泄漏 JSON 类型异常。
 */
std::string rawMappingDigest(const Json &jsEntries);

}  // namespace sp
