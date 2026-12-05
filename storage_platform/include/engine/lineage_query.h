/**
 * @file lineage_query.h
 * @brief 血缘固定水位查询的图遍历核心。
 *
 * 约束：
 *   - 遍历只使用该水位前有效的事实支持边；pending/conflict 关系只作为 gaps。
 *   - trace 与 impact 的方向、分类、是否继续传播由关系注册表决定。
 *   - IMPACT 为每个可达非根实体输出各不相同的传播状态，每条保留最短说明路径；
 *     TRACE 的 impacts 恒为空。
 *   - 输出顺序、计数与截断原因必须确定，同一快照与请求得到同一报告。
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "common/jsonutil.h"

namespace sp::engine::lineage {

enum class QueryDirection { kTrace, kImpact };

/** @brief 报告中的一个节点。 */
struct QueryNode {
    std::string m_strNodeId;
    Json m_jsRef;
    std::string m_strState;
};

/** @brief 报告中的一条支持边。 */
struct QueryEdge {
    std::string m_strRelationId;
    std::string m_strType;
    std::string m_strFromNodeId;
    std::string m_strToNodeId;
    std::string m_strScope;
    std::vector<std::string> m_vInputRoles;
    std::vector<std::string> m_vEvidenceIds;
    std::string m_strFactSha256;
    uint64_t m_u64ValidFromSeq = 0;
    Json m_jsValidToSeq = nullptr;
};

/**
 * @brief 遍历状态（§13.2）。
 *
 * 分类反映当前运行观察/用途，training_basis 与 runtime_basis 独立保留；分支各自复制，
 * 不能把一条已确认路径的等级传播给另一条仅声明的路径。
 */
struct PropagationState {
    std::string m_strClassification = "SOURCE";
    std::string m_strTrainingBasis = "UNKNOWN";
    std::string m_strRuntimeBasis = "NOT_APPLICABLE";
    bool m_bInherited = false;
    std::vector<std::string> m_vInputRoles;  // 路径上 input_roles 的并集，升序去重
};

/** @brief 一条影响行：一个终点实体的一个传播状态及其最短说明路径。 */
struct QueryImpact {
    std::string m_strNodeId;
    Json m_jsRef;
    PropagationState m_state;
    std::vector<std::string> m_vPathRelationIds;  // 按遍历顺序；长度即路径边数
    std::vector<std::string> m_vEvidenceIds;      // 路径上证据并集，升序去重
    std::vector<std::string> m_vGapCodes;         // 本报告已枚举的缺口代码
};

/** @brief 已枚举子图的计数；只统计实际返回的条目。 */
struct QueryCounts {
    size_t m_nNodes = 0;
    size_t m_nEdges = 0;
    size_t m_nGaps = 0;
    size_t m_nImpacts = 0;
};

/**
 * @brief 覆盖范围：只声明“平台已登记证据”，不声称外部全量（§13.2）。
 *
 * 由引擎在固定水位按已登记事实填写；核心按原值回声并固定 scope 为 REGISTERED_EVIDENCE，
 * 不把缺口代码并入 reasons（reasons 与 gaps 是两套独立口径）。
 */
struct QueryCoverage {
    std::string m_strScope = "REGISTERED_EVIDENCE";
    std::string m_strNativeBackfillState = "NOT_STARTED";
    std::string m_strUsage = "unknown";
    uint64_t m_u64KnownTrainingMembers = 0;
    bool m_bHasConfirmedTrainingMembers = false;
    uint64_t m_u64ConfirmedTrainingMembers = 0;
    bool m_bHasUnconfirmedTrainingMembers = false;
    uint64_t m_u64UnconfirmedTrainingMembers = 0;
    std::vector<std::string> m_vReasons;
};

/** @brief 该水位内的一条有效支持边（由引擎从存储记录投影）。 */
struct StoredEdge {
    std::string m_strRelationId;
    std::string m_strType;
    std::string m_strFromNodeId;
    std::string m_strToNodeId;
    std::string m_strScope;
    std::string m_strFactSha256;
    std::vector<std::string> m_vInputRoles;
    std::vector<std::string> m_vEvidenceIds;
    uint64_t m_u64ValidFromSeq = 0;
    Json m_jsValidToSeq = nullptr;
};

/** @brief 该水位内已知的节点定义。 */
struct StoredNode {
    std::string m_strNodeId;
    Json m_jsRef;
    std::string m_strState;
};

/** @brief 引擎按固定水位组装的只读快照。 */
struct GraphSnapshot {
    std::vector<StoredNode> m_vNodes;
    std::vector<StoredEdge> m_vEdges;
    std::vector<Json> m_vGaps;
    QueryCoverage m_coverage;
};

/** @brief 一次查询的请求参数；limit 只影响分页，不改变遍历结果。 */
struct QueryRequest {
    std::string m_strProjectId;
    Json m_jsRoot;
    QueryDirection m_direction = QueryDirection::kTrace;
    std::vector<std::string> m_vPurposes;
    uint64_t m_u64AsOfRegistrationSeq = 0;
    size_t m_nMaxDepth = 8;
    size_t m_nMaxNodes = 200;
    size_t m_nMaxEdges = 400;
};

/** @brief 完整报告（分页由调用方按 limit 处理）。 */
struct QueryResult {
    std::vector<QueryNode> m_vNodes;
    std::vector<QueryEdge> m_vEdges;
    std::vector<Json> m_vGaps;
    std::vector<QueryImpact> m_vImpacts;
    QueryCounts m_counts;
    QueryCoverage m_coverage;
    bool m_bTruncated = false;
    std::vector<std::string> m_vTruncationReasons;
    std::string m_strError;
};

/**
 * @brief 在固定快照上执行 trace/impact。
 *
 * @return false 表示根引用非法或快照不满足遍历前提（m_strError 给出原因）。
 */
bool runLineageQuery(const GraphSnapshot &snapshot, const QueryRequest &request,
                     QueryResult &result);

}  // namespace sp::engine::lineage
