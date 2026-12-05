#pragma once

/**
 * @file placement.h
 * @brief 对象 ID 到 PG、PG 到副本节点的确定性映射。
 *
 * PG 映射由已复制的 Placement 节点集合派生；迁移完成时切换集合（store-design §6.3）。
 *
 * 约束：
 *   - 映射只由对象 ID、PG 序号与节点集合决定；同一输入在任意节点上得到同一结果。
 *   - 节点集合变化不移动已有对象，迁移按 PG 进行。
 *   - 映射不读随机数与时钟，节点 ID 的命名规律不影响分布。
 */

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "engine/types.h"

namespace sp {
namespace engine {

/**
 * @brief PG 的固定副本列表。
 *
 * 副本顺序即 Rendezvous 权重序，不来自配置（§2「固定 3 个完整副本」）。
 */
struct PlacementGroup {
    uint32_t m_u32PgId = 0;
    std::vector<std::string> m_vReplicaNodes;
};

/** @brief 对象与 PG 的归属计算，以及 PG 的副本选取。 */
class Placement {
public:
    Placement() = default;

    /** @brief 设置当前集群的活跃节点；排序去重后固定顺序，保证同一节点集合映射稳定。 */
    void setNodes(const std::vector<std::string> &vNodeIds);
    /**
     * @brief 安装节点来源回调。
     *
     * Provider 在服务线程启动前安装；状态来自复制元数据，运行中不修改回调本身。
     */
    void setNodeProvider(std::function<std::vector<std::string>()> fnNodes) {
        m_fnNodes = std::move(fnNodes);
    }

    /** @brief 对象 ID 的 Rendezvous Hash 归属 PG（§6）；返回 PG 序号，范围 [0, 4096)。 */
    uint32_t pgForObject(const std::string &strObjectId) const;

    /**
     * @brief 由 PG 序号与节点集合确定性派生固定副本列表。
     *
     * @note 节点数不足副本数时返回全部节点，不补位也不报错。
     */
    PlacementGroup groupForPg(uint32_t u32PgId) const;

    /** @brief 为对象直接取副本节点列表，等价于 groupForPg(pgForObject(id))。 */
    std::vector<std::string> replicasForObject(const std::string &strObjectId) const;

    /**
     * @brief 在健康节点中补齐 PG 的副本，返回需要新增的节点。
     * @param group        当前 PG，已有副本从中读取，结果不重复其中节点。
     * @param vHealthyNodes 候选集合，如剩余健康节点。
     * @param nTarget      期望副本总数；已有副本算在内。
     * @param u32Attempt   轮换起点序号，避免修复反复选中同一个损坏节点。
     * @return 需新增的节点；候选为空或已满足目标时返回空列表。
     */
    std::vector<std::string> pickReplacementNodes(
        const PlacementGroup &group, const std::vector<std::string> &vHealthyNodes,
        int nTarget, uint32_t u32Attempt) const;

    const std::vector<std::string> &nodes() const { return m_vNodes; }

private:
    std::vector<std::string> m_vNodes;
    std::function<std::vector<std::string>()> m_fnNodes;
};

}  // namespace engine
}  // namespace sp
