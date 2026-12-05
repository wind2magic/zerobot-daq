/**
 * @file lineage_query.cpp
 * @brief 血缘固定水位图遍历：按 §13.2 的传播状态枚举 trace/impact 子图。
 *
 * 约束：
 *   - 只读引擎按水位组装好的快照；不取当前状态、不重查索引、不读外部文件或时钟。
 *   - as_of_registration_seq 只是报告标识：快照已按该水位冻结，本函数不再做水位校验。
 *   - 方向、分类与是否继续传播一律来自编译期注册表，调用方不能覆盖。
 *   - 传播状态逐分支复制；同一条已确认路径的等级不会传给另一条仅声明的路径。
 *   - 输出按 node_id / relation_id / 影响行键排序；同快照同请求得到逐字节相同的结果。
 *   - 触达深度/节点/边上限时保留已枚举子图与边界节点，并按 Schema 枚举给出截断原因。
 */

#include "engine/lineage_query.h"

#include <algorithm>
#include <cstddef>
#include <map>
#include <queue>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "engine/lineage.h"

namespace sp::engine::lineage {
namespace {

// 节点定义状态，取值与 Schema 的 node.state 一致；§17.6 的优先级为
// CONFLICT > PENDING_REFERENCE > KNOWN，序号越大优先级越高。
constexpr char kStateKnown[] = "KNOWN";
constexpr char kStatePending[] = "PENDING_REFERENCE";
constexpr char kStateConflict[] = "CONFLICT";

// 截断原因取自 Schema 的 truncation_reason 枚举；扫描/时间/字节预算属于报告层，
// 本函数只可能触达下面三类遍历边界。
constexpr char kReasonDepth[] = "DEPTH_LIMIT";
constexpr char kReasonNodes[] = "NODE_LIMIT";
constexpr char kReasonEdges[] = "EDGE_LIMIT";

// 分类、训练依据与运行依据的固定取值（与 Schema 枚举逐项一致）。
constexpr char kClassSource[] = "SOURCE";
constexpr char kClassSnapshotOnly[] = "SNAPSHOT_ONLY";
constexpr char kClassDeclaredSource[] = "DECLARED_SOURCE";
constexpr char kClassRunUsageOnly[] = "RUN_USAGE_ONLY";
constexpr char kClassConfirmedTrainUse[] = "CONFIRMED_TRAIN_USE";
constexpr char kClassEvaluationOnly[] = "EVALUATION_ONLY";
constexpr char kClassExcluded[] = "EXCLUDED";
constexpr char kClassPlannedTarget[] = "PLANNED_TARGET";
constexpr char kClassEnvironment[] = "ENVIRONMENT";
constexpr char kClassConfirmedLoad[] = "CONFIRMED_LOAD";
constexpr char kClassConfirmedEpisodeUse[] = "CONFIRMED_EPISODE_USE";

constexpr char kBasisDeclared[] = "DECLARED";
constexpr char kBasisRunUsageOnly[] = "RUN_USAGE_ONLY";
constexpr char kBasisConfirmed[] = "CONFIRMED";
constexpr char kBasisEvaluationOnly[] = "EVALUATION_ONLY";
constexpr char kBasisExcluded[] = "EXCLUDED";
constexpr char kBasisNotApplicable[] = "NOT_APPLICABLE";

constexpr char kRuntimeTargetOnly[] = "TARGET_ONLY";
constexpr char kRuntimeLoadReported[] = "LOAD_REPORTED";
constexpr char kRuntimeEpisodeUseReported[] = "EPISODE_USE_REPORTED";
constexpr char kRuntimeNotApplicable[] = "NOT_APPLICABLE";

/**
 * @brief 同一 node_id 的多份定义按 §17.6 的优先级合并。
 *
 * 同级（包括全部为 KNOWN）保留先出现者：同一快照的重复查询因此稳定。
 */
int stateRank(const std::string &strState) {
    if (strState == kStateConflict) {
        return 2;
    }
    if (strState == kStatePending) {
        return 1;
    }
    return 0;
}

// node.state 只描述节点自身的主体定义；未知取值按 KNOWN 处理，
// 不把上游笔误当成断点（§17.6）。
std::string stateName(const std::string &strState) {
    if (strState == kStateConflict) {
        return kStateConflict;
    }
    if (strState == kStatePending) {
        return kStatePending;
    }
    return kStateKnown;
}

/**
 * @brief purposes 与关系分类的对应关系。
 *
 * 空 purposes 表示不限（§13.1 默认全部）。非空时按固定映射收窄：
 * - source→SOURCE、snapshot→SNAPSHOT_ONLY、declared→DECLARED_SOURCE；
 * - train→RUN_USAGE_ONLY/CONFIRMED_TRAIN_USE/EXCLUDED（运行级使用与排除同属训练用途）；
 * - val、test→EVALUATION_ONLY（两者区别在评估行的 split 上，不在只输出子图的遍历里）；
 * - deployment→PLANNED_TARGET；
 * - runtime→ENVIRONMENT/CONFIRMED_LOAD/CONFIRMED_EPISODE_USE。
 *
 * 未列出的 purpose（如首版拒绝的 planning/diagnostic）不匹配任何分类：遍历不猜测扩展语义。
 */
struct PurposeFilter {
    bool m_bUnlimited = true;
    std::set<std::string> m_setClassifications;

