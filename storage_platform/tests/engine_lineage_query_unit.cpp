/**
 * @file engine_lineage_query_unit.cpp
 * @brief 血缘固定水位查询核心（trace/impact + §13.2 传播状态）的确定性单测。
 *
 * 约束：
 *   - 快照全部在内存中构造，不读文件、时钟或网络；节点身份用 lineage::nodeId 计算。
 *   - 用例按“方向写反 / 分支等级写错 / 路径或计数写错就必须失败”的方式设计断言。
 */

#include <algorithm>
#include <cstddef>
#include <iostream>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "engine/lineage.h"
#include "engine/lineage_query.h"

namespace {

namespace lq = sp::engine::lineage;
using sp::Json;

int g_nChecks = 0;
int g_nFailures = 0;

void check(bool bCondition, const std::string &strWhat) {
    ++g_nChecks;
    if (!bCondition) {
        ++g_nFailures;
        std::cerr << "FAIL: " << strWhat << "\n";
    }
}

constexpr char kProject[] = "11111111111111111111111111111111";

std::string repeatChar(char cChar, size_t nCount) { return std::string(nCount, cChar); }

std::string hex32(char cChar) { return repeatChar(cChar, 32); }

std::string sha64(char cChar) { return repeatChar(cChar, 64); }

Json namedRef(const std::string &strKind, const std::string &strId) {
    return Json{{"kind", strKind}, {"id", strId}};
}

Json packageRef(char cFill, uint64_t u64Version) {
    return Json{{"kind", "package"}, {"id", hex32(cFill)}, {"version", u64Version}};
}

Json derivedEpisodeRef(char cFill, uint64_t u64Version) {
    return Json{{"kind", "derived_episode"},
                {"id", hex32(cFill)},
                {"version", u64Version},
                {"episode_index", 0}};
}

Json annotationRef(char cFill) {
    return Json{{"kind", "annotation"},
                {"id", hex32(cFill)},
                {"version", 1},
                {"episode_index", 0},
                {"digest", sha64(cFill)}};
}

Json checkpointRef(const std::string &strRunId, uint64_t u64Step, char cFill) {
    return Json{{"kind", "checkpoint"},
                {"run_id", strRunId},
                {"attempt_id", "attempt-001"},
                {"step", u64Step},
                {"digest", sha64(cFill)}};
}

/** @brief 只用确定性输入拼装快照的构造器。 */
class GraphBuilder {
public:
    std::string add(const Json &jsRef, const std::string &strState = "KNOWN") {
        lq::StoredNode node;
        node.m_strNodeId = lq::nodeId(kProject, jsRef);
        node.m_jsRef = jsRef;
        node.m_strState = strState;
        m_snapshot.m_vNodes.push_back(std::move(node));
        return m_snapshot.m_vNodes.back().m_strNodeId;
    }

    void link(const std::string &strRelationId, const std::string &strType,
              const std::string &strFrom, const std::string &strTo,
              const std::string &strScope = "RECORD",
              const std::vector<std::string> &vInputRoles = {},
              const std::vector<std::string> &vEvidenceIds = {"evidence-default"}) {
        lq::StoredEdge edge;
        edge.m_strRelationId = strRelationId;
        edge.m_strType = strType;
        edge.m_strFromNodeId = strFrom;
        edge.m_strToNodeId = strTo;
        edge.m_strScope = strScope;
        edge.m_strFactSha256 = sha64('f');
        edge.m_vInputRoles = vInputRoles;
        edge.m_vEvidenceIds = vEvidenceIds;
        m_snapshot.m_vEdges.push_back(std::move(edge));
    }

    void addGap(const Json &jsGap) { m_snapshot.m_vGaps.push_back(jsGap); }

    lq::QueryCoverage &mutableCoverage() { return m_snapshot.m_coverage; }

    // 反转节点与边的插入顺序：用来断言遍历结果与快照内部顺序无关。
    void reverseInsertionOrder() {
        std::reverse(m_snapshot.m_vNodes.begin(), m_snapshot.m_vNodes.end());
        std::reverse(m_snapshot.m_vEdges.begin(), m_snapshot.m_vEdges.end());
    }

