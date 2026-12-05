#pragma once

/**
 * @file annotationrec.h
 * @brief 时间标注工作区、标签集、剧集与评审记录的 JSON 编解码。
 *
 * 布局见 `docs/lerobot-annotation-design.md` §4.4 的 distributed 版；与 `webrecord.h`
 * 同构，值以 JSON 存于 meta CF，键布局见 `keycodec.h`。
 *
 * 约束：
 *   - 解码对缺失字段取默认值；只有 JSON 不合法时返回 `std::nullopt`。
 *   - 标签数组保持写入顺序，标签集 `revision` 是唯一的并发判据。
 */

#include <optional>
#include <string>

#include "common/jsonutil.h"
#include "engine/types.h"

namespace sp {
namespace engine {

/** @brief 编码标注工作区记录，含 prep 与 preview 两个阶段的状态。 */
std::string encodeAnnotationWorkspace(const AnnotationWorkspaceRecord &record);
/** @brief 解码标注工作区记录。 */
std::optional<AnnotationWorkspaceRecord> decodeAnnotationWorkspace(const std::string &strJson);

/** @brief 编码标签集记录及其标签数组。 */
std::string encodeAnnotationLabels(const AnnotationLabelSetRecord &record);
/** @brief 解码标签集记录；缺少 `active` 的标签按启用处理。 */
std::optional<AnnotationLabelSetRecord> decodeAnnotationLabels(const std::string &strJson);

/** @brief 编码剧集记录，含草稿正文、发布版本与租约字段。 */
std::string encodeAnnotationEpisode(const AnnotationEpisodeRecord &record);
/** @brief 解码剧集记录；缺少 `lease_purpose` 时按 `annotation` 处理。 */
std::optional<AnnotationEpisodeRecord> decodeAnnotationEpisode(const std::string &strJson);

/** @brief 编码评审记录，以 `m_jsBody` 为基底覆盖定位字段。 */
std::string encodeAnnotationReview(const AnnotationReviewRecord &record);
/** @brief 解码评审记录；未知字段原样保留在 `m_jsBody`，顶层不是对象时返回空。 */
std::optional<AnnotationReviewRecord> decodeAnnotationReview(const std::string &strJson);

}  // namespace engine
}  // namespace sp