    bool allows(const std::string &strClassification) const {
        return m_bUnlimited || m_setClassifications.contains(strClassification);
    }
};

PurposeFilter buildPurposeFilter(const std::vector<std::string> &vPurposes) {
    static const std::map<std::string, std::vector<std::string>> s_mapPurposes = {
        {"declared", {kClassDeclaredSource}},
        {"deployment", {kClassPlannedTarget}},
        {"runtime", {kClassEnvironment, kClassConfirmedLoad, kClassConfirmedEpisodeUse}},
        {"snapshot", {kClassSnapshotOnly}},
        {"source", {kClassSource}},
        {"test", {kClassEvaluationOnly}},
        {"train", {kClassRunUsageOnly, kClassConfirmedTrainUse, kClassExcluded}},
        {"val", {kClassEvaluationOnly}},
    };
    PurposeFilter filter;
    if (vPurposes.empty()) {
        return filter;
    }
    filter.m_bUnlimited = false;
    for (const std::string &strPurpose : vPurposes) {
        const auto iter = s_mapPurposes.find(strPurpose);
        if (iter == s_mapPurposes.end()) {
            continue;
        }
        filter.m_setClassifications.insert(iter->second.begin(), iter->second.end());
    }
    return filter;
}

// 一条按遍历方向投影后的边；m_strTargetNodeId 是本次查询意义上的“另一端”。
struct DirectedEdge {
    const StoredEdge *m_pEdge = nullptr;
    const RelationDef *m_pRelation = nullptr;
    std::string m_strTargetNodeId;
};

// 邻接表：键为该方向上边的起点 node_id，值为 §13.2 要求的
// (relation_type, 另一端 node_id, relation_id) 稳定排序。
using Adjacency = std::map<std::string, std::vector<DirectedEdge>>;

/**
 * @brief 把快照边投影成单一方向的邻接表。
 *
 * - 未注册类型不参与遍历（注册表是唯一的方向/分类来源）。
 * - 每条边按 trace 或 impact 字段只得到一个可遍历方向；IN 表示“从 to 走到 from”。
 * - purposes 不在这里裁剪：桥接边要留到遍历完再判定（§13.2）；同 relation_id 只保留首次出现。
 */
Adjacency buildAdjacency(const GraphSnapshot &snapshot, QueryDirection direction) {
    Adjacency mapAdjacency;
    std::set<std::string> setSeenRelationIds;
    for (const StoredEdge &edge : snapshot.m_vEdges) {
        const RelationDef *pRelation = findRelation(edge.m_strType);
        if (pRelation == nullptr) {
            continue;
        }
        const std::string &strDirection =
            direction == QueryDirection::kTrace ? pRelation->m_strTrace : pRelation->m_strImpact;
        std::string strSource;
        std::string strTarget;
        if (strDirection == "OUT") {
            strSource = edge.m_strFromNodeId;
            strTarget = edge.m_strToNodeId;
        } else if (strDirection == "IN") {
            strSource = edge.m_strToNodeId;
            strTarget = edge.m_strFromNodeId;
        } else {
            continue;  // 注册表只有 IN/OUT；异常取值不猜测方向
        }
        if (strSource.empty() || strTarget.empty()) {
            continue;
        }
        if (!setSeenRelationIds.insert(edge.m_strRelationId).second) {
            continue;
        }
        mapAdjacency[strSource].push_back(DirectedEdge{&edge, pRelation, strTarget});
    }
    for (auto &pairValue : mapAdjacency) {
        std::vector<DirectedEdge> &vEdges = pairValue.second;
        std::sort(vEdges.begin(), vEdges.end(),
                  [](const DirectedEdge &left, const DirectedEdge &right) {
                      if (left.m_pEdge->m_strType != right.m_pEdge->m_strType) {
                          return left.m_pEdge->m_strType < right.m_pEdge->m_strType;
                      }
                      if (left.m_strTargetNodeId != right.m_strTargetNodeId) {
                          return left.m_strTargetNodeId < right.m_strTargetNodeId;
                      }
                      return left.m_pEdge->m_strRelationId < right.m_pEdge->m_strRelationId;
                  });
    }
    return mapAdjacency;
}

QueryEdge toQueryEdge(const StoredEdge &edge) {
    QueryEdge out;
    out.m_strRelationId = edge.m_strRelationId;
    out.m_strType = edge.m_strType;
    out.m_strFromNodeId = edge.m_strFromNodeId;
    out.m_strToNodeId = edge.m_strToNodeId;
    out.m_strScope = edge.m_strScope;
    out.m_vInputRoles = edge.m_vInputRoles;
    out.m_vEvidenceIds = edge.m_vEvidenceIds;
    out.m_strFactSha256 = edge.m_strFactSha256;
    out.m_u64ValidFromSeq = edge.m_u64ValidFromSeq;
    out.m_jsValidToSeq = edge.m_jsValidToSeq;
    return out;
}

/**
 * @brief 沿一条关系把父状态复制成子状态（§13.2）。
 *
 * 规则映射：
 * - SOURCE 结构边保持已有分类与训练依据（produced_checkpoint 不升级 RUN_USAGE_ONLY）；
 * - SNAPSHOT_ONLY 只改分类，不动 training_basis（快照包含不等于使用）；
 * - DECLARED_SOURCE 仅在尚无 RUN_USAGE_ONLY/CONFIRMED 时置 DECLARED，否则整条边不改状态；
 * - RUN_USAGE_ONLY 置运行级使用，不把已确认的检查点依据降级；
 * - CONFIRMED_TRAIN_USE 置 CONFIRMED；EVALUATION_ONLY 单独成支路；
 * - EXCLUDED 只输出 EXCLUDED 并终止；PLANNED_TARGET 置 TARGET_ONLY 并终止；
 * - ENVIRONMENT 切入环境支路并置 training_basis=NOT_APPLICABLE；
 * - CONFIRMED_LOAD / CONFIRMED_EPISODE_USE 只增加运行观察，保留原 training_basis；
 * - initialized_from / resumed_from 只置 is_inherited，不改依据等级。
 *
 * 未登记分类保持父状态：注册表扩展时宁可少下结论，也不猜测语义。
 */
PropagationState applyTransition(const PropagationState &state, const RelationDef &relation,
                                 const StoredEdge &edge) {
    PropagationState out = state;
    std::set<std::string> setRoles(state.m_vInputRoles.begin(), state.m_vInputRoles.end());
    setRoles.insert(edge.m_vInputRoles.begin(), edge.m_vInputRoles.end());
    out.m_vInputRoles.assign(setRoles.begin(), setRoles.end());
    if (relation.m_strType == "initialized_from" || relation.m_strType == "resumed_from") {
        out.m_bInherited = true;
    }
    const std::string &strClass = relation.m_strClassification;
    if (strClass == kClassSnapshotOnly) {
        out.m_strClassification = kClassSnapshotOnly;
    } else if (strClass == kClassDeclaredSource) {
        // 已有运行级/检查点级依据时保持原状态：声明分支不得覆盖更强结论。
        if (out.m_strTrainingBasis != kBasisRunUsageOnly &&
            out.m_strTrainingBasis != kBasisConfirmed) {
            out.m_strClassification = kClassDeclaredSource;
            out.m_strTrainingBasis = kBasisDeclared;
        }
    } else if (strClass == kClassRunUsageOnly) {
        out.m_strClassification = kClassRunUsageOnly;
        if (out.m_strTrainingBasis != kBasisConfirmed) {
            out.m_strTrainingBasis = kBasisRunUsageOnly;
        }
    } else if (strClass == kClassConfirmedTrainUse) {
        out.m_strClassification = kClassConfirmedTrainUse;
        out.m_strTrainingBasis = kBasisConfirmed;
    } else if (strClass == kClassEvaluationOnly) {
        out.m_strClassification = kClassEvaluationOnly;
        out.m_strTrainingBasis = kBasisEvaluationOnly;
    } else if (strClass == kClassExcluded) {
        out.m_strClassification = kClassExcluded;
        out.m_strTrainingBasis = kBasisExcluded;
    } else if (strClass == kClassPlannedTarget) {
        out.m_strClassification = kClassPlannedTarget;
        out.m_strRuntimeBasis = kRuntimeTargetOnly;
    } else if (strClass == kClassEnvironment) {
        out.m_strClassification = kClassEnvironment;
        out.m_strTrainingBasis = kBasisNotApplicable;
        out.m_strRuntimeBasis = kRuntimeNotApplicable;
    } else if (strClass == kClassConfirmedLoad) {
        out.m_strClassification = kClassConfirmedLoad;
        out.m_strRuntimeBasis = kRuntimeLoadReported;
    } else if (strClass == kClassConfirmedEpisodeUse) {
        out.m_strClassification = kClassConfirmedEpisodeUse;
        out.m_strRuntimeBasis = kRuntimeEpisodeUseReported;
    }
    return out;
}

// 键字段分隔符：注册表分类/依据/角色都是无控制字符的固定词汇，不会与分隔符冲突。
constexpr char kKeySeparator = '\x1f';

/**
 * @brief 影响行去重键（§13.2）：终点 + classification + training_basis + runtime_basis +
 * is_inherited + input_roles 集合。路径不参与：同一状态只保留最短的一条说明路径。
 */
std::string impactKey(const std::string &strNodeId, const PropagationState &state) {
    std::string strKey = strNodeId;
    strKey += kKeySeparator;
    strKey += state.m_strClassification;
    strKey += kKeySeparator;
    strKey += state.m_strTrainingBasis;
    strKey += kKeySeparator;
    strKey += state.m_strRuntimeBasis;
    strKey += kKeySeparator;
    strKey += state.m_bInherited ? '1' : '0';
    for (const std::string &strRole : state.m_vInputRoles) {
        strKey += kKeySeparator;
        strKey += strRole;
    }
    return strKey;
}

/** @brief 一次待结算的遍历标签（广度优先的“边序列标签”）。 */
struct Label {
    std::string m_strNodeId;
    size_t m_nDepth = 0;
    bool m_bContinues = true;
    PropagationState m_state;
    std::vector<std::string> m_vPathRelationIds;
    std::set<std::string> m_setEvidenceIds;
    std::string m_strStateKey;
};

/**
 * @brief 剪枝键：node_id + 传播状态 + 是否继续传播。
 *
 * “终止支路”（impact_continues=false）与“继续支路”必须分开：同状态但更短的终止路径先
 * 到达时，不能让后续更强的继续路径失去展开机会；影响行再按 Schema 的去重键合并。
 */
std::string stateKey(const std::string &strNodeId, const PropagationState &state,
                     bool bContinues) {
    std::string strKey = impactKey(strNodeId, state);
    strKey += kKeySeparator;
    strKey += bContinues ? 'c' : 't';
    return strKey;
}

// 结算顺序：先深度（真正的广度优先），再完整 relation_id 序列字典序（等长路径裁决），
// 最后按 node_id/状态键兜底，避免依赖快照内部顺序。
bool labelBefore(const Label &left, const Label &right) {
    if (left.m_nDepth != right.m_nDepth) {
        return left.m_nDepth < right.m_nDepth;
    }
    if (left.m_vPathRelationIds != right.m_vPathRelationIds) {
        return left.m_vPathRelationIds < right.m_vPathRelationIds;
    }
    if (left.m_strNodeId != right.m_strNodeId) {
        return left.m_strNodeId < right.m_strNodeId;
    }
    return left.m_strStateKey < right.m_strStateKey;
}

struct LabelOrder {
    bool operator()(const Label &left, const Label &right) const {
        return labelBefore(right, left);  // std::priority_queue 是最大堆
    }
};

// 读取 gap 的锚点字段：非空字符串才算锚点；null/缺失/空串都当作“该维度无锚点”。
Json gapAnchor(const Json &jsGap, const std::string &strField, bool &bAnchored) {
    const auto iter = jsGap.find(strField);
    if (iter == jsGap.end() || !iter->is_string() || iter->get<std::string>().empty()) {
        return Json();
    }
    bAnchored = true;
    return *iter;
}

}  // namespace

bool runLineageQuery(const GraphSnapshot &snapshot, const QueryRequest &request,
                     QueryResult &result) {
    result = QueryResult{};
    if (request.m_strProjectId.empty()) {
        result.m_strError = "查询缺少 project_id";
        return false;
    }
    std::string strRefError;
    if (!validateEntityRef(request.m_jsRoot, strRefError)) {
        result.m_strError = "根引用非法：" + strRefError;
        return false;
    }
    const std::string strRootNodeId = nodeId(request.m_strProjectId, request.m_jsRoot);

    // 快照中的已知定义；同一 node_id 出现多份时按状态优先级合并。
    std::map<std::string, const StoredNode *> mapDefinitions;
    for (const StoredNode &node : snapshot.m_vNodes) {
        if (node.m_strNodeId.empty()) {
            continue;
        }
        const auto iter = mapDefinitions.find(node.m_strNodeId);
        if (iter == mapDefinitions.end()) {
            mapDefinitions.emplace(node.m_strNodeId, &node);
            continue;
        }
        if (stateRank(node.m_strState) > stateRank(iter->second->m_strState)) {
            iter->second = &node;
        }
    }
    const auto stateOf = [&mapDefinitions](const std::string &strNodeId) {
        const auto iter = mapDefinitions.find(strNodeId);
        if (iter == mapDefinitions.end()) {
            return std::string(kStatePending);
        }
        return stateName(iter->second->m_strState);
    };

    const PurposeFilter filter = buildPurposeFilter(request.m_vPurposes);
    const Adjacency mapAdjacency = buildAdjacency(snapshot, request.m_direction);
    const bool bImpact = request.m_direction == QueryDirection::kImpact;

    // 根总是返回：快照没有它的定义时用请求中的严格引用占位为 PENDING_REFERENCE（§13.1）。
    QueryNode rootNode;
    rootNode.m_strNodeId = strRootNodeId;
    rootNode.m_strState = stateOf(strRootNodeId);
    const auto iterRootDef = mapDefinitions.find(strRootNodeId);
    if (iterRootDef != mapDefinitions.end() && iterRootDef->second->m_jsRef.is_object()) {
        rootNode.m_jsRef = iterRootDef->second->m_jsRef;
    } else {
        rootNode.m_jsRef = request.m_jsRoot;
    }
    result.m_vNodes.push_back(std::move(rootNode));

    std::set<std::string> setResultNodes{strRootNodeId};
    std::set<std::string> setResultEdges;
    std::set<std::string> setRetainedEdges;
    std::set<std::string> setSettled;
    std::set<std::string> setImpactKeys;
    std::priority_queue<Label, std::vector<Label>, LabelOrder> queueWork;

    // 影响行在被结算时登记：结算顺序保证该状态的路径已是“最短、等长取字典序最小”。
    const auto recordImpact = [&result, &setImpactKeys, &mapDefinitions,
                               &strRootNodeId](const Label &label) {
        if (label.m_strNodeId == strRootNodeId) {
            return;  // impacts 只含可达非根实体
        }
        if (!setImpactKeys.insert(impactKey(label.m_strNodeId, label.m_state)).second) {
            return;  // 同状态已有更短/更小的说明路径
        }
        QueryImpact impact;
        impact.m_strNodeId = label.m_strNodeId;
        const auto iterDefinition = mapDefinitions.find(label.m_strNodeId);
        if (iterDefinition != mapDefinitions.end()) {
            impact.m_jsRef = iterDefinition->second->m_jsRef;
        }
        impact.m_state = label.m_state;
        impact.m_vPathRelationIds = label.m_vPathRelationIds;
        impact.m_vEvidenceIds.assign(label.m_setEvidenceIds.begin(),
                                     label.m_setEvidenceIds.end());
        result.m_vImpacts.push_back(std::move(impact));
    };

    // 结算一个标签：允许的分类把整条路径登记为桥接保留，IMPACT 再据此产生一行影响。
    // purposes 因此只筛选结论分支，通往结论的中间来源节点与边不会被提前删掉（§13.2）。
    const auto settleLabel = [&filter, &setRetainedEdges, &recordImpact, bImpact](
                                 const Label &label) {
        if (!filter.allows(label.m_state.m_strClassification)) {
            return;
        }
        for (const std::string &strRelationId : label.m_vPathRelationIds) {
            setRetainedEdges.insert(strRelationId);
        }
        if (bImpact) {
            recordImpact(label);
        }
    };

    Label rootLabel;
    rootLabel.m_strNodeId = strRootNodeId;
    rootLabel.m_strStateKey = stateKey(strRootNodeId, rootLabel.m_state, true);
    queueWork.push(std::move(rootLabel));

    std::string strTruncationReason;

    while (!queueWork.empty() && strTruncationReason.empty()) {
        Label label = queueWork.top();
        queueWork.pop();
        if (!setSettled.insert(label.m_strStateKey).second) {
            continue;  // 同状态已有相同或更浅路径：不重复展开（环只保留回边）
        }
        settleLabel(label);
        // §17.6：不通过非 KNOWN 端点继续传播；邻居的状态仍只由各自定义决定。
        if (stateOf(label.m_strNodeId) != kStateKnown) {
            continue;
        }
        if (!label.m_bContinues) {
            continue;  // 终止支路：目标已报告，不再越过它传播
        }
        const auto iterAdjacency = mapAdjacency.find(label.m_strNodeId);
        if (iterAdjacency == mapAdjacency.end()) {
            continue;
        }
        for (const DirectedEdge &edge : iterAdjacency->second) {
            const bool bNewTarget = !setResultNodes.contains(edge.m_strTargetNodeId);
            // 目标没有定义（且不是根）时无法给出固定引用：该关系属于快照 gaps（§17.6），
            // 这里不投影一个没有 ref 的占位节点。
            if (bNewTarget && !mapDefinitions.contains(edge.m_strTargetNodeId)) {
                continue;
            }
            // 深度上限按“节点深度”计：根为 0；边界节点保留，其出边不再展开。
            if (label.m_nDepth >= request.m_nMaxDepth) {
                strTruncationReason = kReasonDepth;
                break;
            }
            // 已返回的边仍要把新传播状态继续带下去：同一终点可能有多个状态行。
            const bool bNewEdge = !setResultEdges.contains(edge.m_pEdge->m_strRelationId);
            // 计数只针对将返回的子图：放不下新记录时不再加入，避免悬空引用。
            if (bNewTarget && result.m_vNodes.size() >= request.m_nMaxNodes) {
                strTruncationReason = kReasonNodes;
                break;
            }
            if (bNewEdge && result.m_vEdges.size() >= request.m_nMaxEdges) {
                strTruncationReason = kReasonEdges;
                break;
            }
            if (bNewTarget) {
                QueryNode targetNode;
                targetNode.m_strNodeId = edge.m_strTargetNodeId;
                targetNode.m_jsRef = mapDefinitions.at(edge.m_strTargetNodeId)->m_jsRef;
                targetNode.m_strState = stateOf(edge.m_strTargetNodeId);
                result.m_vNodes.push_back(std::move(targetNode));
                setResultNodes.insert(edge.m_strTargetNodeId);
            }
            if (bNewEdge) {
                setResultEdges.insert(edge.m_pEdge->m_strRelationId);
                result.m_vEdges.push_back(toQueryEdge(*edge.m_pEdge));
            }
            if (filter.allows(edge.m_pRelation->m_strClassification)) {
                setRetainedEdges.insert(edge.m_pEdge->m_strRelationId);
            }

            Label child;
            child.m_strNodeId = edge.m_strTargetNodeId;
            child.m_nDepth = label.m_nDepth + 1;
            child.m_bContinues = !bImpact || edge.m_pRelation->m_bImpactContinues;
            child.m_state = applyTransition(label.m_state, *edge.m_pRelation, *edge.m_pEdge);
            child.m_vPathRelationIds = label.m_vPathRelationIds;
            child.m_vPathRelationIds.push_back(edge.m_pEdge->m_strRelationId);
            child.m_setEvidenceIds = label.m_setEvidenceIds;
            child.m_setEvidenceIds.insert(edge.m_pEdge->m_vEvidenceIds.begin(),
                                          edge.m_pEdge->m_vEvidenceIds.end());
            child.m_strStateKey = stateKey(child.m_strNodeId, child.m_state, child.m_bContinues);
            queueWork.push(std::move(child));
        }
    }

    // 触顶后不再扩展，但把队列里已到达的状态按同一次序结算：impacts 覆盖全部“已达”
    // 状态，且每条路径仍是最短/字典序最小的一条（其边与端点都已在返回子图内）。
    while (!queueWork.empty()) {
        Label label = queueWork.top();
        queueWork.pop();
        if (setSettled.insert(label.m_strStateKey).second) {
            settleLabel(label);
        }
    }

    // 按保留集裁剪：只留下允许分支的边与通往允许状态的最短路径桥接边，节点随之收敛。
    std::vector<QueryEdge> vRetainedEdges;
    std::set<std::string> setRetainedNodes{strRootNodeId};
    for (const QueryEdge &edge : result.m_vEdges) {
        if (!setRetainedEdges.contains(edge.m_strRelationId)) {
            continue;
        }
        vRetainedEdges.push_back(edge);
        setRetainedNodes.insert(edge.m_strFromNodeId);
        setRetainedNodes.insert(edge.m_strToNodeId);
    }
    std::vector<QueryNode> vRetainedNodes;
    for (const QueryNode &node : result.m_vNodes) {
        if (setRetainedNodes.contains(node.m_strNodeId)) {
            vRetainedNodes.push_back(node);
        }
    }
    result.m_vNodes = std::move(vRetainedNodes);
    result.m_vEdges = std::move(vRetainedEdges);

    std::sort(result.m_vNodes.begin(), result.m_vNodes.end(),
              [](const QueryNode &left, const QueryNode &right) {
                  return left.m_strNodeId < right.m_strNodeId;
              });
    std::sort(result.m_vEdges.begin(), result.m_vEdges.end(),
              [](const QueryEdge &left, const QueryEdge &right) {
                  return left.m_strRelationId < right.m_strRelationId;
              });
    // 影响行按 (终点, classification, training_basis, runtime_basis, is_inherited, roles)
    // 排序：同一实体的多个状态并列，报告顺序与快照内部顺序无关。
    std::sort(result.m_vImpacts.begin(), result.m_vImpacts.end(),
              [](const QueryImpact &left, const QueryImpact &right) {
                  if (left.m_strNodeId != right.m_strNodeId) {
                      return left.m_strNodeId < right.m_strNodeId;
                  }
                  if (left.m_state.m_strClassification != right.m_state.m_strClassification) {
                      return left.m_state.m_strClassification < right.m_state.m_strClassification;
                  }
                  if (left.m_state.m_strTrainingBasis != right.m_state.m_strTrainingBasis) {
                      return left.m_state.m_strTrainingBasis < right.m_state.m_strTrainingBasis;
                  }
                  if (left.m_state.m_strRuntimeBasis != right.m_state.m_strRuntimeBasis) {
                      return left.m_state.m_strRuntimeBasis < right.m_state.m_strRuntimeBasis;
                  }
                  if (left.m_state.m_bInherited != right.m_state.m_bInherited) {
                      return !left.m_state.m_bInherited;
                  }
                  if (left.m_state.m_vInputRoles != right.m_state.m_vInputRoles) {
                      return left.m_state.m_vInputRoles < right.m_state.m_vInputRoles;
                  }
                  return left.m_vPathRelationIds < right.m_vPathRelationIds;
              });

    // gaps 只保留指向返回子图的条目；没有 node_id/relation_id 锚点的全局缺口保留，
    // 它们描述整份报告的覆盖范围，而不是某条被裁掉的记录。
    for (const Json &jsGap : snapshot.m_vGaps) {
        if (!jsGap.is_object()) {
            continue;
        }
        bool bAnchored = false;
        bool bMatched = false;
        const Json jsNodeAnchor = gapAnchor(jsGap, "node_id", bAnchored);
        if (!jsNodeAnchor.is_null()) {
            bMatched = setRetainedNodes.contains(jsNodeAnchor.get<std::string>());
        }
        const Json jsRelationAnchor = gapAnchor(jsGap, "relation_id", bAnchored);
        if (!jsRelationAnchor.is_null()) {
            bMatched = bMatched || setRetainedEdges.contains(jsRelationAnchor.get<std::string>());
        }
        if (bAnchored && !bMatched) {
            continue;
        }
        result.m_vGaps.push_back(jsGap);
    }

    // 影响行引用本报告已枚举的缺口代码（§13.3 的报告/CSV 口径）。
    std::vector<std::string> vGapCodes;
    std::set<std::string> setGapCodes;
    for (const Json &jsGap : result.m_vGaps) {
        const auto iterCode = jsGap.find("code");
        if (iterCode == jsGap.end() || !iterCode->is_string()) {
            continue;
        }
        const std::string strCode = iterCode->get<std::string>();
        if (strCode.empty() || !setGapCodes.insert(strCode).second) {
            continue;
        }
        vGapCodes.push_back(strCode);
    }
    for (QueryImpact &impact : result.m_vImpacts) {
        impact.m_vGapCodes = vGapCodes;
    }

    // coverage 由引擎在固定水位填写，核心只按原值回声并固定 scope；
    // 不把缺口代码拼进 reasons（两者是独立口径，参考向量里并不相等）。
    result.m_coverage = snapshot.m_coverage;
    result.m_coverage.m_strScope = "REGISTERED_EVIDENCE";

    result.m_counts.m_nNodes = result.m_vNodes.size();
    result.m_counts.m_nEdges = result.m_vEdges.size();
    result.m_counts.m_nGaps = result.m_vGaps.size();
    result.m_counts.m_nImpacts = result.m_vImpacts.size();

    result.m_bTruncated = !strTruncationReason.empty();
    if (result.m_bTruncated) {
        result.m_vTruncationReasons.push_back(strTruncationReason);
    }
    return true;
}

}  // namespace sp::engine::lineage
