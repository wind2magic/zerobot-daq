#pragma once

/**
 * @file lineage_probe_append_test_fixture.h
 * @brief P4 B2.4：**仅测试二进制**使用的探测许可签发器（header-only，gRPC 构建）。
 *
 * 本文件实现 `sp::engine::lineage_probe_fixture::ProbeAppendPermitIssuer`——它是
 * `sp::engine::LineageProbeAppendPermitForTest` 的私有构造函数的唯一友元。签发器只接受
 * **端点 + 单一 caller 凭据**输入（绝不接受外部拼装的 `ProbeExchange` 或“已核验”布尔）：
 *
 * 1. 在**发起网络之前**校验命令非空且 ≤16 KiB、截止在未来且剩余 ≤5s（不做时间相减，直接用比较）；
 * 2. 从**仍存活的** `node.lineageAppendContext()` 派生令牌（本签发器会解引用该指针，owner 必须
 *    在 `mint` 期间保持有效），要求健康 Leader、已播种且配置稳定；角色集规范排序；
 * 3. 冻结命令的拥有型字节副本、owner 指针、令牌与**共享** steady 截止；
 * 4. 对授权名册中的每个成员（**含自身**）各调用一次真实 B2.2 `callProbeFixture`，**始终使用同一个
 *    caller 凭据**（服务端按该 caller 叶证书鉴权；`caller` 必须是名册中的 voter）；
 * 5. 用 `allMembersAffirmed` 汇总；仅当全员肯定且截止仍未过时，才用私有构造返回许可；
 * 6. 任何缺失/否定/未核验/畸形/过期/异常一律 `nullptr`（失败关闭，捕获 `std::exception`）。
 *
 * 探测线只是本地的**cohort 声明**，不是对命令字节的签名；命令绑定来自本进程内的**所有权**，
 * 由 `proposeWithLineageProbeForTest` 消费。不改 CMake/src/config/proto；无明文回退、无磁盘。
 */

#ifdef SP_HAVE_NODE_RPC

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "engine/lineage_activation_probe.h"
#include "engine/lineage_probe_append_fixture.h"
#include "engine/raftnode.h"
#include "lineage_probe_loopback.h"  // 同目录 support 头：避免 support/support 查找

namespace sp {
namespace engine {
namespace lineage_probe_fixture {

namespace append_probe = lineage_activation_probe;

/** @brief 截断窗口上限（与传输夹具一致）；命令字节上限复用源码共享常量。 */
inline constexpr std::chrono::seconds kMaxProbeAppendWindow{5};

/** @brief 一个授权成员的探测端点：仅节点 ID 与回环端口（凭据由签发器统一持有 caller）。 */
struct ProbeAppendMemberEndpoint {
    std::string m_strNodeId;
    std::uint16_t m_u16Port = 0;
};

/**
 * @brief 探测许可签发器：冻结字节/owner/令牌/共享截止，逐成员真实探测，全员肯定才签发。
 *
 * 线程模型：单线程、同步；每次 `mint` 对每个成员恰发一次 `callProbeFixture`，不重试。
 */
class ProbeAppendPermitIssuer {
public:
    /**
     * @param pOwner 注册为许可 owner 的节点指针；**在 mint 期间必须保持有效**（deriveToken 会
     *        解引用它读取实时 append 上下文）。本类不延长其生命周期。
     * @param strClusterId 集群 ID（与各成员服务端一致）。
     * @param strSelfNodeId 自身节点 ID（必须在名册内且为 voter；作为 caller 头）。
     * @param pemCaller 统一的 caller 客户端凭据（根 CA + 链/私钥）；每次探测都用这一份。
     * @param vMembers 每个成员的端点（必须覆盖**全部** voters+learners，含自身）。
     */
    ProbeAppendPermitIssuer(const RaftNode *pOwner, std::string strClusterId,
                            std::string strSelfNodeId, ProbeTlsPem pemCaller,
                            std::vector<ProbeAppendMemberEndpoint> vMembers)
        : m_pOwner(pOwner),
          m_strClusterId(std::move(strClusterId)),
          m_strSelfNodeId(std::move(strSelfNodeId)),
          m_pemCaller(std::move(pemCaller)),
          m_vMembers(std::move(vMembers)) {}

