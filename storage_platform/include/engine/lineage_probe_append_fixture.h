#pragma once

/**
 * @file lineage_probe_append_fixture.h
 * @brief P4 B2.4：**仅测试**使用的追加准入凭证（header-only，无运行时消费者、无真实 cv13 入口）。
 *
 * 目的：把"某次已完成的测试个人客户端结论 + 规范团队令牌 + 一个共同截止"绑定到**一条确定的
 * 候选命令字节**上，并在既有 `appendProposeBatch` 的同一临界区内、紧邻索引分配与持久追加处复核。
 *
 * 约束（设计层面，不是实现之后补的说明）：
 * - 凭证**不可复制、不可移动**，只能由 `RaftNode` 与测试命名空间的
 *   `lineage_probe_fixture::ProbeAppendPermitIssuer` 构造；没有公开工厂。
 * - 命令字节只来自凭证；调用方不能同时传命令和凭证、也不能在消费后复用。
 * - 本地测试权限仅此一途：它不证明证书身份、不代表跨实例策略，也不是生产授权。
 * - 复核失败/过期/形状不符一律按普通拒绝处理：不占索引、不派发、不新增指标语义。
 *
 * @note 截止只在**追加前**的临界区内检查；它不覆盖随后的 fsync、复制与提交，也不排除
 *       已完成的 pending→rollback ABA 或崩溃重放（这些属后续独立阶段）。
 */

#include <chrono>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>

#include "engine/lineage_activation_probe.h"

namespace sp {
namespace engine {

class RaftNode;

namespace lineage_probe_fixture {

/** @brief 测试命名空间内的构造方（`friend` 授权它的 `make` 使用私有构造函数）。 */
class ProbeAppendPermitIssuer;

}  // namespace lineage_probe_fixture

/**
 * @brief B2.4 测试命令字节的**共享**上限（签发方与节点侧校验使用同一数值）。
 * @note 仅测试契约，不推广为任何生产命令的长度规则。
 */
inline constexpr std::size_t kMaxLineageProbeFixtureCommandBytes = 16 * 1024;

/**
 * @brief 一次性追加准入凭证（不可复制/移动，析构公有）。
 *
 * 内容全部为不可变快照：owner 指针只用于与当前 RaftNode 比对，token 与命令字节在构造时
 * 复制一次，截止是调用方给的 common steady 时刻。
 */
class LineageProbeAppendPermitForTest final {
public:
    ~LineageProbeAppendPermitForTest() = default;
    LineageProbeAppendPermitForTest(const LineageProbeAppendPermitForTest &) = delete;
    LineageProbeAppendPermitForTest &operator=(const LineageProbeAppendPermitForTest &) = delete;
    LineageProbeAppendPermitForTest(LineageProbeAppendPermitForTest &&) = delete;
    LineageProbeAppendPermitForTest &operator=(LineageProbeAppendPermitForTest &&) = delete;

private:
    LineageProbeAppendPermitForTest(const RaftNode *pOwner, std::string strCommand,
                                    lineage_activation_probe::ProbeToken token,
                                    std::chrono::steady_clock::time_point tpDeadline)
        : m_pOwner(pOwner),
          m_strCommand(std::move(strCommand)),
          m_token(std::move(token)),
          m_tpDeadline(tpDeadline) {}

    // 只有 RaftNode 读取内容；只有测试签发方可以构造。
    friend class RaftNode;
    friend class lineage_probe_fixture::ProbeAppendPermitIssuer;

    const RaftNode *m_pOwner = nullptr;
    std::string m_strCommand;
    lineage_activation_probe::ProbeToken m_token;
    std::chrono::steady_clock::time_point m_tpDeadline{};
};

}  // namespace engine
}  // namespace sp
