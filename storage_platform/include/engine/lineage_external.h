/**
 * @file lineage_external.h
 * @brief 外部血缘记录到实体/关系的纯解析器。
 *
 * 约束：
 *   - 输入是已按 locator 取出的单个 payload 与索引记录；不读文件、不访问状态机。
 *   - 输出主体与关系断言，字段规则来自 docs/data-lineage-design.md §10.2 与 Schema。
 *   - 无法确定的关联保留 gap，不猜测身份或成功关系。
 *   - 解析器只读取注册字段；payload 的扩展键原样保留参与摘要，不被改写。
 *   - 投影是确定性的：links 与 gaps 按固定键排序去重，同一输入总得到同一输出。
 */
#pragma once

#include <string>
#include <vector>

#include "common/jsonutil.h"

namespace sp::engine::lineage {

/**
 * @brief 解析所需的最小上下文（跨记录关联由引擎在调用前冻结）。
 *
 * 上下文只提供“已冻结的事实”，解析器不据此推断未提供的信息：
 *   - 命中的冻结项用于核对；未命中表示未冻结，按记录自身字段投影，不补 gap。
 *   - 形状不合法的冻结项按未提供处理，不让上下文错误否定外部记录。
 */
struct ParseContext {
    std::string m_strProjectId;
    /**
     * @brief 快照成员，形如 {snapshot_id: {members: [...]}}。
     *
     * 成员对象支持 episode_id（业务集标识）、episode_ref（严格 derived_episode 引用）、
     * split（train/val/test）；另兼容 episode_ids、derived_episodes、episode_map 与
     * splits 别名写法。只用于 data_usage/evaluation 的成员与 split 核对。
     */
    Json m_jsSnapshotContext = Json::object();
    /**
     * @brief 已冻结的检查点清单，形如 {inventory_sha256: inventory@1 对象}。
     *
     * 命中时核对 schema_version 与 files 条目；未命中不补 gap：清单文件是否随批
     * 携带由导入阶段按交接清单判定。
     */
    Json m_jsInventories = Json::object();
    /**
     * @brief 已冻结的发布身份，形如 {release_id: {manifest_sha256, model_inventory_sha256}}。
     *
     * 只用于 model_adaptation 的模型清单摘要核对：命中且不一致时不建边并保留 gap。
     */
    Json m_jsReleases = Json::object();
};

/**
 * @brief 一条外部记录投影出的规范事实输入。
 *
 * 字段语义：
 *   - m_jsProducer/m_jsOccurredAt/m_jsEventSeq/m_jsCorrection/m_jsSource 与索引记录逐字段
 *     相同；m_jsPayload 是 locator 选中的未改写对象，二者共同参与 record_sha256。
 *   - m_jsSubject 是严格 entity_ref；data_usage 与 model_adaptation 没有自身实体，取 null。
 *   - m_vLinks 是已按注册表校验的 relation_assertion；解析器生成的 m_vGaps 原因固定使用
 *     item_reason 中表示“证据/引用未到”的 REFERENCE_MISSING，payload 自带 gap 保留原原因。
 */
struct ParsedRecord {
    std::string m_strRecordType;
    std::string m_strRecordId;
    Json m_jsProducer;
    Json m_jsOccurredAt;
    Json m_jsEventSeq;
    Json m_jsCorrection;
    Json m_jsSource;
    Json m_jsSubject;
    Json m_vLinks = Json::array();
    Json m_vGaps = Json::array();
    Json m_jsPayload;
};

/**
 * @brief 解析一条外部记录。
 *
 * @param strRecordType index_record.record_type。
 * @param payload    按 locator 选中的业务对象。
 * @param indexRecord 原始 index_record（producer/occurred_at/event_seq/correction/source）。
 * @return false 表示记录无效；errorCode 使用 item_reason 固定值（INVALID_PAYLOAD 或
 *         UNSUPPORTED_PARSER），errorMessage 给出确定的字段名与原因。
 */
bool parseExternalRecord(const std::string &strRecordType, const Json &jsPayload,
                         const Json &jsIndexRecord, const ParseContext &ctx, ParsedRecord &out,
                         std::string &strErrorCode, std::string &strErrorMessage);

}  // namespace sp::engine::lineage