    /**
     * @brief 为 `strCommand` 签发许可；失败返回 nullptr（不抛异常）。
     * @param strCommand 命令的冻结字节（复制进许可）。
     * @param tpDeadlineNow 共享 steady 截止（须未来且剩余 ≤5s）。
     */
    std::unique_ptr<LineageProbeAppendPermitForTest> mint(std::string_view strCommand,
                                                          std::chrono::steady_clock::time_point
                                                              tpDeadlineNow) const {
        try {
            return mintImpl(strCommand, tpDeadlineNow);
        } catch (const std::exception &) {
            return nullptr;  // 任何异常（含上下文/编码/网络库）一律失败关闭。
        } catch (...) {
            return nullptr;
        }
    }

private:
    std::unique_ptr<LineageProbeAppendPermitForTest> mintImpl(
        std::string_view strCommand, std::chrono::steady_clock::time_point tpDeadlineNow) const {
        if (m_pOwner == nullptr) return nullptr;
        // 命令字节上限（先于复制与任何网络）。
        if (strCommand.empty() ||
            strCommand.size() > sp::engine::kMaxLineageProbeFixtureCommandBytes) {
            return nullptr;
        }
        // 截止窗口：未来且 <= now+5s（直接比较，不做时间相减）。
        const auto tpNow = std::chrono::steady_clock::now();
        if (!(tpDeadlineNow > tpNow) || tpDeadlineNow > tpNow + kMaxProbeAppendWindow) {
            return nullptr;
        }
        // 冻结命令字节（拥有型副本），先于网络。
        std::string strFrozenCommand(strCommand);
        // 令牌来自实时 append 上下文（解引用 owner），仅健康 Leader + 已播种稳定配置可用。
        const RaftNode::LineageAppendContext ctx = m_pOwner->lineageAppendContext();
        if (!ctx.m_bIsLeader || !ctx.m_confCommitted.m_bSeeded ||
            ctx.m_u64ConfPendingIndex != 0 || ctx.m_bSnapshotInstallPending) {
            return nullptr;
        }
        append_probe::ProbeToken token = tokenFromContext(ctx);
        if (!append_probe::detail::isUsableToken(token)) return nullptr;
        // caller 必须是名册内的 voter（传输侧亦会复核）。
        if (std::find(token.m_vVoters.begin(), token.m_vVoters.end(), m_strSelfNodeId) ==
            token.m_vVoters.end()) {
            return nullptr;
        }
        // 名册必须恰好等于令牌名册，且每个成员都有端点。
        std::vector<std::string> vRoster;
        if (!append_probe::detail::participantRoster(token, &vRoster)) return nullptr;
        if (!coversRosterExactly(vRoster)) return nullptr;

        // 逐成员（含自身）恰一次真实探测：始终使用同一 caller 凭据，期望节点逐个变化。
        std::vector<append_probe::ProbeExchange> vExchanges;
        vExchanges.reserve(vRoster.size());
        for (const std::string &strMember : vRoster) {
            const ProbeAppendMemberEndpoint *pMember = findMember(strMember);
            if (pMember == nullptr || pMember->m_u16Port == 0) return nullptr;
            const ProbeCallResult result =
                callProbeFixture(pMember->m_u16Port, m_pemCaller, m_strClusterId, m_strSelfNodeId,
                                 strMember, token, tpDeadlineNow);
            if (result.m_eStatus != grpc::StatusCode::OK) return nullptr;
            vExchanges.push_back(result.m_exchange);
        }
        if (!append_probe::allMembersAffirmed(token, vExchanges)) return nullptr;
        if (!(std::chrono::steady_clock::now() < tpDeadlineNow)) return nullptr;
        // 私有构造（友元可访问）：把冻结字节/owner/令牌/共享截止固化进许可。
        return std::unique_ptr<LineageProbeAppendPermitForTest>(
            new LineageProbeAppendPermitForTest(m_pOwner, std::move(strFrozenCommand),
                                                std::move(token), tpDeadlineNow));
    }

    static append_probe::ProbeToken tokenFromContext(const RaftNode::LineageAppendContext &ctx) {
        append_probe::ProbeToken token;
        token.m_u64LeaderTerm = ctx.m_u64Term;
        token.m_u64LeaderEpoch = ctx.m_u64LeaderEpoch;
        token.m_u64ConfIndex = ctx.m_confCommitted.m_u64ConfIndex;
        token.m_vVoters = ctx.m_confCommitted.m_vVoters;
        token.m_vLearners = ctx.m_confCommitted.m_vLearners;
        std::sort(token.m_vVoters.begin(), token.m_vVoters.end());
        std::sort(token.m_vLearners.begin(), token.m_vLearners.end());
        return token;
    }

    const ProbeAppendMemberEndpoint *findMember(const std::string &strMember) const {
        for (const ProbeAppendMemberEndpoint &endpoint : m_vMembers) {
            if (endpoint.m_strNodeId == strMember) return &endpoint;
        }
        return nullptr;
    }

    bool coversRosterExactly(const std::vector<std::string> &vRoster) const {
        if (m_vMembers.size() != vRoster.size()) return false;
        for (const std::string &strMember : vRoster) {
            std::size_t nFound = 0;
            for (const ProbeAppendMemberEndpoint &endpoint : m_vMembers) {
                if (endpoint.m_strNodeId == strMember) ++nFound;
            }
            if (nFound != 1) return false;
        }
        return true;
    }

    const RaftNode *m_pOwner = nullptr;
    std::string m_strClusterId;
    std::string m_strSelfNodeId;
    ProbeTlsPem m_pemCaller;
    std::vector<ProbeAppendMemberEndpoint> m_vMembers;
};

}  // namespace lineage_probe_fixture
}  // namespace engine
}  // namespace sp

#endif  // SP_HAVE_NODE_RPC