    const lq::GraphSnapshot &snapshot() const { return m_snapshot; }

private:
    lq::GraphSnapshot m_snapshot;
};

constexpr lq::QueryDirection kTrace = lq::QueryDirection::kTrace;
constexpr lq::QueryDirection kImpact = lq::QueryDirection::kImpact;

lq::QueryResult runQuery(const GraphBuilder &builder, const Json &jsRoot,
                         lq::QueryDirection direction,
                         const std::vector<std::string> &vPurposes = {}, size_t nMaxDepth = 16U,
                         size_t nMaxNodes = 1000U, size_t nMaxEdges = 5000U,
                         const std::string &strWhat = "") {
    lq::QueryRequest request;
    request.m_strProjectId = kProject;
    request.m_jsRoot = jsRoot;
    request.m_direction = direction;
    request.m_vPurposes = vPurposes;
    request.m_nMaxDepth = nMaxDepth;
    request.m_nMaxNodes = nMaxNodes;
    request.m_nMaxEdges = nMaxEdges;
    lq::QueryResult result;
    const bool bOk = lq::runLineageQuery(builder.snapshot(), request, result);
    check(bOk, strWhat + "：查询返回成功");
    check(bOk == result.m_strError.empty(), strWhat + "：仅失败时给出 m_strError");
    return result;
}

void checkCounts(const lq::QueryResult &result, size_t nNodes, size_t nEdges,
                 const std::string &strWhat) {
    check(result.m_vNodes.size() == nNodes,
          strWhat + "：节点数应为 " + std::to_string(nNodes) + "，实际 " +
              std::to_string(result.m_vNodes.size()));
    check(result.m_vEdges.size() == nEdges,
          strWhat + "：边数应为 " + std::to_string(nEdges) + "，实际 " +
              std::to_string(result.m_vEdges.size()));
    check(result.m_counts.m_nNodes == result.m_vNodes.size(), strWhat + "：counts.nodes 与返回一致");
    check(result.m_counts.m_nEdges == result.m_vEdges.size(), strWhat + "：counts.edges 与返回一致");
    check(result.m_counts.m_nGaps == result.m_vGaps.size(), strWhat + "：counts.gaps 与返回一致");
    check(result.m_counts.m_nImpacts == result.m_vImpacts.size(),
          strWhat + "：counts.impacts 与返回一致");
}

void checkTruncation(const lq::QueryResult &result, bool bExpected, const std::string &strReason,
                     const std::string &strWhat) {
    check(result.m_bTruncated == bExpected, strWhat + "：truncated 标志");
    if (bExpected) {
        check(result.m_vTruncationReasons.size() == 1U, strWhat + "：恰有一条截断原因");
        check(!result.m_vTruncationReasons.empty() &&
                  result.m_vTruncationReasons.front() == strReason,
              strWhat + "：截断原因是 " + strReason);
    } else {
        check(result.m_vTruncationReasons.empty(), strWhat + "：无截断原因");
    }
}

bool hasNode(const lq::QueryResult &result, const std::string &strNodeId) {
    for (const lq::QueryNode &node : result.m_vNodes) {
        if (node.m_strNodeId == strNodeId) {
            return true;
        }
    }
    return false;
}

const lq::QueryNode *findNode(const lq::QueryResult &result, const std::string &strNodeId) {
    for (const lq::QueryNode &node : result.m_vNodes) {
        if (node.m_strNodeId == strNodeId) {
            return &node;
        }
    }
    return nullptr;
}

bool hasEdge(const lq::QueryResult &result, const std::string &strRelationId) {
    for (const lq::QueryEdge &edge : result.m_vEdges) {
        if (edge.m_strRelationId == strRelationId) {
            return true;
        }
    }
    return false;
}

std::string nodeState(const lq::QueryResult &result, const std::string &strNodeId) {
    const lq::QueryNode *pNode = findNode(result, strNodeId);
    return pNode == nullptr ? std::string("<missing>") : pNode->m_strState;
}

size_t countEdgesOfType(const lq::QueryResult &result, const std::string &strType) {
    size_t nCount = 0;
    for (const lq::QueryEdge &edge : result.m_vEdges) {
        if (edge.m_strType == strType) {
            ++nCount;
        }
    }
    return nCount;
}

size_t countImpactsOf(const lq::QueryResult &result, const std::string &strNodeId) {
    size_t nCount = 0;
    for (const lq::QueryImpact &impact : result.m_vImpacts) {
        if (impact.m_strNodeId == strNodeId) {
            ++nCount;
        }
    }
    return nCount;
}

size_t countImpactsWithBasis(const lq::QueryResult &result, const std::string &strBasis) {
    size_t nCount = 0;
    for (const lq::QueryImpact &impact : result.m_vImpacts) {
        if (impact.m_state.m_strTrainingBasis == strBasis) {
            ++nCount;
        }
    }
    return nCount;
}

size_t countImpactsWithClass(const lq::QueryResult &result, const std::string &strClass) {
    size_t nCount = 0;
    for (const lq::QueryImpact &impact : result.m_vImpacts) {
        if (impact.m_state.m_strClassification == strClass) {
            ++nCount;
        }
    }
    return nCount;
}

const lq::QueryImpact *findImpact(const lq::QueryResult &result, const std::string &strNodeId,
                                  const std::string &strClassification,
                                  const std::string &strTrainingBasis) {
    for (const lq::QueryImpact &impact : result.m_vImpacts) {
        if (impact.m_strNodeId == strNodeId &&
            impact.m_state.m_strClassification == strClassification &&
            impact.m_state.m_strTrainingBasis == strTrainingBasis) {
            return &impact;
        }
    }
    return nullptr;
}

const lq::QueryImpact *requireImpact(const lq::QueryResult &result, const std::string &strNodeId,
                                     const std::string &strClassification,
                                     const std::string &strTrainingBasis,
                                     const std::string &strWhat) {
    const lq::QueryImpact *pImpact =
        findImpact(result, strNodeId, strClassification, strTrainingBasis);
    check(pImpact != nullptr,
          strWhat + "：存在影响行 " + strClassification + "/" + strTrainingBasis);
    return pImpact;
}

bool pathIs(const lq::QueryImpact &impact, const std::vector<std::string> &vExpected) {
    return impact.m_vPathRelationIds == vExpected;
}

bool rolesAre(const lq::QueryImpact &impact, const std::vector<std::string> &vExpected) {
    return impact.m_state.m_vInputRoles == vExpected;
}

std::vector<std::string> gapCodes(const lq::QueryResult &result) {
    std::vector<std::string> vCodes;
    for (const Json &jsGap : result.m_vGaps) {
        vCodes.push_back(jsGap.value("code", std::string()));
    }
    return vCodes;
}

// 结果的完整可比较投影：任何顺序、状态、影响行、截断或缺口变化都会让字节不同。
std::string serializeResult(const lq::QueryResult &result) {
    std::string strOut;
    for (const lq::QueryNode &node : result.m_vNodes) {
        strOut += "N " + node.m_strNodeId + " " + node.m_strState + " " +
                  sp::dumpJson(node.m_jsRef) + "\n";
    }
    for (const lq::QueryEdge &edge : result.m_vEdges) {
        strOut += "E " + edge.m_strRelationId + " " + edge.m_strType + "\n";
    }
    for (const lq::QueryImpact &impact : result.m_vImpacts) {
        strOut += "I " + impact.m_strNodeId + " " + impact.m_state.m_strClassification + " " +
                  impact.m_state.m_strTrainingBasis + " " + impact.m_state.m_strRuntimeBasis +
                  (impact.m_state.m_bInherited ? " i" : " -");
        for (const std::string &strRole : impact.m_state.m_vInputRoles) {
            strOut += " " + strRole;
        }
        for (const std::string &strRelationId : impact.m_vPathRelationIds) {
            strOut += " >" + strRelationId;
        }
        strOut += "\n";
    }
    for (const Json &jsGap : result.m_vGaps) {
        strOut += "G " + sp::dumpJson(jsGap) + "\n";
    }
    for (const std::string &strReason : result.m_vTruncationReasons) {
        strOut += "T " + strReason + "\n";
    }
    return strOut;
}

void checkNodesSorted(const lq::QueryResult &result, const std::string &strWhat) {
    bool bSorted = true;
    for (size_t nIndex = 1; nIndex < result.m_vNodes.size(); ++nIndex) {
        if (!(result.m_vNodes[nIndex - 1].m_strNodeId < result.m_vNodes[nIndex].m_strNodeId)) {
            bSorted = false;
        }
    }
    check(bSorted, strWhat + "：节点按 node_id 严格升序且不重复");
}

void checkEdgesSorted(const lq::QueryResult &result, const std::string &strWhat) {
    bool bSorted = true;
    for (size_t nIndex = 1; nIndex < result.m_vEdges.size(); ++nIndex) {
        if (!(result.m_vEdges[nIndex - 1].m_strRelationId <
              result.m_vEdges[nIndex].m_strRelationId)) {
            bSorted = false;
        }
    }
    check(bSorted, strWhat + "：边按 relation_id 严格升序且不重复");
}

void checkTraceHasNoImpacts(const lq::QueryResult &result, const std::string &strWhat) {
    check(result.m_vImpacts.empty(), strWhat + "：TRACE 的 impacts 为空");
    check(result.m_counts.m_nImpacts == 0U, strWhat + "：TRACE 的 counts.impacts 为 0");
}

// ---------------------------------------------------------------------------
// 方向：stored_as / converted_to 链
// ---------------------------------------------------------------------------

void testStoredAsChain() {
    GraphBuilder builder;
    const Json jsEpisode = namedRef("episode", "robot-1/batch-1/attempt-000001");
    const Json jsRaw = packageRef('a', 1U);
    const Json jsDerived = packageRef('b', 2U);
    const std::string strEpisode = builder.add(jsEpisode);
    const std::string strRaw = builder.add(jsRaw);
    const std::string strDerived = builder.add(jsDerived);
    builder.link("rel-stored", "stored_as", strEpisode, strRaw);
    builder.link("rel-converted", "converted_to", strRaw, strDerived);

    // trace 是反向来源查询：结果包 → 原始包 → episode。
    const lq::QueryResult traceResult =
        runQuery(builder, jsDerived, kTrace, {}, 16U, 1000U, 5000U, "trace 链");
    checkCounts(traceResult, 3U, 2U, "trace 链");
    check(hasNode(traceResult, strEpisode) && hasNode(traceResult, strRaw) &&
              hasNode(traceResult, strDerived),
          "trace 链：三个节点齐备");
    check(hasEdge(traceResult, "rel-stored") && hasEdge(traceResult, "rel-converted"),
          "trace 链：两条支持边齐备");
    check(nodeState(traceResult, strDerived) == "KNOWN", "trace 链：根状态 KNOWN");
    checkTruncation(traceResult, false, std::string(), "trace 链");
    checkTraceHasNoImpacts(traceResult, "trace 链");
    checkNodesSorted(traceResult, "trace 链");
    checkEdgesSorted(traceResult, "trace 链");

    // 方向判别：episode 是 stored_as 的 from，trace IN 只能从 to 走到 from。
    const lq::QueryResult traceFromEpisode =
        runQuery(builder, jsEpisode, kTrace, {}, 16U, 1000U, 5000U, "trace 反向判别");
    checkCounts(traceFromEpisode, 1U, 0U, "trace 反向判别");

    const lq::QueryResult impactResult =
        runQuery(builder, jsEpisode, kImpact, {}, 16U, 1000U, 5000U, "impact 链");
    checkCounts(impactResult, 3U, 2U, "impact 链");
    check(hasNode(impactResult, strDerived), "impact 链：到达转换结果包");
    // SOURCE 结构边保持父状态：两端都还是 SOURCE/UNKNOWN，且路径逐段增长。
    const lq::QueryImpact *pRaw =
        requireImpact(impactResult, strRaw, "SOURCE", "UNKNOWN", "impact 链");
    if (pRaw != nullptr) {
        check(pathIs(*pRaw, {"rel-stored"}), "impact 链：原始包路径长度 1");
        check(pRaw->m_state.m_strRuntimeBasis == "NOT_APPLICABLE", "impact 链：运行依据不变");
        check(!pRaw->m_state.m_bInherited, "impact 链：结构边不置继承标记");
    }
    const lq::QueryImpact *pDerived =
        requireImpact(impactResult, strDerived, "SOURCE", "UNKNOWN", "impact 链");
    if (pDerived != nullptr) {
        check(pathIs(*pDerived, {"rel-stored", "rel-converted"}), "impact 链：结果包路径长度 2");
    }

    // 方向判别：derived 是 converted_to 的 to，impact OUT 不能反向。
    const lq::QueryResult impactFromDerived =
        runQuery(builder, jsDerived, kImpact, {}, 16U, 1000U, 5000U, "impact 反向判别");
    checkCounts(impactFromDerived, 1U, 0U, "impact 反向判别");
    check(impactFromDerived.m_vImpacts.empty(), "impact 反向判别：无影响行");
}

// ---------------------------------------------------------------------------
// 方向：derived_from / materialized_in（trace OUT、impact IN）
// ---------------------------------------------------------------------------

void testDerivedFromDirections() {
    GraphBuilder builder;
    const Json jsDerived = derivedEpisodeRef('c', 3U);
    const Json jsEpisode = namedRef("episode", "robot-2/attempt-000009");
    const Json jsPackage = packageRef('d', 4U);
    const std::string strDerived = builder.add(jsDerived);
    const std::string strEpisode = builder.add(jsEpisode);
    const std::string strPackage = builder.add(jsPackage);
    builder.link("rel-derived", "derived_from", strDerived, strEpisode);
    builder.link("rel-materialized", "materialized_in", strDerived, strPackage);

    const lq::QueryResult traceResult =
        runQuery(builder, jsDerived, kTrace, {}, 16U, 1000U, 5000U, "derived trace");
    checkCounts(traceResult, 3U, 2U, "derived trace");
    check(hasNode(traceResult, strEpisode) && hasNode(traceResult, strPackage),
          "derived trace：同时到达原始 episode 与固定派生文件");
    checkTraceHasNoImpacts(traceResult, "derived trace");

    const lq::QueryResult impactEpisode =
        runQuery(builder, jsEpisode, kImpact, {}, 16U, 1000U, 5000U, "impact 从原始 episode");
    checkCounts(impactEpisode, 2U, 1U, "impact 从原始 episode");
    check(requireImpact(impactEpisode, strDerived, "SOURCE", "UNKNOWN",
                        "impact 从原始 episode") != nullptr,
          "impact 从原始 episode：派生 episode 为 SOURCE/UNKNOWN");

    const lq::QueryResult impactPackage =
        runQuery(builder, jsPackage, kImpact, {}, 16U, 1000U, 5000U, "impact 从派生包");
    checkCounts(impactPackage, 2U, 1U, "impact 从派生包");
    check(requireImpact(impactPackage, strDerived, "SOURCE", "UNKNOWN", "impact 从派生包") !=
              nullptr,
          "impact 从派生包：派生 episode 为 SOURCE/UNKNOWN");

    // derived_episode 的 impact 方向没有可走的边（两条关系都是 impact IN）。
    const lq::QueryResult impactDerived =
        runQuery(builder, jsDerived, kImpact, {}, 16U, 1000U, 5000U, "impact 从派生 episode");
    checkCounts(impactDerived, 1U, 0U, "impact 从派生 episode");
    check(impactDerived.m_vImpacts.empty(), "impact 从派生 episode：无影响行");
}

// ---------------------------------------------------------------------------
// purposes 过滤
// ---------------------------------------------------------------------------

void testPurposeFilter() {
    GraphBuilder builder;
    const Json jsDerived = derivedEpisodeRef('e', 5U);
    const Json jsCheckpoint = checkpointRef("run-1", 1000U, 'a');
    const Json jsAnnotation = annotationRef('b');
    const Json jsEvaluation = namedRef("evaluation", "evaluation-1");
    const std::string strDerived = builder.add(jsDerived);
    const std::string strCheckpoint = builder.add(jsCheckpoint);
    const std::string strAnnotation = builder.add(jsAnnotation);
    const std::string strEvaluation = builder.add(jsEvaluation);
    builder.link("rel-train", "consumed_for_train", strDerived, strCheckpoint, "CHECKPOINT",
                 {"OBSERVATION", "ACTION_TARGET"}, {"evidence-train"});
    builder.link("rel-annot", "annotated_as", strDerived, strAnnotation);
    builder.link("rel-val", "used_for_val", strDerived, strEvaluation, "RUN", {"OBSERVATION"},
                 {"evidence-val"});

    const lq::QueryResult trainOnly =
        runQuery(builder, jsDerived, kImpact, {"train"}, 16U, 1000U, 5000U, "purposes=train");
    checkCounts(trainOnly, 2U, 1U, "purposes=train");
    check(hasEdge(trainOnly, "rel-train") && !hasEdge(trainOnly, "rel-annot") &&
              !hasEdge(trainOnly, "rel-val"),
          "purposes=train：只保留 CONFIRMED_TRAIN_USE 分支");
    check(requireImpact(trainOnly, strCheckpoint, "CONFIRMED_TRAIN_USE", "CONFIRMED",
                        "purposes=train") != nullptr,
          "purposes=train：影响行是训练使用");

    const lq::QueryResult sourceOnly =
        runQuery(builder, jsDerived, kImpact, {"source"}, 16U, 1000U, 5000U, "purposes=source");
    checkCounts(sourceOnly, 2U, 1U, "purposes=source");
    check(hasEdge(sourceOnly, "rel-annot") && !hasEdge(sourceOnly, "rel-train"),
          "purposes=source：只保留 SOURCE 分支");
    check(requireImpact(sourceOnly, strAnnotation, "SOURCE", "UNKNOWN", "purposes=source") !=
              nullptr,
          "purposes=source：影响行是来源");

    const lq::QueryResult valOnly =
        runQuery(builder, jsDerived, kImpact, {"val"}, 16U, 1000U, 5000U, "purposes=val");
    checkCounts(valOnly, 2U, 1U, "purposes=val");
    check(requireImpact(valOnly, strEvaluation, "EVALUATION_ONLY", "EVALUATION_ONLY",
                        "purposes=val") != nullptr,
          "purposes=val：影响行是评估支路");

    // val 与 test 共享 EVALUATION_ONLY 分类。
    const lq::QueryResult testOnly =
        runQuery(builder, jsDerived, kImpact, {"test"}, 16U, 1000U, 5000U, "purposes=test");
    checkCounts(testOnly, 2U, 1U, "purposes=test");
    check(requireImpact(testOnly, strEvaluation, "EVALUATION_ONLY", "EVALUATION_ONLY",
                        "purposes=test") != nullptr,
          "purposes=test：同样保留 EVALUATION_ONLY 分支");

    const lq::QueryResult none = runQuery(builder, jsDerived, kImpact, {"deployment"}, 16U,
                                          1000U, 5000U, "purposes=deployment");
    checkCounts(none, 1U, 0U, "purposes=deployment");
    check(none.m_vImpacts.empty(), "purposes=deployment：无影响行");

    const lq::QueryResult all =
        runQuery(builder, jsDerived, kImpact, {}, 16U, 1000U, 5000U, "purposes 为空");
    checkCounts(all, 4U, 3U, "purposes 为空");
    check(all.m_vImpacts.size() == 3U, "purposes 为空：三条不同状态的影响行");
    check(!all.m_bTruncated, "purposes 为空：不受过滤影响也不截断");

    const lq::QueryResult mixed = runQuery(builder, jsDerived, kImpact, {"train", "source"}, 16U,
                                           1000U, 5000U, "purposes=train+source");
    checkCounts(mixed, 3U, 2U, "purposes=train+source");
    check(hasEdge(mixed, "rel-train") && hasEdge(mixed, "rel-annot") &&
              !hasEdge(mixed, "rel-val"),
          "purposes=train+source：并集生效");
    check(mixed.m_vImpacts.size() == 2U, "purposes=train+source：两条影响行");

    // 边字段必须原样投影：scope、input_roles、evidence_ids、fact_sha256。
    bool bTrainEdgeSeen = false;
    for (const lq::QueryEdge &edge : all.m_vEdges) {
        if (edge.m_strRelationId != "rel-train") {
            continue;
        }
        bTrainEdgeSeen = true;
        check(edge.m_strScope == "CHECKPOINT", "边投影：scope 原样保留");
        check(edge.m_vInputRoles.size() == 2U && edge.m_vInputRoles[0] == "OBSERVATION" &&
                  edge.m_vInputRoles[1] == "ACTION_TARGET",
              "边投影：input_roles 原样保留");
        check(edge.m_vEvidenceIds.size() == 1U && edge.m_vEvidenceIds[0] == "evidence-train",
              "边投影：evidence_ids 原样保留");
        check(edge.m_strFactSha256 == sha64('f'), "边投影：fact_sha256 原样保留");
        check(edge.m_strFromNodeId == strDerived && edge.m_strToNodeId == strCheckpoint,
              "边投影：端点保持存储方向而非遍历方向");
    }
    check(bTrainEdgeSeen, "边投影：训练边确实出现在完整报告里");

    // 影响行继承路径上的角色并集与证据并集。
    const lq::QueryImpact *pTrain =
        findImpact(all, strCheckpoint, "CONFIRMED_TRAIN_USE", "CONFIRMED");
    if (pTrain != nullptr) {
        check(rolesAre(*pTrain, {"ACTION_TARGET", "OBSERVATION"}), "影响行：input_roles 并集升序");
        check(pTrain->m_vEvidenceIds == std::vector<std::string>{"evidence-train"},
              "影响行：证据跟路径一致");
    }
}

// ---------------------------------------------------------------------------
// purposes 只筛选结论分支：通往结论的桥接边必须保留
// ---------------------------------------------------------------------------

void testPurposeKeepsBridgeEdges() {
    // IMPACT：从检查点出发，SOURCE 结构边只是桥接，运行观察才是被选中的结论分支。
    GraphBuilder builder;
    const Json jsCheckpointRoot = checkpointRef("run-bridge", 8000U, 'a');
    const std::string strCheckpoint = builder.add(jsCheckpointRoot);
    const std::string strRelease = builder.add(namedRef("release", "release-bridge"));
    const std::string strService = builder.add(namedRef("service", "service-bridge"));
    builder.link("rel-adapt", "adapted_to_release", strCheckpoint, strRelease);
    builder.link("rel-load", "loaded_by_service", strRelease, strService);

    const lq::QueryResult runtimeOnly =
        runQuery(builder, jsCheckpointRoot, kImpact, {"runtime"}, 16U, 1000U, 5000U,
                 "桥接边保留");
    checkCounts(runtimeOnly, 3U, 2U, "桥接边保留");
    check(hasEdge(runtimeOnly, "rel-adapt"), "桥接边保留：SOURCE 桥接边仍出现在报告里");
    check(hasEdge(runtimeOnly, "rel-load"), "桥接边保留：允许分支的边出现");
    check(findImpact(runtimeOnly, strRelease, "SOURCE", "UNKNOWN") == nullptr,
          "桥接边保留：结论行被 purposes 过滤");
    check(runtimeOnly.m_vImpacts.size() == 1U, "桥接边保留：只留运行观察结论");
    const lq::QueryImpact *pService =
        requireImpact(runtimeOnly, strService, "CONFIRMED_LOAD", "UNKNOWN", "桥接边保留");
    if (pService != nullptr) {
        check(pathIs(*pService, {"rel-adapt", "rel-load"}),
              "桥接边保留：结论路径包含桥接边与端点");
    }

    // 对照：purposes=source 时只留来源分支，运行观察被过滤掉。
    const lq::QueryResult sourceOnly =
        runQuery(builder, jsCheckpointRoot, kImpact, {"source"}, 16U, 1000U, 5000U,
                 "桥接边保留：source");
    checkCounts(sourceOnly, 2U, 1U, "桥接边保留：source");
    check(hasEdge(sourceOnly, "rel-adapt") && !hasEdge(sourceOnly, "rel-load"),
          "桥接边保留：source 只保留来源边");
    check(requireImpact(sourceOnly, strRelease, "SOURCE", "UNKNOWN", "桥接边保留：source") !=
              nullptr,
          "桥接边保留：source 结论行存在");

    // TRACE：反向来源查询里，桥接边同样必须保留，impacts 恒为空。
    GraphBuilder traceBuilder;
    const Json jsServiceRoot = namedRef("service", "service-trace-bridge");
    const std::string strTraceService = traceBuilder.add(jsServiceRoot);
    const std::string strTraceRelease =
        traceBuilder.add(namedRef("release", "release-trace-bridge"));
    const std::string strTraceCheckpoint =
        traceBuilder.add(checkpointRef("run-trace-bridge", 9000U, 'b'));
    traceBuilder.link("rel-load", "loaded_by_service", strTraceRelease, strTraceService);
    traceBuilder.link("rel-adapt", "adapted_to_release", strTraceCheckpoint, strTraceRelease);

    const lq::QueryResult traceResult =
        runQuery(traceBuilder, jsServiceRoot, kTrace, {"runtime"}, 16U, 1000U, 5000U,
                 "桥接边保留：trace");
    checkCounts(traceResult, 3U, 2U, "桥接边保留：trace");
    check(hasEdge(traceResult, "rel-adapt"), "桥接边保留：trace 的桥接边仍返回");
    checkTraceHasNoImpacts(traceResult, "桥接边保留：trace");
}

// ---------------------------------------------------------------------------
// §13.2 分类分支
// ---------------------------------------------------------------------------

void testPropagationClassificationBranches() {
    GraphBuilder builder;
    const Json jsDerived = derivedEpisodeRef('a', 6U);
    const std::string strDerived = builder.add(jsDerived);
    const std::string strSnapshot = builder.add(namedRef("snapshot", "snapshot-branch"));
    const std::string strCheckpoint = builder.add(checkpointRef("run-branch", 1000U, 'b'));
    const std::string strEvaluation = builder.add(namedRef("evaluation", "evaluation-branch"));
    const std::string strEvaluation2 = builder.add(namedRef("evaluation", "evaluation-branch-2"));
    const std::string strExcludedRun = builder.add(namedRef("run", "run-excluded-branch"));
    const std::string strDownstream = builder.add(checkpointRef("run-excluded-branch", 2000U, 'c'));
    const std::string strAnnotation = builder.add(annotationRef('d'));
    const std::string strRun = builder.add(namedRef("run", "run-branch"));
    builder.link("rel-snapshot", "snapshot_contains", strSnapshot, strDerived);
    builder.link("rel-train", "consumed_for_train", strDerived, strCheckpoint, "CHECKPOINT",
                 {"OBSERVATION"});
    builder.link("rel-val", "used_for_val", strDerived, strEvaluation, "RUN", {"OBSERVATION"});
    builder.link("rel-test", "used_for_test", strDerived, strEvaluation2, "RUN", {"OBSERVATION"});
    builder.link("rel-excluded", "excluded_from_run", strDerived, strExcludedRun, "RUN", {});
    builder.link("rel-downstream", "produced_checkpoint", strExcludedRun, strDownstream);
    builder.link("rel-annot", "annotated_as", strDerived, strAnnotation);
    builder.link("rel-run", "consumed_by_run", strDerived, strRun, "RUN", {"OBSERVATION"});

    const lq::QueryResult result =
        runQuery(builder, jsDerived, kImpact, {}, 16U, 1000U, 5000U, "分类分支");
    checkCounts(result, 8U, 7U, "分类分支");
    // 排除节点不展开：下游检查点既不在节点集里，也不产生影响行。
    check(!hasNode(result, strDownstream), "分类分支：EXCLUDED 之后的节点不出现");
    check(!hasEdge(result, "rel-downstream"), "分类分支：EXCLUDED 之后的边不出现");

    const lq::QueryImpact *pTrain =
        requireImpact(result, strCheckpoint, "CONFIRMED_TRAIN_USE", "CONFIRMED", "分类分支");
    if (pTrain != nullptr) {
        check(pTrain->m_state.m_strRuntimeBasis == "NOT_APPLICABLE", "训练分支：运行依据不适用");
        check(rolesAre(*pTrain, {"OBSERVATION"}), "训练分支：保留使用角色");
    }
    check(requireImpact(result, strSnapshot, "SNAPSHOT_ONLY", "UNKNOWN", "分类分支") != nullptr,
          "快照分支：SNAPSHOT_ONLY 不改变 training_basis");
    check(requireImpact(result, strEvaluation, "EVALUATION_ONLY", "EVALUATION_ONLY", "分类分支") !=
              nullptr,
          "val 分支：EVALUATION_ONLY");
    check(requireImpact(result, strEvaluation2, "EVALUATION_ONLY", "EVALUATION_ONLY",
                        "分类分支") != nullptr,
          "test 分支：EVALUATION_ONLY");
    check(requireImpact(result, strExcludedRun, "EXCLUDED", "EXCLUDED", "分类分支") != nullptr,
          "排除分支：EXCLUDED");
    check(requireImpact(result, strAnnotation, "SOURCE", "UNKNOWN", "分类分支") != nullptr,
          "来源分支：SOURCE 保持 UNKNOWN 依据");
    check(requireImpact(result, strRun, "RUN_USAGE_ONLY", "RUN_USAGE_ONLY", "分类分支") != nullptr,
          "运行级使用分支：RUN_USAGE_ONLY");
    // val/test 不进入训练：只有训练边产生 CONFIRMED 依据。
    check(countImpactsWithBasis(result, "CONFIRMED") == 1U, "分类分支：只有训练边产生 CONFIRMED");
    check(countImpactsWithClass(result, "EVALUATION_ONLY") == 2U, "分类分支：两条评估分支");

    // 运行观察与环境依赖：requires_runtime 的 impact 方向是入边（运行时 → 发布），
    // 因此从运行时反向进入 ENVIRONMENT 支路，再沿发布的前向边看加载与部署目标。
    GraphBuilder runtimeBuilder;
    const Json jsRuntimeRoot = namedRef("runtime", "runtime-1");
    const std::string strRuntime = runtimeBuilder.add(jsRuntimeRoot);
    const std::string strRelease = runtimeBuilder.add(namedRef("release", "release-runtime"));
    const std::string strService = runtimeBuilder.add(namedRef("service", "service-runtime"));
    const std::string strDeployment = runtimeBuilder.add(namedRef("deployment", "deployment-1"));
    runtimeBuilder.link("rel-requires", "requires_runtime", strRelease, strRuntime);
    runtimeBuilder.link("rel-load", "loaded_by_service", strRelease, strService);
    runtimeBuilder.link("rel-target", "targeted_by_deployment", strRelease, strDeployment);

    const lq::QueryResult runtimeResult =
        runQuery(runtimeBuilder, jsRuntimeRoot, kImpact, {}, 16U, 1000U, 5000U, "运行观察分支");
    checkCounts(runtimeResult, 4U, 3U, "运行观察分支");
    const lq::QueryImpact *pEnvironment = requireImpact(runtimeResult, strRelease, "ENVIRONMENT",
                                                        "NOT_APPLICABLE", "运行观察分支");
    if (pEnvironment != nullptr) {
        check(pEnvironment->m_state.m_strRuntimeBasis == "NOT_APPLICABLE",
              "环境支路：运行依据不适用");
    }
    const lq::QueryImpact *pLoad = requireImpact(runtimeResult, strService, "CONFIRMED_LOAD",
                                                 "NOT_APPLICABLE", "运行观察分支");
    if (pLoad != nullptr) {
        check(pLoad->m_state.m_strRuntimeBasis == "LOAD_REPORTED", "加载支路：LOAD_REPORTED");
    }
    const lq::QueryImpact *pTarget = requireImpact(runtimeResult, strDeployment, "PLANNED_TARGET",
                                                   "NOT_APPLICABLE", "运行观察分支");
    if (pTarget != nullptr) {
        check(pTarget->m_state.m_strRuntimeBasis == "TARGET_ONLY", "部署目标：TARGET_ONLY");
    }
}

// ---------------------------------------------------------------------------
// 装载/使用不升级训练依据；声明不被 SOURCE 结构边提升
// ---------------------------------------------------------------------------

void testLoadAndUseDoNotUpgradeTrainingBasis() {
    GraphBuilder builder;
    const Json jsDerived = derivedEpisodeRef('b', 7U);
    const std::string strDerived = builder.add(jsDerived);
    const std::string strCheckpoint = builder.add(checkpointRef("run-upgrade", 3000U, 'e'));
    const std::string strRelease = builder.add(namedRef("release", "release-upgrade"));
    const std::string strService = builder.add(namedRef("service", "service-upgrade"));
    const std::string strEpisode = builder.add(namedRef("episode", "robot-4/attempt-000003"));
    builder.link("rel-train", "consumed_for_train", strDerived, strCheckpoint, "CHECKPOINT",
                 {"OBSERVATION", "ACTION_TARGET"});
    builder.link("rel-adapt", "adapted_to_release", strCheckpoint, strRelease);
    builder.link("rel-load", "loaded_by_service", strRelease, strService);
    builder.link("rel-use", "used_by_episode", strService, strEpisode);

    const lq::QueryResult result =
        runQuery(builder, jsDerived, kImpact, {}, 16U, 1000U, 5000U, "装载与使用");
    checkCounts(result, 5U, 4U, "装载与使用");
    check(countImpactsWithBasis(result, "CONFIRMED") == 4U, "装载与使用：四行都保留 CONFIRMED");
    check(countImpactsWithBasis(result, "UNKNOWN") == 0U,
          "装载与使用：没有丢失训练依据的行");

    const lq::QueryImpact *pCheckpoint =
        requireImpact(result, strCheckpoint, "CONFIRMED_TRAIN_USE", "CONFIRMED", "装载与使用");
    if (pCheckpoint != nullptr) {
        check(pathIs(*pCheckpoint, {"rel-train"}), "装载与使用：检查点路径长度 1");
    }
    // SOURCE 结构边不覆盖已有分类：release 仍是训练使用，而不是 SOURCE。
    const lq::QueryImpact *pRelease =
        requireImpact(result, strRelease, "CONFIRMED_TRAIN_USE", "CONFIRMED", "装载与使用");
    if (pRelease != nullptr) {
        check(pathIs(*pRelease, {"rel-train", "rel-adapt"}), "装载与使用：发布路径长度 2");
        check(pRelease->m_state.m_strRuntimeBasis == "NOT_APPLICABLE",
              "装载与使用：发布尚无运行观测");
    }
    check(countImpactsWithClass(result, "SOURCE") == 0U,
          "装载与使用：结构边不产生 SOURCE 影响行");
    const lq::QueryImpact *pService =
        requireImpact(result, strService, "CONFIRMED_LOAD", "CONFIRMED", "装载与使用");
    if (pService != nullptr) {
        check(pService->m_state.m_strRuntimeBasis == "LOAD_REPORTED", "装载与使用：LOAD_REPORTED");
        check(rolesAre(*pService, {"ACTION_TARGET", "OBSERVATION"}),
              "装载与使用：角色沿路径继承");
    }
    const lq::QueryImpact *pEpisode =
        requireImpact(result, strEpisode, "CONFIRMED_EPISODE_USE", "CONFIRMED", "装载与使用");
    if (pEpisode != nullptr) {
        check(pEpisode->m_state.m_strRuntimeBasis == "EPISODE_USE_REPORTED",
              "装载与使用：EPISODE_USE_REPORTED");
        check(pathIs(*pEpisode, {"rel-train", "rel-adapt", "rel-load", "rel-use"}),
              "装载与使用：会话路径长度 4");
    }

    // 声明分支：produced_checkpoint 是 SOURCE 结构边，不得把 DECLARED 提升为 CONFIRMED。
    GraphBuilder declaredBuilder;
    const Json jsSnapshotRoot = namedRef("snapshot", "snapshot-declared");
    const std::string strSnapshot = declaredBuilder.add(jsSnapshotRoot);
    const std::string strRun = declaredBuilder.add(namedRef("run", "run-declared"));
    const std::string strDeclaredCheckpoint =
        declaredBuilder.add(checkpointRef("run-declared", 4000U, 'f'));
    declaredBuilder.link("rel-declare", "declared_input_of_run", strSnapshot, strRun);
    declaredBuilder.link("rel-produce", "produced_checkpoint", strRun, strDeclaredCheckpoint);

    const lq::QueryResult declaredResult =
        runQuery(declaredBuilder, jsSnapshotRoot, kImpact, {}, 16U, 1000U, 5000U, "声明分支");
    checkCounts(declaredResult, 3U, 2U, "声明分支");
    check(requireImpact(declaredResult, strRun, "DECLARED_SOURCE", "DECLARED", "声明分支") !=
              nullptr,
          "声明分支：运行是 DECLARED_SOURCE/DECLARED");
    check(requireImpact(declaredResult, strDeclaredCheckpoint, "DECLARED_SOURCE", "DECLARED",
                        "声明分支") != nullptr,
          "声明分支：produced_checkpoint 不提升为 CONFIRMED");
    check(countImpactsWithBasis(declaredResult, "CONFIRMED") == 0U,
          "声明分支：没有任何 CONFIRMED 影响行");
}

// ---------------------------------------------------------------------------
// 同终点多状态、路径选择、继承标记、剪枝
// ---------------------------------------------------------------------------

void testMultiStateSameEntity() {
    GraphBuilder builder;
    const Json jsDerived = derivedEpisodeRef('c', 8U);
    const std::string strDerived = builder.add(jsDerived);
    const std::string strCheckpoint = builder.add(checkpointRef("run-multi", 5000U, 'a'));
    const std::string strSnapshot = builder.add(namedRef("snapshot", "snapshot-multi"));
    const std::string strRun = builder.add(namedRef("run", "run-multi"));
    const std::string strEvaluation = builder.add(namedRef("evaluation", "evaluation-multi"));
    builder.link("rel-train", "consumed_for_train", strDerived, strCheckpoint, "CHECKPOINT",
                 {"OBSERVATION"});
    builder.link("rel-snap", "snapshot_contains", strSnapshot, strDerived);
    builder.link("rel-declare", "declared_input_of_run", strSnapshot, strRun);
    builder.link("rel-produce", "produced_checkpoint", strRun, strCheckpoint);
    builder.link("rel-test", "used_for_test", strDerived, strEvaluation, "RUN", {"OBSERVATION"});
    builder.link("rel-val", "used_for_val", strDerived, strEvaluation, "RUN", {"OBSERVATION"});

    const lq::QueryResult result =
        runQuery(builder, jsDerived, kImpact, {}, 16U, 1000U, 5000U, "同终点多状态");
    checkCounts(result, 5U, 6U, "同终点多状态");
    check(countImpactsOf(result, strCheckpoint) == 2U, "同终点多状态：检查点两条影响行");

    const lq::QueryImpact *pConfirmed =
        requireImpact(result, strCheckpoint, "CONFIRMED_TRAIN_USE", "CONFIRMED", "同终点多状态");
    if (pConfirmed != nullptr) {
        check(pathIs(*pConfirmed, {"rel-train"}), "同终点多状态：确认路径最短");
    }
    const lq::QueryImpact *pDeclared =
        requireImpact(result, strCheckpoint, "DECLARED_SOURCE", "DECLARED", "同终点多状态");
    if (pDeclared != nullptr) {
        check(pathIs(*pDeclared, {"rel-snap", "rel-declare", "rel-produce"}),
              "同终点多状态：声明路径经快照与运行");
    }
    // 同一状态（EVALUATION_ONLY/EVALUATION_ONLY）只保留字典序最小的一条路径。
    check(countImpactsOf(result, strEvaluation) == 1U, "同终点多状态：评估只留一条影响行");
    const lq::QueryImpact *pEvaluation =
        findImpact(result, strEvaluation, "EVALUATION_ONLY", "EVALUATION_ONLY");
    if (pEvaluation != nullptr) {
        check(pathIs(*pEvaluation, {"rel-test"}),
              "同终点多状态：等长路径取 relation_id 字典序最小");
    }
}

void testShortestPathSelection() {
    // 直接路径 (1 条边) 与经中间节点 (2 条边) 到达同一状态：取最短。
    GraphBuilder builder;
    const Json jsRoot = packageRef('a', 10U);
    const std::string strRoot = builder.add(jsRoot);
    const std::string strTarget = builder.add(packageRef('b', 11U));
    const std::string strMiddle = builder.add(packageRef('c', 12U));
    builder.link("rel-direct", "converted_to", strRoot, strTarget);
    builder.link("rel-mid", "converted_to", strRoot, strMiddle);
    builder.link("rel-mx", "converted_to", strMiddle, strTarget);

    const lq::QueryResult directResult =
        runQuery(builder, jsRoot, kImpact, {}, 16U, 1000U, 5000U, "最短路径");
    checkCounts(directResult, 3U, 3U, "最短路径");
    const lq::QueryImpact *pTarget =
        requireImpact(directResult, strTarget, "SOURCE", "UNKNOWN", "最短路径");
    if (pTarget != nullptr) {
        check(pathIs(*pTarget, {"rel-direct"}), "最短路径：直接边胜出");
    }

    // 等长两条路径：比较完整 relation_id 序列的字典序，不按关系类型名。
    GraphBuilder tiedBuilder;
    const Json jsTiedRoot = packageRef('d', 13U);
    const std::string strTiedRoot = tiedBuilder.add(jsTiedRoot);
    const std::string strTiedTarget = tiedBuilder.add(packageRef('e', 14U));
    const std::string strMiddleA = tiedBuilder.add(packageRef('f', 15U));
    const std::string strMiddleB = tiedBuilder.add(packageRef('a', 16U));
    tiedBuilder.link("rel-a1", "converted_to", strTiedRoot, strMiddleA);
    tiedBuilder.link("rel-a2", "converted_to", strMiddleA, strTiedTarget);
    tiedBuilder.link("rel-b1", "converted_to", strTiedRoot, strMiddleB);
    tiedBuilder.link("rel-b2", "converted_to", strMiddleB, strTiedTarget);

    const lq::QueryResult tiedResult =
        runQuery(tiedBuilder, jsTiedRoot, kImpact, {}, 16U, 1000U, 5000U, "等长路径");
    checkCounts(tiedResult, 4U, 4U, "等长路径");
    const lq::QueryImpact *pTied =
        requireImpact(tiedResult, strTiedTarget, "SOURCE", "UNKNOWN", "等长路径");
    if (pTied != nullptr) {
        check(pathIs(*pTied, {"rel-a1", "rel-a2"}), "等长路径：取 relation_id 序列字典序最小");
        check(!pathIs(*pTied, {"rel-b1", "rel-b2"}), "等长路径：不取较大序列");
    }
}

void testInheritedFlag() {
    GraphBuilder builder;
    const Json jsRoot = checkpointRef("run-inherit", 6000U, 'b');
    const std::string strRoot = builder.add(jsRoot);
    const std::string strSourceRun = builder.add(namedRef("run", "run-inherited-source"));
    const std::string strResumedRun = builder.add(namedRef("run", "run-inherited-resume"));
    const std::string strRelease = builder.add(namedRef("release", "release-inherit"));
    const std::string strChildCheckpoint = builder.add(checkpointRef("run-derived", 7000U, 'c'));
    builder.link("rel-init", "initialized_from", strSourceRun, strRoot);
    builder.link("rel-resume", "resumed_from", strResumedRun, strRoot);
    builder.link("rel-adapt", "adapted_to_release", strRoot, strRelease);
    builder.link("rel-produce", "produced_checkpoint", strSourceRun, strChildCheckpoint);

    const lq::QueryResult result =
        runQuery(builder, jsRoot, kImpact, {}, 16U, 1000U, 5000U, "继承标记");
    checkCounts(result, 5U, 4U, "继承标记");
    const lq::QueryImpact *pInit =
        requireImpact(result, strSourceRun, "SOURCE", "UNKNOWN", "继承标记");
    if (pInit != nullptr) {
        check(pInit->m_state.m_bInherited, "继承标记：initialized_from 置 is_inherited");
        check(pathIs(*pInit, {"rel-init"}), "继承标记：初始来源路径");
    }
    const lq::QueryImpact *pResume =
        requireImpact(result, strResumedRun, "SOURCE", "UNKNOWN", "继承标记");
    if (pResume != nullptr) {
        check(pResume->m_state.m_bInherited, "继承标记：resumed_from 置 is_inherited");
    }
    const lq::QueryImpact *pRelease =
        requireImpact(result, strRelease, "SOURCE", "UNKNOWN", "继承标记");
    if (pRelease != nullptr) {
        check(!pRelease->m_state.m_bInherited, "继承标记：普通结构边不置 is_inherited");
    }
    const lq::QueryImpact *pChild =
        requireImpact(result, strChildCheckpoint, "SOURCE", "UNKNOWN", "继承标记");
    if (pChild != nullptr) {
        check(pChild->m_state.m_bInherited, "继承标记：继承状态沿子路径保留");
        check(pathIs(*pChild, {"rel-init", "rel-produce"}), "继承标记：子路径长度 2");
        check(pChild->m_state.m_strTrainingBasis == "UNKNOWN", "继承标记：继承不提升训练依据");
    }
}

void testPruningAndCycles() {
    // 环：A→B→A，回边只保留为边，不无限展开。
    GraphBuilder cycleBuilder;
    const std::string strA = cycleBuilder.add(packageRef('a', 17U));
    const std::string strB = cycleBuilder.add(packageRef('b', 18U));
    cycleBuilder.link("rel-ab", "converted_to", strA, strB);
    cycleBuilder.link("rel-ba", "converted_to", strB, strA);
    const lq::QueryResult cycleResult =
        runQuery(cycleBuilder, packageRef('a', 17U), kImpact, {}, 16U, 1000U, 5000U, "环");
    checkCounts(cycleResult, 2U, 2U, "环");
    check(cycleResult.m_vImpacts.size() == 1U, "环：只对非根实体产生影响行");
    check(requireImpact(cycleResult, strB, "SOURCE", "UNKNOWN", "环") != nullptr,
          "环：B 的影响行是 SOURCE/UNKNOWN");

    // 剪枝：同一状态先以更短路径到达后，更深的同状态路径不再展开；
    // 下游节点的说明路径必须仍是最短前缀。
    GraphBuilder builder;
    const Json jsRoot = packageRef('c', 19U);
    const std::string strRoot = builder.add(jsRoot);
    const std::string strTarget = builder.add(packageRef('d', 20U));
    const std::string strMiddle = builder.add(packageRef('e', 21U));
    const std::string strDownstream = builder.add(packageRef('f', 22U));
    builder.link("rel-x", "converted_to", strRoot, strTarget);
    builder.link("rel-m", "converted_to", strRoot, strMiddle);
    builder.link("rel-mx", "converted_to", strMiddle, strTarget);
    builder.link("rel-z", "converted_to", strTarget, strDownstream);

    const lq::QueryResult result =
        runQuery(builder, jsRoot, kImpact, {}, 16U, 1000U, 5000U, "剪枝");
    checkCounts(result, 4U, 4U, "剪枝");
    check(countImpactsOf(result, strTarget) == 1U, "剪枝：同一状态只留一条影响行");
    const lq::QueryImpact *pDownstream =
        requireImpact(result, strDownstream, "SOURCE", "UNKNOWN", "剪枝");
    if (pDownstream != nullptr) {
        check(pathIs(*pDownstream, {"rel-x", "rel-z"}), "剪枝：下游路径使用最短前缀");
    }
}

// ---------------------------------------------------------------------------
// impact_continues=false 与 EXCLUDED
// ---------------------------------------------------------------------------

void testImpactContinuesStopsPropagation() {
    GraphBuilder builder;
    const Json jsRelease = namedRef("release", "release-1");
    const Json jsDeployment = namedRef("deployment", "deployment-1");
    const Json jsServiceViaDeployment = namedRef("service", "service-via-deployment");
    const Json jsServiceLoaded = namedRef("service", "service-loaded");
    const Json jsEpisode = namedRef("episode", "robot-3/attempt-000002");
    const std::string strRelease = builder.add(jsRelease);
    const std::string strDeployment = builder.add(jsDeployment);
    const std::string strServiceViaDeployment = builder.add(jsServiceViaDeployment);
    const std::string strServiceLoaded = builder.add(jsServiceLoaded);
    const std::string strEpisode = builder.add(jsEpisode);
    builder.link("rel-target", "targeted_by_deployment", strRelease, strDeployment);
    builder.link("rel-operated", "operated_service", strDeployment, strServiceViaDeployment);
    builder.link("rel-load", "loaded_by_service", strRelease, strServiceLoaded);
    builder.link("rel-episode", "used_by_episode", strServiceLoaded, strEpisode);

    const lq::QueryResult fromRelease =
        runQuery(builder, jsRelease, kImpact, {}, 16U, 1000U, 5000U, "impact 越不过部署目标");
    checkCounts(fromRelease, 4U, 3U, "impact 越不过部署目标");
    check(hasNode(fromRelease, strDeployment), "impact：部署目标节点仍被返回");
    check(hasEdge(fromRelease, "rel-target"), "impact：PLANNED_TARGET 边仍被返回");
    check(!hasNode(fromRelease, strServiceViaDeployment), "impact：不越过 impact_continues=false");
    check(!hasEdge(fromRelease, "rel-operated"), "impact：不返回部署之后的 operated_service");
    check(hasNode(fromRelease, strServiceLoaded) && hasNode(fromRelease, strEpisode),
          "impact：继续传播的分支到达服务与会话");
    checkTruncation(fromRelease, false, std::string(), "impact 越不过部署目标");
    check(requireImpact(fromRelease, strDeployment, "PLANNED_TARGET", "UNKNOWN",
                        "impact 越不过部署目标") != nullptr,
          "impact：部署目标本身有影响行");

    // 对照：同一个部署节点作为根时 operated_service 可以继续，证明上一条只是“不越过目标”。
    const lq::QueryResult fromDeployment =
        runQuery(builder, jsDeployment, kImpact, {}, 16U, 1000U, 5000U, "impact 从部署节点");
    checkCounts(fromDeployment, 2U, 1U, "impact 从部署节点");
    check(hasEdge(fromDeployment, "rel-operated"), "impact 从部署节点：operated_service 可走");
}

void testExcludedStops() {
    GraphBuilder builder;
    const Json jsDerived = derivedEpisodeRef('f', 9U);
    const Json jsRun = namedRef("run", "run-excluded");
    const Json jsCheckpoint = checkpointRef("run-excluded", 2000U, 'c');
    const std::string strDerived = builder.add(jsDerived);
    const std::string strRun = builder.add(jsRun);
    const std::string strCheckpoint = builder.add(jsCheckpoint);
    builder.link("rel-excluded", "excluded_from_run", strDerived, strRun, "RUN", {});
    builder.link("rel-produced", "produced_checkpoint", strRun, strCheckpoint);

    const lq::QueryResult impactResult =
        runQuery(builder, jsDerived, kImpact, {}, 16U, 1000U, 5000U, "EXCLUDED 终止");
    checkCounts(impactResult, 2U, 1U, "EXCLUDED 终止");
    check(hasEdge(impactResult, "rel-excluded"), "EXCLUDED：排除边本身可见");
    check(!hasNode(impactResult, strCheckpoint), "EXCLUDED：不越过排除节点");
    check(!hasEdge(impactResult, "rel-produced"), "EXCLUDED：不返回被排除运行的下游");
    check(requireImpact(impactResult, strRun, "EXCLUDED", "EXCLUDED", "EXCLUDED 终止") != nullptr,
          "EXCLUDED：影响行分类与依据都是 EXCLUDED");

    const lq::QueryResult trainPurpose =
        runQuery(builder, jsDerived, kImpact, {"train"}, 16U, 1000U, 5000U, "EXCLUDED 与 purposes");
    checkCounts(trainPurpose, 2U, 1U, "EXCLUDED 与 purposes");

    const lq::QueryResult sourcePurpose = runQuery(builder, jsDerived, kImpact, {"source"}, 16U,
                                                   1000U, 5000U, "EXCLUDED 被 purposes 过滤");
    checkCounts(sourcePurpose, 1U, 0U, "EXCLUDED 被 purposes 过滤");
    check(sourcePurpose.m_vImpacts.empty(), "EXCLUDED 被 purposes 过滤：无影响行");

    const lq::QueryResult fromRun =
        runQuery(builder, jsRun, kImpact, {}, 16U, 1000U, 5000U, "impact 从被排除运行");
    checkCounts(fromRun, 2U, 1U, "impact 从被排除运行");
    check(hasNode(fromRun, strCheckpoint), "impact 从被排除运行：produced_checkpoint 可走");
}

// ---------------------------------------------------------------------------
// 遍历上限
// ---------------------------------------------------------------------------

GraphBuilder makeConvertedChain(const std::vector<Json> &vRefs, std::vector<std::string> &vNodes) {
    GraphBuilder builder;
    for (const Json &jsRef : vRefs) {
        vNodes.push_back(builder.add(jsRef));
    }
    for (size_t nIndex = 1; nIndex < vNodes.size(); ++nIndex) {
        builder.link("rel-chain-" + std::to_string(nIndex), "converted_to", vNodes[nIndex - 1],
                     vNodes[nIndex]);
    }
    return builder;
}

void testMaxDepth() {
    std::vector<std::string> vNodes;
    const GraphBuilder builder = makeConvertedChain(
        {packageRef('a', 1U), packageRef('b', 2U), packageRef('c', 3U), packageRef('d', 4U)},
        vNodes);
    const Json jsRoot = packageRef('a', 1U);

    const lq::QueryResult depth0 =
        runQuery(builder, jsRoot, kImpact, {}, 0U, 1000U, 5000U, "max_depth=0");
    checkCounts(depth0, 1U, 0U, "max_depth=0");
    checkTruncation(depth0, true, "DEPTH_LIMIT", "max_depth=0");
    check(depth0.m_vImpacts.empty(), "max_depth=0：无影响行");

    const lq::QueryResult depth1 =
        runQuery(builder, jsRoot, kImpact, {}, 1U, 1000U, 5000U, "max_depth=1");
    checkCounts(depth1, 2U, 1U, "max_depth=1");
    checkTruncation(depth1, true, "DEPTH_LIMIT", "max_depth=1");
    check(depth1.m_vImpacts.size() == 1U, "max_depth=1：边界节点的一行影响");

    const lq::QueryResult depth2 =
        runQuery(builder, jsRoot, kImpact, {}, 2U, 1000U, 5000U, "max_depth=2");
    checkCounts(depth2, 3U, 2U, "max_depth=2");
    checkTruncation(depth2, true, "DEPTH_LIMIT", "max_depth=2");
    check(hasNode(depth2, vNodes[2]) && !hasNode(depth2, vNodes[3]),
          "max_depth=2：保留深度 2 的边界节点");

    // 深度 3 恰好覆盖整条链：没有第 4 条边，因此不截断。
    const lq::QueryResult depth3 =
        runQuery(builder, jsRoot, kImpact, {}, 3U, 1000U, 5000U, "max_depth=3");
    checkCounts(depth3, 4U, 3U, "max_depth=3");
    checkTruncation(depth3, false, std::string(), "max_depth=3");
    check(depth3.m_vImpacts.size() == 3U, "max_depth=3：三个非根实体各一行");
}

GraphBuilder makeConvertedStar(std::vector<std::string> &vNodes) {
    GraphBuilder builder;
    vNodes.push_back(builder.add(packageRef('a', 1U)));
    vNodes.push_back(builder.add(packageRef('b', 2U)));
    vNodes.push_back(builder.add(packageRef('c', 3U)));
    vNodes.push_back(builder.add(packageRef('d', 4U)));
    builder.link("rel-star-1", "converted_to", vNodes[0], vNodes[1]);
    builder.link("rel-star-2", "converted_to", vNodes[0], vNodes[2]);
    builder.link("rel-star-3", "converted_to", vNodes[0], vNodes[3]);
    return builder;
}

void testMaxNodes() {
    std::vector<std::string> vNodes;
    const GraphBuilder builder = makeConvertedStar(vNodes);
    const Json jsRoot = packageRef('a', 1U);

    const lq::QueryResult nodeOne =
        runQuery(builder, jsRoot, kImpact, {}, 16U, 1U, 5000U, "max_nodes=1");
    checkCounts(nodeOne, 1U, 0U, "max_nodes=1");
    checkTruncation(nodeOne, true, "NODE_LIMIT", "max_nodes=1");
    check(hasNode(nodeOne, vNodes[0]), "max_nodes=1：只保留根");
    check(nodeOne.m_vImpacts.empty(), "max_nodes=1：无影响行");

    const lq::QueryResult nodeTwo =
        runQuery(builder, jsRoot, kImpact, {}, 16U, 2U, 5000U, "max_nodes=2");
    checkCounts(nodeTwo, 2U, 1U, "max_nodes=2");
    checkTruncation(nodeTwo, true, "NODE_LIMIT", "max_nodes=2");
    checkEdgesSorted(nodeTwo, "max_nodes=2");
    check(nodeTwo.m_vImpacts.size() == 1U, "max_nodes=2：已到达的子节点仍有一行影响");

    const lq::QueryResult nodeFour =
        runQuery(builder, jsRoot, kImpact, {}, 16U, 4U, 5000U, "max_nodes=4");
    checkCounts(nodeFour, 4U, 3U, "max_nodes=4");
    checkTruncation(nodeFour, false, std::string(), "max_nodes=4");
    check(nodeFour.m_vImpacts.size() == 3U, "max_nodes=4：三个子节点各一行");
}

void testMaxEdges() {
    std::vector<std::string> vNodes;
    const GraphBuilder builder = makeConvertedStar(vNodes);
    const Json jsRoot = packageRef('a', 1U);

    const lq::QueryResult edgeTwo =
        runQuery(builder, jsRoot, kImpact, {}, 16U, 1000U, 2U, "max_edges=2");
    checkCounts(edgeTwo, 3U, 2U, "max_edges=2");
    checkTruncation(edgeTwo, true, "EDGE_LIMIT", "max_edges=2");
    check(hasNode(edgeTwo, vNodes[0]), "max_edges=2：根仍在结果里");
    check(edgeTwo.m_vImpacts.size() == 2U, "max_edges=2：已达的子节点各一行影响");

    // 边上限先于“加入新节点”生效：没有边就不引入只有一条悬挂边的节点。
    const lq::QueryResult edgeZero =
        runQuery(builder, jsRoot, kImpact, {}, 16U, 1000U, 0U, "max_edges=0");
    checkCounts(edgeZero, 1U, 0U, "max_edges=0");
    checkTruncation(edgeZero, true, "EDGE_LIMIT", "max_edges=0");
    check(edgeZero.m_vImpacts.empty(), "max_edges=0：无影响行");
}

// ---------------------------------------------------------------------------
// 菱形与环：不重复、不无限遍历
// ---------------------------------------------------------------------------

void testDiamondAndCycle() {
    GraphBuilder builder;
    const std::string strA = builder.add(packageRef('a', 1U));
    const std::string strB = builder.add(packageRef('b', 2U));
    const std::string strC = builder.add(packageRef('c', 3U));
    const std::string strD = builder.add(packageRef('d', 4U));
    builder.link("rel-ab", "converted_to", strA, strB);
    builder.link("rel-ac", "converted_to", strA, strC);
    builder.link("rel-bd", "converted_to", strB, strD);
    builder.link("rel-cd", "converted_to", strC, strD);
    builder.link("rel-da", "converted_to", strD, strA);  // 回边

    const lq::QueryResult result =
        runQuery(builder, packageRef('a', 1U), kImpact, {}, 16U, 1000U, 5000U, "菱形与环");
    checkCounts(result, 4U, 5U, "菱形与环");
    check(countEdgesOfType(result, "converted_to") == 5U, "菱形与环：回边也作为一条边返回");
    std::set<std::string> setRelationIds;
    for (const lq::QueryEdge &edge : result.m_vEdges) {
        setRelationIds.insert(edge.m_strRelationId);
    }
    check(setRelationIds.size() == result.m_vEdges.size(), "菱形与环：relation_id 不重复");
    std::set<std::string> setNodeIds;
    for (const lq::QueryNode &node : result.m_vNodes) {
        setNodeIds.insert(node.m_strNodeId);
    }
    check(setNodeIds.size() == result.m_vNodes.size(), "菱形与环：node_id 不重复");
    checkNodesSorted(result, "菱形与环");
    checkEdgesSorted(result, "菱形与环");
    check(result.m_vImpacts.size() == 3U, "菱形与环：B/C/D 各一行影响");
    const lq::QueryImpact *pD = requireImpact(result, strD, "SOURCE", "UNKNOWN", "菱形与环");
    if (pD != nullptr) {
        check(pathIs(*pD, {"rel-ab", "rel-bd"}), "菱形与环：汇合点取字典序最小的等长路径");
    }
}

// ---------------------------------------------------------------------------
// 节点状态：PENDING_REFERENCE / CONFLICT
// ---------------------------------------------------------------------------

void testPendingRoot() {
    GraphBuilder builder;
    const Json jsRoot = packageRef('e', 7U);
    const Json jsNeighbour = packageRef('f', 8U);
    const std::string strNeighbour = builder.add(jsNeighbour);
    const std::string strRoot = lq::nodeId(kProject, jsRoot);
    builder.link("rel-from-pending", "converted_to", strRoot, strNeighbour);

    const lq::QueryResult result =
        runQuery(builder, jsRoot, kImpact, {}, 16U, 1000U, 5000U, "根缺定义");
    checkCounts(result, 1U, 0U, "根缺定义");
    check(nodeState(result, strRoot) == "PENDING_REFERENCE", "根缺定义：状态 PENDING_REFERENCE");
    const lq::QueryNode *pRoot = findNode(result, strRoot);
    check(pRoot != nullptr && pRoot->m_jsRef == jsRoot, "根缺定义：仍返回请求中的固定引用");
    check(!result.m_bTruncated, "根缺定义：不是截断");
    check(result.m_vImpacts.empty(), "根缺定义：无影响行");
}

void testPendingDefinitionStopsPropagation() {
    GraphBuilder builder;
    const Json jsRoot = namedRef("release", "release-pending-neighbour");
    const Json jsPending = namedRef("service", "service-pending");
    const Json jsTail = namedRef("episode", "episode-after-pending");
    const std::string strRoot = builder.add(jsRoot);
    const std::string strPending = builder.add(jsPending, "PENDING_REFERENCE");
    const std::string strTail = builder.add(jsTail);
    builder.link("rel-load", "loaded_by_service", strRoot, strPending);
    builder.link("rel-episode", "used_by_episode", strPending, strTail);

    const lq::QueryResult result =
        runQuery(builder, jsRoot, kImpact, {}, 16U, 1000U, 5000U, "PENDING 邻居");
    checkCounts(result, 2U, 1U, "PENDING 邻居");
    check(nodeState(result, strPending) == "PENDING_REFERENCE", "PENDING 邻居：状态保持");
    check(!hasNode(result, strTail), "PENDING 邻居：不再继续传播");
    check(nodeState(result, strRoot) == "KNOWN", "PENDING 邻居：根状态不被污染");
    check(requireImpact(result, strPending, "CONFIRMED_LOAD", "UNKNOWN", "PENDING 邻居") != nullptr,
          "PENDING 邻居：端点仍有一行影响");

    const lq::QueryResult fromPending =
        runQuery(builder, jsPending, kImpact, {}, 16U, 1000U, 5000U, "PENDING 作根");
    checkCounts(fromPending, 1U, 0U, "PENDING 作根");
    check(nodeState(fromPending, strPending) == "PENDING_REFERENCE", "PENDING 作根：状态保持");
    check(fromPending.m_vImpacts.empty(), "PENDING 作根：无影响行");
}

void testConflictStopsOwnBranchOnly() {
    GraphBuilder builder;
    const Json jsRoot = namedRef("release", "release-conflict");
    const Json jsConflict = namedRef("service", "service-conflict");
    const Json jsKnown = namedRef("service", "service-known");
    const Json jsTailConflict = namedRef("episode", "episode-under-conflict");
    const Json jsTailKnown = namedRef("episode", "episode-under-known");
    const std::string strRoot = builder.add(jsRoot);
    const std::string strConflict = builder.add(jsConflict, "CONFLICT");
    const std::string strKnown = builder.add(jsKnown);
    const std::string strTailConflict = builder.add(jsTailConflict);
    const std::string strTailKnown = builder.add(jsTailKnown);
    builder.link("rel-load-conflict", "loaded_by_service", strRoot, strConflict);
    builder.link("rel-episode-conflict", "used_by_episode", strConflict, strTailConflict);
    builder.link("rel-load-known", "loaded_by_service", strRoot, strKnown);
    builder.link("rel-episode-known", "used_by_episode", strKnown, strTailKnown);

    const lq::QueryResult result =
        runQuery(builder, jsRoot, kImpact, {}, 16U, 1000U, 5000U, "CONFLICT 只停自己的分支");
    checkCounts(result, 4U, 3U, "CONFLICT 只停自己的分支");
    check(nodeState(result, strConflict) == "CONFLICT", "CONFLICT：节点状态保留");
    check(nodeState(result, strKnown) == "KNOWN", "CONFLICT：邻居不被污染成 CONFLICT");
    check(!hasNode(result, strTailConflict), "CONFLICT：不越过冲突节点");
    check(!hasEdge(result, "rel-episode-conflict"), "CONFLICT：冲突节点之后的边不返回");
    check(hasNode(result, strTailKnown) && hasEdge(result, "rel-episode-known"),
          "CONFLICT：同一层的其它分支照常传播");
    check(requireImpact(result, strConflict, "CONFIRMED_LOAD", "UNKNOWN", "CONFLICT") != nullptr,
          "CONFLICT：冲突端点自身仍有一行影响");

    const lq::QueryResult conflictRoot =
        runQuery(builder, jsConflict, kImpact, {}, 16U, 1000U, 5000U, "CONFLICT 作根");
    checkCounts(conflictRoot, 1U, 0U, "CONFLICT 作根");
    check(nodeState(conflictRoot, strConflict) == "CONFLICT", "CONFLICT 作根：状态保持");
    check(conflictRoot.m_vImpacts.empty(), "CONFLICT 作根：无影响行");
}

void testMissingNeighbourDefinitionDropped() {
    GraphBuilder builder;
    const Json jsRoot = packageRef('a', 1U);
    const Json jsMissing = packageRef('b', 2U);
    const std::string strRoot = builder.add(jsRoot);
    const std::string strMissing = lq::nodeId(kProject, jsMissing);
    builder.link("rel-missing", "converted_to", strRoot, strMissing);
    builder.addGap(Json{{"node_id", strMissing},
                        {"evidence_id", nullptr},
                        {"code", "REFERENCE_MISSING"},
                        {"message", "参考正文未到"}});
    builder.addGap(Json{{"node_id", strRoot},
                        {"evidence_id", nullptr},
                        {"code", "USAGE_PARTIAL"},
                        {"message", "使用名单只覆盖部分成员"}});

    const lq::QueryResult result =
        runQuery(builder, jsRoot, kImpact, {}, 16U, 1000U, 5000U, "缺定义邻居");
    checkCounts(result, 1U, 0U, "缺定义邻居");
    check(!hasEdge(result, "rel-missing"), "缺定义邻居：无法给出 ref 的边不投影");
    const std::vector<std::string> vCodes = gapCodes(result);
    check(vCodes.size() == 1U && vCodes[0] == "USAGE_PARTIAL",
          "缺定义邻居：只保留仍指向返回子图的 gap");
    check(!result.m_bTruncated, "缺定义邻居：不是截断");
    check(result.m_vImpacts.empty(), "缺定义邻居：无影响行");
}

void testRootUsesSnapshotDefinition() {
    GraphBuilder builder;
    const Json jsRoot = namedRef("release", "release-fixture");
    Json jsStored = jsRoot;
    jsStored["digest"] = sha64('a');
    builder.add(jsStored);
    const lq::QueryResult result =
        runQuery(builder, jsRoot, kImpact, {}, 16U, 1000U, 5000U, "根使用快照定义");
    checkCounts(result, 1U, 0U, "根使用快照定义");
    const lq::QueryNode *pRoot = findNode(result, lq::nodeId(kProject, jsRoot));
    check(pRoot != nullptr && pRoot->m_jsRef.contains("digest"),
          "根使用快照定义：返回快照的完整固定引用");
}

// ---------------------------------------------------------------------------
// 注册表过滤、确定性、缺口、计数与覆盖
// ---------------------------------------------------------------------------

void testUnregisteredTypeIgnored() {
    GraphBuilder builder;
    const Json jsRoot = namedRef("release", "release-unknown-edge");
    const std::string strRoot = builder.add(jsRoot);
    const std::string strTarget = builder.add(namedRef("service", "service-unknown-edge"));
    builder.link("rel-unknown", "mystery_future_relation", strRoot, strTarget);

    const lq::QueryResult result =
        runQuery(builder, jsRoot, kImpact, {}, 16U, 1000U, 5000U, "未注册关系");
    checkCounts(result, 1U, 0U, "未注册关系");
    check(!hasEdge(result, "rel-unknown"), "未注册关系：不参与遍历也不出现在 edges");
    check(!result.m_bTruncated, "未注册关系：不是截断");
    check(result.m_vImpacts.empty(), "未注册关系：无影响行");
}

void testTraceIgnoresImpactContinues() {
    GraphBuilder builder;
    const Json jsRelease = namedRef("release", "release-trace");
    const Json jsDeployment = namedRef("deployment", "deployment-trace");
    const Json jsService = namedRef("service", "service-trace");
    const std::string strRelease = builder.add(jsRelease);
    const std::string strDeployment = builder.add(jsDeployment);
    const std::string strService = builder.add(jsService);
    builder.link("rel-target", "targeted_by_deployment", strRelease, strDeployment);
    builder.link("rel-operated", "operated_service", strDeployment, strService);

    // trace 没有 impact_continues 字段：反向来源查询必须继续经过部署目标。
    const lq::QueryResult result =
        runQuery(builder, jsService, kTrace, {}, 16U, 1000U, 5000U, "trace 越过部署目标");
    checkCounts(result, 3U, 2U, "trace 越过部署目标");
    check(hasNode(result, strRelease), "trace 越过部署目标：到达发布");
    check(hasEdge(result, "rel-target"), "trace 越过部署目标：targeted_by_deployment 可走");
    checkTraceHasNoImpacts(result, "trace 越过部署目标");
}

void testDeterministicOrdering() {
    GraphBuilder first;
    const Json jsRoot = namedRef("release", "release-order");
    const std::string strRoot = first.add(jsRoot);
    const std::string strDeployment = first.add(namedRef("deployment", "deployment-order"));
    const std::string strService = first.add(namedRef("service", "service-order"));
    const std::string strEpisode = first.add(namedRef("episode", "episode-order"));
    first.link("rel-z-target", "targeted_by_deployment", strRoot, strDeployment);
    first.link("rel-a-load", "loaded_by_service", strRoot, strService);
    first.link("rel-m-episode", "used_by_episode", strService, strEpisode);

    GraphBuilder second = first;
    second.reverseInsertionOrder();

    const lq::QueryResult resultFirst =
        runQuery(first, jsRoot, kImpact, {}, 16U, 1000U, 5000U, "确定性：首次");
    const lq::QueryResult resultSecond =
        runQuery(second, jsRoot, kImpact, {}, 16U, 1000U, 5000U, "确定性：逆序输入");
    check(serializeResult(resultFirst) == serializeResult(resultSecond),
          "确定性：同一图的不同插入顺序得到逐字节相同的报告");
    check(serializeResult(resultFirst) == serializeResult(resultFirst),
          "确定性：重复查询得到逐字节相同的报告");
    checkNodesSorted(resultFirst, "确定性");
    checkEdgesSorted(resultFirst, "确定性");
    check(hasNode(resultFirst, lq::nodeId(kProject, jsRoot)), "确定性：报告仍包含根节点");
    check(resultFirst.m_vImpacts.size() == 3U, "确定性：三行影响");
    bool bImpactsSorted = true;
    for (size_t nIndex = 1; nIndex < resultFirst.m_vImpacts.size(); ++nIndex) {
        if (resultFirst.m_vImpacts[nIndex - 1].m_strNodeId >
            resultFirst.m_vImpacts[nIndex].m_strNodeId) {
            bImpactsSorted = false;
        }
    }
    check(bImpactsSorted, "确定性：影响行按终点 node_id 升序");
}

void testGapsFiltering() {
    GraphBuilder builder;
    const Json jsRoot = namedRef("release", "release-gaps");
    const Json jsNeighbour = namedRef("service", "service-gaps");
    const std::string strRoot = builder.add(jsRoot);
    const std::string strNeighbour = builder.add(jsNeighbour);
    builder.link("rel-gap-ok", "loaded_by_service", strRoot, strNeighbour);
    const std::string strAbsent = lq::nodeId(kProject, namedRef("service", "service-absent"));

    builder.addGap(Json{{"node_id", strRoot},
                        {"evidence_id", nullptr},
                        {"code", "USAGE_PARTIAL"},
                        {"message", "使用名单不完整"}});
    builder.addGap(Json{{"node_id", strAbsent},
                        {"evidence_id", nullptr},
                        {"code", "NODE_GONE"},
                        {"message", "节点不在返回子图"}});
    builder.addGap(Json{{"node_id", nullptr},
                        {"evidence_id", nullptr},
                        {"code", "GLOBAL"},
                        {"message", "整份报告的覆盖缺口"}});
    builder.addGap(Json{{"node_id", strAbsent},
                        {"relation_id", "rel-gap-ok"},
                        {"evidence_id", nullptr},
                        {"code", "RELATION_OK"},
                        {"message", "关系锚点命中"}});
    builder.addGap(Json{{"node_id", strRoot},
                        {"relation_id", "rel-gap-absent"},
                        {"evidence_id", nullptr},
                        {"code", "NODE_ANCHOR_WINS"},
                        {"message", "节点锚点命中即可保留"}});
    builder.addGap(Json{{"relation_id", "rel-gap-absent"},
                        {"evidence_id", nullptr},
                        {"code", "RELATION_GONE"},
                        {"message", "关系锚点未命中"}});
    builder.addGap(Json{"不是对象"});

    const lq::QueryResult result =
        runQuery(builder, jsRoot, kImpact, {}, 16U, 1000U, 5000U, "缺口过滤");
    const std::vector<std::string> vCodes = gapCodes(result);
    check(vCodes.size() == 4U, "缺口过滤：只保留四类命中项，非对象项被跳过");
    check(vCodes.size() == 4U && vCodes[0] == "USAGE_PARTIAL" && vCodes[1] == "GLOBAL" &&
              vCodes[2] == "RELATION_OK" && vCodes[3] == "NODE_ANCHOR_WINS",
          "缺口过滤：保留输入顺序与正确的锚点判定");
    check(result.m_vGaps.size() == 4U, "缺口过滤：不复制输入之外的缺口");
    check(hasNode(result, strNeighbour), "缺口过滤：子图本身完整");

    // 影响行与 coverage.reasons 都带本报告已枚举的缺口代码。
    check(result.m_vImpacts.size() == 1U, "缺口过滤：一行影响");
    if (!result.m_vImpacts.empty()) {
        check(result.m_vImpacts[0].m_vGapCodes == vCodes, "缺口过滤：影响行带缺口代码");
    }
    check(result.m_coverage.m_vReasons.empty(), "缺口过滤：coverage.reasons 不合并缺口代码");
    check(result.m_coverage.m_strScope == "REGISTERED_EVIDENCE", "缺口过滤：coverage.scope 固定");
}

void testCountsAndCoverage() {
    GraphBuilder builder;
    const Json jsRoot = namedRef("release", "release-coverage");
    const std::string strRoot = builder.add(jsRoot);
    const std::string strService = builder.add(namedRef("service", "service-coverage"));
    builder.link("rel-load", "loaded_by_service", strRoot, strService);
    builder.addGap(Json{{"node_id", strService},
                        {"evidence_id", nullptr},
                        {"code", "USAGE_PARTIAL"},
                        {"message", "使用名单不完整"}});
    lq::QueryCoverage &coverage = builder.mutableCoverage();
    coverage.m_strNativeBackfillState = "PARTIAL";
    coverage.m_strUsage = "partial";
    coverage.m_u64KnownTrainingMembers = 1U;
    coverage.m_bHasConfirmedTrainingMembers = true;
    coverage.m_u64ConfirmedTrainingMembers = 1U;
    coverage.m_bHasUnconfirmedTrainingMembers = true;
    coverage.m_u64UnconfirmedTrainingMembers = 0U;
    coverage.m_vReasons = {"SYNTHETIC_NATIVE_PROJECTION"};

    const lq::QueryResult result =
        runQuery(builder, jsRoot, kImpact, {}, 16U, 1000U, 5000U, "计数与覆盖");
    checkCounts(result, 2U, 1U, "计数与覆盖");
    check(result.m_counts.m_nGaps == 1U, "计数与覆盖：gaps 计数为 1");
    check(result.m_counts.m_nImpacts == 1U, "计数与覆盖：impacts 计数为 1");
    check(result.m_vGaps.size() == 1U && result.m_vImpacts.size() == 1U,
          "计数与覆盖：四类计数与四个数组一致");

    check(result.m_coverage.m_strScope == "REGISTERED_EVIDENCE", "计数与覆盖：scope 固定");
    check(result.m_coverage.m_strNativeBackfillState == "PARTIAL", "计数与覆盖：回填状态回声");
    check(result.m_coverage.m_strUsage == "partial", "计数与覆盖：使用覆盖回声");
    check(result.m_coverage.m_u64KnownTrainingMembers == 1U, "计数与覆盖：已知成员数回声");
    check(result.m_coverage.m_bHasConfirmedTrainingMembers &&
              result.m_coverage.m_u64ConfirmedTrainingMembers == 1U,
          "计数与覆盖：确认成员数回声");
    check(result.m_coverage.m_bHasUnconfirmedTrainingMembers &&
              result.m_coverage.m_u64UnconfirmedTrainingMembers == 0U,
          "计数与覆盖：未确认成员数回声");
    check(result.m_coverage.m_vReasons == std::vector<std::string>{"SYNTHETIC_NATIVE_PROJECTION"},
          "计数与覆盖：reasons 由引擎提供，核心不改写");
    if (!result.m_vImpacts.empty()) {
        check(result.m_vImpacts[0].m_vGapCodes == std::vector<std::string>{"USAGE_PARTIAL"},
              "计数与覆盖：影响行带缺口代码");
    }

    // 默认快照覆盖：核心给出明确默认值，不声称外部全量。
    GraphBuilder plain;
    const Json jsPlainRoot = namedRef("release", "release-plain");
    plain.add(jsPlainRoot);
    const lq::QueryResult plainResult =
        runQuery(plain, jsPlainRoot, kImpact, {}, 16U, 1000U, 5000U, "默认覆盖");
    check(plainResult.m_coverage.m_strScope == "REGISTERED_EVIDENCE", "默认覆盖：scope");
    check(plainResult.m_coverage.m_strNativeBackfillState == "NOT_STARTED", "默认覆盖：回填状态");
    check(plainResult.m_coverage.m_strUsage == "unknown", "默认覆盖：使用覆盖");
    check(plainResult.m_coverage.m_vReasons.empty(), "默认覆盖：无原因");
    check(!plainResult.m_coverage.m_bHasConfirmedTrainingMembers &&
              !plainResult.m_coverage.m_bHasUnconfirmedTrainingMembers,
          "默认覆盖：成员数不可判定");
}

void testEmptyNeighbourhood() {
    GraphBuilder builder;
    const Json jsRoot = packageRef('a', 9U);
    builder.add(jsRoot);
    const lq::QueryResult result =
        runQuery(builder, jsRoot, kTrace, {}, 16U, 1000U, 5000U, "空邻域");
    checkCounts(result, 1U, 0U, "空邻域");
    checkTruncation(result, false, std::string(), "空邻域");
    check(result.m_vGaps.empty(), "空邻域：没有缺口");
    check(result.m_vImpacts.empty(), "空邻域：没有影响行");
}

void testInvalidRequests() {
    GraphBuilder builder;
    builder.add(packageRef('a', 1U));
    const Json jsValidRoot = packageRef('a', 1U);

    lq::QueryRequest request;
    request.m_strProjectId = kProject;
    request.m_jsRoot = jsValidRoot;

    lq::QueryResult noProject;
    request.m_strProjectId.clear();
    check(!lq::runLineageQuery(builder.snapshot(), request, noProject),
          "非法请求：缺 project_id 返回 false");
    check(!noProject.m_strError.empty(), "非法请求：缺 project_id 给出错误信息");
    check(noProject.m_vNodes.empty() && noProject.m_vEdges.empty() &&
              noProject.m_vImpacts.empty(),
          "非法请求：失败时不返回半成品子图");

    request.m_strProjectId = kProject;
    request.m_jsRoot = Json::object();
    lq::QueryResult emptyRoot;
    check(!lq::runLineageQuery(builder.snapshot(), request, emptyRoot),
          "非法根引用：空对象返回 false");
    check(!emptyRoot.m_strError.empty(), "非法根引用：空对象给出错误信息");

    request.m_jsRoot = namedRef("latest", "x");
    lq::QueryResult unknownKind;
    check(!lq::runLineageQuery(builder.snapshot(), request, unknownKind),
          "非法根引用：未注册 kind 返回 false");
    check(!unknownKind.m_strError.empty(), "非法根引用：未注册 kind 给出错误信息");

    request.m_jsRoot = Json::array();
    lq::QueryResult notObject;
    check(!lq::runLineageQuery(builder.snapshot(), request, notObject),
          "非法根引用：非对象返回 false");

    request.m_jsRoot = Json{{"kind", "package"}, {"id", hex32('a')}, {"version", 0}};
    lq::QueryResult badVersion;
    check(!lq::runLineageQuery(builder.snapshot(), request, badVersion),
          "非法根引用：version=0 返回 false");
    check(!badVersion.m_strError.empty(), "非法根引用：version=0 给出错误信息");
}

}  // namespace

int main() {
    testStoredAsChain();
    testDerivedFromDirections();
    testPurposeFilter();
    testPurposeKeepsBridgeEdges();
    testPropagationClassificationBranches();
    testLoadAndUseDoNotUpgradeTrainingBasis();
    testMultiStateSameEntity();
    testShortestPathSelection();
    testInheritedFlag();
    testPruningAndCycles();
    testImpactContinuesStopsPropagation();
    testExcludedStops();
    testMaxDepth();
    testMaxNodes();
    testMaxEdges();
    testDiamondAndCycle();
    testPendingRoot();
    testPendingDefinitionStopsPropagation();
    testConflictStopsOwnBranchOnly();
    testMissingNeighbourDefinitionDropped();
    testRootUsesSnapshotDefinition();
    testUnregisteredTypeIgnored();
    testTraceIgnoresImpactContinues();
    testDeterministicOrdering();
    testGapsFiltering();
    testCountsAndCoverage();
    testEmptyNeighbourhood();
    testInvalidRequests();
    std::cout << "血缘查询：" << g_nChecks << " 项检查，失败 " << g_nFailures << " 项\n";
    return g_nFailures == 0 ? 0 : 1;
}
