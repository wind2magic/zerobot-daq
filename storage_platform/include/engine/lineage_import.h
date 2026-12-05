/**
 * @file lineage_import.h
 * @brief 血缘交接目录的引擎侧导入计划与逐项裁决。
 *
 * 约束：
 *   - 只读取已解析的 index/manifest 对象；文件字节校验由调用方在读取阶段完成。
 *   - 单个记录失败不终止整批；逐项 status 与 reason_code 固定，供任务详情读取。
 *   - 记录类型、payload 版本与平台命名空间约束来自编译期注册表。
 */
#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "common/jsonutil.h"

namespace sp::engine::lineage {

/** @brief 逐项状态（与 HTTP item_status 一致）。 */
enum class ImportItemStatus {
    kAccepted,
    kAlreadyReceived,
    kPendingReference,
    kInvalid,
    kConflict,
    kUnsupported,
    kCanceled,
};

/** @brief 逐项状态的线上文本（与 Schema item_status 一致）；越界枚举值返回 invalid。 */
const char *importItemStatusText(ImportItemStatus eStatus);

/** @brief 一条记录的计划结果。 */
struct ImportPlanItem {
    /** @brief index.records 的下标，从 0 起；计划项按该值升序。 */
    size_t m_nOrdinal = 0;
    std::string m_strRecordType;
    std::string m_strRecordId;
    /** @brief ImportItemStatus 的线上文本；由 importItemStatusText 生成。 */
    std::string m_strStatus;
    /** @brief 原因码；accepted 时为空（线上为 null）。 */
    std::string m_strReasonCode;
    /** @brief producer 自身形状合法时复制源 JSON，便于任务详情诊断；否则为 null。 */
    Json m_jsProducer;
    /** @brief source 自身形状合法时复制源 JSON，便于任务详情诊断；否则为 null。 */
    Json m_jsSource;
};

/** @brief 整批计划；整批失败时 m_strErrorCode 非空。 */
struct ImportPlan {
    bool m_bOk = false;
    std::string m_strErrorCode;
    std::string m_strErrorMessage;
    std::string m_strTransferId;
    std::vector<ImportPlanItem> m_vItems;
};

/**
 * @brief 校验 index 与 transfer manifest 的一致性并生成逐项计划。
 *
 * @param jsIndex    已解析的 lineage_index 对象。
 * @param jsManifest 已解析的 transfer_manifest 对象。
 * @return false 表示整批不可受理（m_strErrorCode/m_strErrorMessage 给出原因）。
 */
bool planLineageImport(const Json &jsIndex, const Json &jsManifest, ImportPlan &plan);

}  // namespace sp::engine::lineage
