/**
 * @file placement.cpp
 * @brief 对象到 PG、PG 到副本节点的确定性映射。
 *
 * 约束：
 *   - 映射只由对象 ID、PG 序号与节点集合决定，与节点顺序、节点命名无关。
 *   - 节点集合变化不移动已有对象，迁移按 PG 进行（store-design §6.3）。
 *   - 不读随机数与时钟；同一输入在任意节点上得到同一结果。
 */

#include "engine/placement.h"

#include <algorithm>
#include <limits>

#include "common/crypto.h"

namespace sp {
namespace engine {
namespace {

int hexDigit(char cChar) {
    if (cChar >= '0' && cChar <= '9') {
        return cChar - '0';
    }
    if (cChar >= 'a' && cChar <= 'f') {
        return cChar - 'a' + 10;
    }
    return 0;
}

// Rendezvous Hash 权重：sha256(variant) 的前 8 字节（大端）。
//
// - 输入是哈希而非节点名本身，节点 ID的命名规律因此不影响分布。
uint64_t rendezvousWeight(const std::string &strVariant) {
    const std::string strHash = sha256Hex(strVariant);
    uint64_t u64Weight = 0;
    for (size_t nIndex = 0; nIndex < 16 && nIndex + 1 < strHash.size(); nIndex += 2) {
        u64Weight = (u64Weight << 8) |
                    static_cast<uint64_t>((hexDigit(strHash[nIndex]) << 4) |
                                          hexDigit(strHash[nIndex + 1]));
    }
    return u64Weight;
}

// - 拼出 (PG, 节点) 的组合键；分隔符取 0x1f，节点 ID 中不会出现该字节。
std::string pgNodeVariant(uint32_t u32PgId, const std::string &strNodeId) {
    return "pg-" + std::to_string(u32PgId) + "\x1f" + strNodeId;
}

}  // namespace

void Placement::setNodes(const std::vector<std::string> &vNodeIds) {
    m_vNodes = vNodeIds;
    std::sort(m_vNodes.begin(), m_vNodes.end());
    m_vNodes.erase(std::unique(m_vNodes.begin(), m_vNodes.end()), m_vNodes.end());
}

uint32_t Placement::pgForObject(const std::string &strObjectId) const {
    // 对象落到固定候选集（4096 个 PG）中的一格。
    //
    // - PG 集合不随节点增删变化，因此取模即等价，归属长期稳定。
    // - 扩容只迁移受影响的 PG（§6）。
    const uint64_t u64Weight = rendezvousWeight("object-" + strObjectId);
    return static_cast<uint32_t>(u64Weight % kPlacementGroupCount);
}

PlacementGroup Placement::groupForPg(uint32_t u32PgId) const {
    const auto vNodes = m_fnNodes ? m_fnNodes() : m_vNodes;
    PlacementGroup group;
    group.m_u32PgId = u32PgId;
    if (vNodes.empty()) {
        return group;
    }
    // 固定副本列表：按 (pg, node) 权重降序取前 kReplicaCount 个节点。
    //
    // - 排序输入只有 PG 序号与节点集合，同一 PG的顺序因此可复现（§2「固定 3 个整副本」）。
    // - 节点数少于副本数时返回全部节点，不补空位。
    std::vector<std::pair<uint64_t, std::string>> vWeighted;
    vWeighted.reserve(vNodes.size());
    for (const std::string &strNodeId : vNodes) {
        vWeighted.emplace_back(
            rendezvousWeight(pgNodeVariant(u32PgId, strNodeId)), strNodeId);
    }
    std::sort(vWeighted.begin(), vWeighted.end(),
              [](const auto &left, const auto &right) {
                  // - 权重相同时按节点 ID 升序兜底，保证排序全序且确定。
                  if (left.first != right.first) {
                      return left.first > right.first;
                  }
                  return left.second < right.second;
              });
    const size_t nTake =
        std::min<size_t>(static_cast<size_t>(kReplicaCount), vWeighted.size());
    for (size_t nIndex = 0; nIndex < nTake; ++nIndex) {
        group.m_vReplicaNodes.push_back(vWeighted[nIndex].second);
    }
    return group;
}

std::vector<std::string> Placement::replicasForObject(const std::string &strObjectId) const {
    return groupForPg(pgForObject(strObjectId)).m_vReplicaNodes;
}

std::vector<std::string> Placement::pickReplacementNodes(
    const PlacementGroup &group, const std::vector<std::string> &vHealthyNodes, int nTarget,
    uint32_t u32Attempt) const {
    std::vector<std::string> vHave = group.m_vReplicaNodes;
    std::sort(vHave.begin(), vHave.end());
    std::vector<std::string> vCandidates = vHealthyNodes;
    std::sort(vCandidates.begin(), vCandidates.end());
    std::vector<std::string> vOut;
    if (vCandidates.empty()) {
        return vOut;
    }
    const size_t nStart = static_cast<size_t>(u32Attempt) % vCandidates.size();
    for (size_t nStep = 0; nStep < vCandidates.size() &&
                           static_cast<int>(vHave.size() + vOut.size()) < nTarget;
         ++nStep) {
        const std::string &strNodeId = vCandidates[(nStart + nStep) % vCandidates.size()];
        if (std::binary_search(vHave.begin(), vHave.end(), strNodeId)) {
            continue;
        }
        if (std::find(vOut.begin(), vOut.end(), strNodeId) != vOut.end()) {
            continue;
        }
        vOut.push_back(strNodeId);
    }
    return vOut;
}

}  // namespace engine
}  // namespace sp
