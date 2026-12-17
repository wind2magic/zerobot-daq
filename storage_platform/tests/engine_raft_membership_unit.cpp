// Raft 成员变更、单步变更与驱逐窗口（引擎单测，P0-6 按域拆分，纯机械搬移）。
// 测试函数体逐字未改；共享 fixture 见 tests/support/（offline_fixtures 依次包含
// support 与 fixtures）。
#include "support/engine_unit_offline_fixtures.h"
#include "support/engine_unit_entrypoints.h"
#include "engine/lineage_activation_probe.h"

#ifdef SP_HAVE_NODE_RPC
#include "engine/lineage_probe_append_fixture.h"
#include "support/lineage_probe_append_test_fixture.h"
#include "support/lineage_probe_loopback.h"
#include "support/lineage_probe_test_certs.h"

#include <atomic>
#include <mutex>
#endif

#include <csignal>
#include <sys/wait.h>


// 读取流程必须绑定同一次领导身份。在"(a) 本任期提交检查通过"与"最终
// quorum 确认轮"之间的窗口（真实并发下另一线程可能在此推进任期）制造退位/重选，
// 本次读取必须失败——绝不能跨过身份变化继续成功（那会把旧任期的提交边界当成新任期
// 已获知）。用测试缝精确落在该窗口（生产该缝为空）。
// 判别性：撤销"(a) 之后的重检身份"后，readIndex() 会在已退位的情况下仍返回 true。
// P3-1 W3：单步成员变更——learner 不计数、promote、并发拒绝、移除自身后 step-down、
// 重启以持久化 conf 为准。判别性：把 majority 改回“全部复制目标”或去掉 step-down，
// 下面对应断言失败。
// P3-1 W0：单节点变更的前提必须被**强制**，不能只写在文档里。
// 安全性论证（任意旧多数派与任意新多数派必相交）只在 |Δ|=1 时成立：一次改两台、
// 或同集合内一增一删，都会让两个不相交的多数派可能同时成立（分裂脑可达）。
// 判别性：去掉 raftnode 里的单节点校验后，下面三条断言全部失败。
void testRaftMembershipRejectsCompoundChange(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-membership-compound";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
    {
        RaftLog log(config, "node-1");
        log.open();
        check(log.seedConfState({"node-1", "node-2", "node-3"}),
              "复合变更：预置三投票成员配置");
        log.close();
    }
    ControlledTransport transport;
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  []() { return std::string(); },
                  [](const std::string &) { return true; });
    node.start();
    for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.isLeader(), "复合变更：三节点选出 Leader");
    check(node.voters().size() == 3, "复合变更：初始投票集为三节点");

    // 一次加两台：|Δvoters|=2。
    std::string strErrAdd2;
    const auto optAdd2 = node.proposeMembership(
        {"node-1", "node-2", "node-3", "node-4", "node-5"}, {}, strErrAdd2);
    check(!optAdd2.has_value() && strErrAdd2 == "membership_change_not_single_node",
          "复合变更：一次加入两台投票成员被拒");

    // 换位：加一台且减一台，同集合内既增又删（|Δvoters|=2）。
    std::string strErrSwap;
    const auto optSwap =
        node.proposeMembership({"node-1", "node-2", "node-4"}, {}, strErrSwap);
    check(!optSwap.has_value() && strErrSwap == "membership_change_not_single_node",
          "复合变更：同一集合内一增一删（换位）被拒");

    // 一次减两台：|Δvoters|=2。
    std::string strErrRemove2;
    const auto optRemove2 = node.proposeMembership({"node-1"}, {}, strErrRemove2);
    check(!optRemove2.has_value() && strErrRemove2 == "membership_change_not_single_node",
          "复合变更：一次移除两台投票成员被拒");

    // 对照：单台移除仍是合法变更（不被结构校验拦住）。
    std::string strErrSingle;
    check(node.proposeMembership({"node-1", "node-2"}, {}, strErrSingle).has_value(),
          "复合变更：单台移除仍被放行");
    node.stop();
}

void testRaftMembershipChange(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-membership";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2"};

    ControlledTransport transport;
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  []() { return std::string(); },
                  [](const std::string &) { return true; });
    node.setPeers({"node-1"});
    node.start();
    for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.isLeader(), "成员变更：两节点选出 Leader");

    const auto waitConf = [&](const auto &fnPred) {
        for (int nWaited = 0; nWaited < 6000; nWaited += 20) {
            if (fnPred()) return true;
            node.tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return fnPred();
    };

    std::string strError;
    // 断言消息里的 strError 必须在调用之后再读：函数实参求值顺序未指定，写成
    // check(call(...).has_value(), "错误:" + strError) 会在调用前拼接、永远读到空串。
    const auto optAddLearner = node.proposeMembership({"node-1", "node-2"}, {"node-3"}, strError);
    check(optAddLearner.has_value(), "成员变更：加入 learner 追加成功（错误: " + strError + "）");
    check(waitConf([&] { return node.committedConf().m_vLearners.size() == 1; }),
          "成员变更：learner 配置提交");
    check(node.voters().size() == 2 && node.learners().size() == 1 &&
              node.learners()[0] == "node-3",
          "成员变更：learner 不影响投票集");

    // promote 的前置门控：新增投票成员必须已追平**已提交边界**
    // （proposeMembership 对未追平的新 voter 返回 membership_learner_not_caught_up）。
    // 慢机器/CPU 争用下 learner 的复制可能落后，先等它追平再 promote，否则会把
    // 复制时序当成成员变更缺陷（2026-10-21 在 ctest 并发负载下实测偶发）。
    check(waitConf([&] {
              return node.matchIndexForTest("node-3") >=
                     node.committedConf().m_u64CommittedIndex;
          }),
          "成员变更：promote 前 learner 已追平已提交边界");
    const auto optPromote = node.proposeMembership({"node-1", "node-2", "node-3"}, {}, strError);
    check(optPromote.has_value(), "成员变更：promote learner 追加成功（错误: " + strError + "）");
    check(waitConf([&] { return node.committedConf().m_vVoters.size() == 3; }),
          "成员变更：promote 后投票集为三节点");
    check(node.committedConf().m_vLearners.empty(), "成员变更：promote 后 learner 集为空");

    // 并发：阻断两个投票 peer 的应答，使第一条配置条目停留在未提交；第二条必须被拒。
    transport.setDropPeers({"node-2", "node-3"});
    const auto optAddLearner4 =
        node.proposeMembership({"node-1", "node-2", "node-3"}, {"node-4"}, strError);
    check(optAddLearner4.has_value(),
          "成员变更：未提交窗口内第一条变更可追加（错误: " + strError + "）");
    std::string strError2;
    check(!node.proposeMembership({"node-1", "node-2"}, {}, strError2).has_value() &&
              strError2 == "membership_change_in_flight",
          "成员变更：未提交期间第二条变更被拒");
    transport.clearDropPeers();
    check(waitConf([&] { return node.committedConf().m_vLearners.size() == 1; }),
          "成员变更：恢复应答后配置条目提交");
    check(node.learners().size() == 1 && node.learners()[0] == "node-4",
          "成员变更：新 learner 已生效");

    // 移除 node-3，保留 learner node-4。
    check(node.proposeMembership({"node-1", "node-2"}, {"node-4"}, strError).has_value(),
          "成员变更：移除一个投票节点追加成功");
    check(waitConf([&] { return node.committedConf().m_vVoters.size() == 2; }),
          "成员变更：移除后投票集为两节点");

    // 移除 Leader 自身（node-1）：新投票集只有 node-2；提交后必须退位且 isMember=false。
    check(node.proposeMembership({"node-2"}, {"node-4"}, strError).has_value(),
          "成员变更：移除自身追加成功");
    check(waitConf([&] {
              const RaftConfState c = node.committedConf();
              return c.m_vVoters.size() == 1 && c.m_vVoters[0] == "node-2";
          }),
          "成员变更：移除自身后配置提交");
    check(!node.isMember(), "成员变更：被移除节点不再是成员");
    check(!node.isLeader(), "成员变更：被移除的 Leader 已退位");
    node.stop();

    // 重启：以持久化 conf 为准（voters={node-2}，learners={node-4}）。
    RaftLog log(config, "node-1");
    log.openReadOnly();
    const RaftConfState conf = log.confState();
    check(conf.m_bSeeded && conf.m_vVoters.size() == 1 && conf.m_vVoters[0] == "node-2",
          "成员变更：重启后投票集以持久化 conf 为准");
    check(conf.m_vLearners.size() == 1 && conf.m_vLearners[0] == "node-4",
          "成员变更：重启后 learner 集以持久化 conf 为准");
    check(conf.m_u64ConfIndex > 0 && conf.m_u64CommittedIndex == conf.m_u64ConfIndex,
          "成员变更：conf_index/committed_index 自洽");
    log.close();
}

// 旧内联快照 → 成员提升已提交 → 未生成新快照即重启：快照携带的历史配置不得回退
// 已提交的投票集。重启后保留提升后的 voters/learners，并能接受该新 Leader 的合法复制。
// 判别性：撤销“快照配置基线 + 保留配置后缀重建”后，重启会把 voters 回退到快照时的两节点、
// node-3 重新变成 learner，随后 node-3 的 AppendEntries 被 isVoter 拒绝。
void testRaftRestartKeepsNewerCommittedConfAfterInlineSnapshot(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-snapshot-conf-restart";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2"};
    config.m_u64SnapshotThreshold = 1;
    config.m_u64SnapshotMinIntervalMs = 0;

    ControlledTransport transport;
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  []() { return std::string(R"({"format":2,"data":{}})"); },
                  [](const std::string &) { return true; });
    node.start();
    for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.isLeader(), "快照后成员重启：两节点选出 Leader");
    (void)node.propose("{\"op\":\"test\"}");
    for (int nWaited = 0; nWaited < 6000 && node.appliedIndex() == 0; nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.appliedIndex() > 0, "快照后成员重启：已有已应用条目");
    check(node.maybeSnapshot(), "快照后成员重启：在成员变更前生成旧内联快照");
    const uint64_t u64SnapshotIndex = node.snapshotIndexForTest();
    check(u64SnapshotIndex > 0, "快照后成员重启：快照边界已推进");

    const auto waitConf = [&](const auto &fnPred) {
        for (int nWaited = 0; nWaited < 6000; nWaited += 20) {
            if (fnPred()) return true;
            node.tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return fnPred();
    };
    std::string strError;
    check(node.proposeMembership({"node-1", "node-2"}, {"node-3"}, strError).has_value(),
          "快照后成员重启：加入 learner node-3（错误: " + strError + "）");
    check(waitConf([&] { return node.committedConf().m_vLearners.size() == 1; }),
          "快照后成员重启：learner 配置已提交");
    check(waitConf([&] {
              return node.matchIndexForTest("node-3") >=
                     node.committedConf().m_u64CommittedIndex;
          }),
          "快照后成员重启：promote 前 learner 已追平");
    check(node.proposeMembership({"node-1", "node-2", "node-3"}, {}, strError).has_value(),
          "快照后成员重启：提升 node-3 为投票者");
    check(waitConf([&] { return node.committedConf().m_vVoters.size() == 3; }),
          "快照后成员重启：提升后的配置已提交");
    const RaftConfState confBeforeRestart = node.committedConf();
    check(confBeforeRestart.m_u64ConfIndex > u64SnapshotIndex,
          "快照后成员重启：已提交配置索引晚于旧快照边界");
    node.stop();

    // 重启：旧快照仍携带 {node-1,node-2}+learner 之前的配置；持久化 conf 才是权威。
    RaftNode recovered(config, "node-1", nullptr,
                       [](uint64_t, const std::string &) { return std::string("{}"); },
                       []() { return std::string(R"({"format":2,"data":{}})"); },
                       [](const std::string &) { return true; });
    recovered.start();
    const RaftConfState confRecovered = recovered.committedConf();
    check(confRecovered.m_u64ConfIndex == confBeforeRestart.m_u64ConfIndex &&
              confRecovered.m_u64CommittedIndex == confBeforeRestart.m_u64CommittedIndex,
          "快照后成员重启：重启保留更新的已提交配置索引");
    check(confRecovered.m_vVoters ==
              std::vector<std::string>({"node-1", "node-2", "node-3"}),
          "快照后成员重启：重启后投票集不回退到旧快照");
    check(confRecovered.m_vLearners.empty(),
          "快照后成员重启：重启后 node-3 不再是 learner");
    check(recovered.snapshotIndexForTest() == u64SnapshotIndex,
          "快照后成员重启：重启未形成新快照");
    // 合法新 Leader（node-3）的复制必须被接受；旧投票集下 node-3 仍是 learner，会被拒绝。
    AppendEntriesArgs args;
    args.m_u64Term = recovered.currentTerm() + 1;
    args.m_strLeaderId = "node-3";
    args.m_u64PrevLogIndex = recovered.lastLogIndexForTest();
    args.m_u64PrevLogTerm = recovered.lastLogTermForTest();
    args.m_u64LeaderCommit = recovered.lastLogIndexForTest();
    const auto optReply = recovered.handleAppendEntries(args);
    check(optReply.has_value() && optReply->m_bSuccess,
          "快照后成员重启：接受提升后新 Leader 的合法 AppendEntries");
    recovered.stop();
    {
        RaftLog log(config, "node-1");
        log.openReadOnly();
        const RaftConfState confOnDisk = log.confState();
        check(confOnDisk.m_u64ConfIndex == confBeforeRestart.m_u64ConfIndex &&
                  confOnDisk.m_vVoters == confBeforeRestart.m_vVoters,
              "快照后成员重启：磁盘 conf 未被旧快照配置覆盖");
        log.close();
    }
}

// P3-1 W3（A12）：learner 未追平不得升票。promote 之前必须以 Leader 侧可观测的
// matchIndex 证明目标已复制到"已提交配置的索引"；未达时拒绝且不改配置。
// 判别性：去掉 proposeMembership 的追平检查后，本用例的"未追平 promote 被拒"断言失败
//（基线实测：返回成功并追加了配置条目）。
void testRaftMembershipPromoteRequiresCatchUp(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-membership-catchup";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2"};

    ControlledTransport transport;
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  []() { return std::string(); },
                  [](const std::string &) { return true; });
    node.setPeers({"node-1"});
    node.start();
    for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.isLeader(), "追平校验：两节点选出 Leader");

    const auto waitConf = [&](const auto &fnPred) {
        for (int nWaited = 0; nWaited < 6000; nWaited += 20) {
            if (fnPred()) {
                return true;
            }
            node.tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return fnPred();
    };

    // 加入 learner node-3，同时暂停向它的复制：learner 不参与多数派，配置仍可提交。
    transport.setDropPeers({"node-3"});
    std::string strError;
    check(node.proposeMembership({"node-1", "node-2"}, {"node-3"}, strError).has_value(),
          "追平校验：加入 learner（暂停复制）追加成功");
    check(waitConf([&] { return node.committedConf().m_vLearners.size() == 1; }),
          "追平校验：learner 配置提交");
    const RaftConfState confCommitted = node.committedConf();
    check(confCommitted.m_u64CommittedIndex > 0,
          "追平校验：已提交配置索引可观测（>0）");
    check(node.matchIndexForTest("node-3") < confCommitted.m_u64CommittedIndex,
          "追平校验：暂停复制时 learner 的 matchIndex 未达已提交配置索引");

    // A12 核心：未追平的 learner 不得升票；错误码形状与既有 membership_* 一致。
    std::string strNotCaughtUp;
    check(!node.proposeMembership({"node-1", "node-2", "node-3"}, {}, strNotCaughtUp)
                  .has_value() &&
              strNotCaughtUp == "membership_learner_not_caught_up",
          "追平校验：未追平的 learner 不得升票（membership_learner_not_caught_up）");
    check(node.voters().size() == 2 && node.learners().size() == 1 &&
              node.committedConf().m_vVoters.size() == 2,
          "追平校验：被拒的 promote 不改变生效/已提交配置");

    // 恢复复制：Leader 侧 matchIndex 追到已提交配置索引（>= 判据的另一侧）。
    transport.clearDropPeers();
    bool bCaughtUp = false;
    for (int nWaited = 0; nWaited < 6000; nWaited += 20) {
        if (node.matchIndexForTest("node-3") >= confCommitted.m_u64CommittedIndex) {
            bCaughtUp = true;
            break;
        }
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(bCaughtUp, "追平校验：恢复复制后 learner 追平已提交配置索引");
    check(node.matchIndexForTest("node-3") == confCommitted.m_u64CommittedIndex,
          "追平校验：追平边界恰为已提交配置索引（相等即通过）");
    check(node.proposeMembership({"node-1", "node-2", "node-3"}, {}, strError).has_value(),
          "追平校验：已追平的 learner 可以升票");
    check(waitConf([&] { return node.committedConf().m_vVoters.size() == 3; }),
          "追平校验：promote 后投票集为三节点");
    node.stop();
}

// P3-1 W3（A14）：成员变更要求**全体投票成员**明确上报 cv>=4（不是多数派、也不按基线
// 放行）。1 个 voter 只上报 3 时变更必须在追加条目前被拒。
// 判别性：删掉 changeMembership 的全员版本门控后，本用例退化为 not_leader，
// "cluster_version_too_old" 断言失败；把门控改成多数派放行时，1 票旧的场景会被放行，
// 同样失败。
void testMembershipChangeRequiresAllVotersNewVersion(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathGate = pathRoot / "membership-cv-gate";
    fs::remove_all(pathGate);
    sp::Config config = makeEngineConfig(pathGate);
    config.m_strNodeId = "node-1";
    // 预置 conf_state 为两投票成员（node-1 + node-2），但引擎按**单节点**配置启动：
    // 本用例只测变更入口的**版本门控**（在 proposeMembership 之前），不依赖 Raft
    // quorum；这样同一用例在无 gRPC 的构建里也能跑（多节点配置在无 RPC 构建会被拒绝
    // 启动）。启动后投票集来自持久化 conf，而不是 CLUSTER_NODES。
    {
        RaftLog log(config, "node-1");
        log.open();
        check(log.seedConfState({"node-1", "node-2"}),
              "成员版本门控：预置两投票成员配置");
        log.close();
    }
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "成员版本门控：引擎启动");

    // node-2 只上报 3：门控是"全体"，不是多数派。
    setPeerCommandVersionForTest(engine, "node-2", cmd::kBlobGcCommandVersion);
    std::string strError;
    check(!engine.changeMembership({"node-1", "node-2"}, {"node-3"}, strError).has_value() &&
              strError == "cluster_version_too_old",
          "成员版本门控：1 个 voter 只上报 cv=3 时拒绝（cluster_version_too_old）");

    // node-2 上报 cv=4：门控放行，随后才因"本节点不是 Leader"被拒——两个错误码不同，
    // 证明上一条拒绝确实来自版本门控而不是 Leadership/多数派。
    setPeerCommandVersionForTest(engine, "node-2", cmd::kCurrentCommandVersion);
    std::string strErrorPassed;
    check(!engine.changeMembership({"node-1", "node-2"}, {"node-3"}, strErrorPassed)
                  .has_value() &&
              strErrorPassed == "not_leader",
          "成员版本门控：全员 cv>=4 时通过门控（被拒原因变为 not_leader）");
    engine.stop();

    // 两次调用都不得追加配置条目：停机后只读检查日志为空（种子配置不写日志条目）。
    RaftLog log(config, "node-1");
    log.openReadOnly();
    check(log.lastIndex() == 0,
          "成员版本门控：被门控拒绝的变更不追加配置条目（lastIndex=0）");
    check(log.confState().m_u64ConfIndex == 0,
          "成员版本门控：被门控拒绝的变更不改变 conf_state");
    log.close();
}

// 移除一台**已下线**的投票成员：它不在目标集里，版本门控不得再要求它上报 cv>=4。
// 否则缩容与坏机替换永远无法提交——离线队列会对一个不可能满足的前置条件无限重试。
// 与相邻用例同构（单节点启动 + 预置两投票成员 conf），不依赖 gRPC quorum。
void testMembershipRemoveOfflineVoterPassesVersionGate(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathGate = pathRoot / "membership-remove-offline";
    fs::remove_all(pathGate);
    sp::Config config = makeEngineConfig(pathGate);
    config.m_strNodeId = "node-1";
    {
        RaftLog log(config, "node-1");
        log.open();
        check(log.seedConfState({"node-1", "node-2"}),
              "移除离线成员：预置两投票成员配置");
        log.close();
    }
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "移除离线成员：引擎启动");

    // node-2 一次也不上报（模拟已下线）。目标集仍含它 → 门控按设计拒绝。
    std::string strErrorKept;
    check(!engine.changeMembership({"node-1", "node-2"}, {}, strErrorKept).has_value() &&
              strErrorKept == "cluster_version_too_old",
          "移除离线成员：目标集仍含未上报的 node-2 时被门控拒绝");

    // 目标集要去掉它 → 不再要求它上报，门控放行；随后才因非 Leader 被拒。
    std::string strErrorRemoved;
    check(!engine.changeMembership({"node-1"}, {}, strErrorRemoved).has_value() &&
              strErrorRemoved == "not_leader",
          "移除离线成员：目标集去掉它后门控放行（被拒原因变为 not_leader）");
    engine.stop();
}

// P3-1 W3（A17）：导出快照携带的配置必须满足 conf_index <= snapshotIndex，且与
// conf_state 的 committed_index 相符；日志中**未提交**的配置条目不得出现在快照里。
// 判别性：把导出改回携带 m_confActive 并去掉"conf_index <= 边界"判定后，"未提交
// learner node-4 不出现在快照"与"conf_index <= snapshotIndex"断言失败。
void testMembershipSnapshotConfBoundaryInvariant(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-conf-snapshot-boundary";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2"};
    config.m_u64SnapshotThreshold = 1;      // 已应用索引 >= 1 即可造出快照
    config.m_u64SnapshotMinIntervalMs = 0;  // 去掉最小间隔，测试里立即可快照

    ControlledTransport transport;
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  []() { return std::string("{\"data\":{\"meta\":{\"k\":\"v\"}}}"); },
                  [](const std::string &) { return true; });
    node.setPeers({"node-1"});
    node.start();
    for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.isLeader(), "快照 conf 边界：两节点选出 Leader");

    // 第一条配置（加入 learner node-3）提交：conf_state 持久化 conf_index>0。
    std::string strError;
    check(node.proposeMembership({"node-1", "node-2"}, {"node-3"}, strError).has_value(),
          "快照 conf 边界：加入 learner 追加成功");
    for (int nWaited = 0; nWaited < 6000 && node.committedConf().m_vLearners.empty();
         nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.committedConf().m_vLearners.size() == 1,
          "快照 conf 边界：learner 配置已提交");
    const RaftConfState confCommitted = node.committedConf();

    // 第二条配置（再加 learner node-4）在 node-2 不应答时无法提交：它只存在于日志
    // （active 配置已切换），绝不能进入快照。
    transport.setDropPeers({"node-2"});
    check(node.proposeMembership({"node-1", "node-2"}, {"node-3", "node-4"}, strError)
              .has_value(),
          "快照 conf 边界：未提交的配置条目已追加");
    check(node.learners().size() == 2 && node.committedConf().m_vLearners.size() == 1,
          "快照 conf 边界：未提交配置只改变生效视图、不改已提交视图");

    // 导出快照（边界 = 已应用索引 >= 已提交配置索引）。
    // 先等已提交配置被**应用**：提交与应用是两件事（apply 在锁外、由 tick/复制
    // 应答推进），CPU 争用下 apply 可能落后于提交，此时 maybeSnapshot 会因
    // "已应用索引 < 阈值" 返回 false（2026-10-21 压测下实测偶发）。
    for (int nWaited = 0; nWaited < 1000 &&
                           node.appliedIndex() < node.committedConf().m_u64CommittedIndex;
         nWaited += 10) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(node.appliedIndex() >= node.committedConf().m_u64CommittedIndex,
          "快照 conf 边界：已提交配置已应用到状态机");
    check(node.maybeSnapshot(), "快照 conf 边界：导出成功");
    const uint64_t u64SnapshotIndex = node.snapshotIndexForTest();
    check(u64SnapshotIndex > 0, "快照 conf 边界：快照边界已推进");
    node.stop();

    // 停机后只读打开 Raft 库：核对持久化 conf_state 与快照正文携带的 conf。
    RaftLog log(config, "node-1");
    log.openReadOnly();
    const RaftConfState confOnDisk = log.confState();
    check(confOnDisk.m_u64ConfIndex == confCommitted.m_u64ConfIndex &&
              confOnDisk.m_u64CommittedIndex == confCommitted.m_u64CommittedIndex,
          "快照 conf 边界：未提交配置不改变持久化 conf_state");
    const auto optBody = log.loadSnapshot();
    check(optBody.has_value(), "快照 conf 边界：快照正文可读回");
    if (optBody.has_value()) {
        const sp::Json jsBody = sp::parseJsonStrict(*optBody, "snapshot body");
        check(jsBody.contains("membership_conf"), "快照 conf 边界：快照携带成员配置");
        if (jsBody.contains("membership_conf")) {
            RaftConfState confInSnapshot;
            std::string strConfError;
            check(parseConfStateJson(sp::canonicalJson(jsBody.at("membership_conf")),
                                     &confInSnapshot, &strConfError),
                  "快照 conf 边界：携带的配置形状合法");
            check(confInSnapshot.m_u64ConfIndex <= log.snapshotIndex(),
                  "快照 conf 边界：conf_index <= snapshotIndex");
            check(confInSnapshot.m_u64ConfIndex == confCommitted.m_u64ConfIndex &&
                      confInSnapshot.m_u64CommittedIndex == confCommitted.m_u64CommittedIndex,
                  "快照 conf 边界：携带的是已提交配置（与 conf_state 相符）");
            check(confInSnapshot.m_vLearners.size() == 1 &&
                      confInSnapshot.m_vLearners[0] == "node-3",
                  "快照 conf 边界：未提交的 learner node-4 不出现在快照中");
        }
    }
    log.close();
}

// 判别性：
//  - 把收尾复制整段禁用后，(a)「窗口内发送携带配置条目的 AppendEntries」计数为 0、
//    (b) delivered 不增长，两条断言失败；
//  - 去掉窗口到期判定后，(c) 的 expired +1 与"到期后停止发送"失败。
void testRaftEvictionWindow(const fs::path &pathRoot) {
    using namespace sp::engine;
    // (a)(b)：四投票成员集群移除 node-4。先丢弃它的应答——配置条目留在窗口里被反复
    // 补发，用例因此能观察到"窗口内继续发送"；再放开应答，确认 ACK 后移出集合
    // （delivered +1）且不再发送。窗口取默认值（30 s），本例远早于到期。
    {
        const fs::path pathNode = pathRoot / "raft-eviction-delivered";
        fs::remove_all(pathNode);
        sp::Config config = makeEngineConfig(pathNode);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1", "node-2", "node-3", "node-4"};
        ControlledTransport transport;
        RaftNode node(config, "node-1", &transport,
                      [](uint64_t, const std::string &) { return std::string("{}"); },
                      []() { return std::string(); }, [](const std::string &) { return true; });
        node.start();
        for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
            node.tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        check(node.isLeader(), "驱逐窗口：四节点选出 Leader");
        check(node.evictionWindowMsForTest() == 30000,
              "驱逐窗口：默认窗口 30 s（可经 SP_RAFT_EVICTION_WINDOW_MS 覆盖）");
        const int64_t nDeliveredBefore =
            evictionMetricCounter("sp_raft_eviction_window_delivered_total");
        const int64_t nExpiredBefore =
            evictionMetricCounter("sp_raft_eviction_window_expired_total");
        transport.setDropPeers({"node-4"});
        std::string strError;
        check(node.proposeMembership({"node-1", "node-2", "node-3"}, {}, strError).has_value(),
              "驱逐窗口：移除一个投票成员追加成功");
        for (int nWaited = 0; nWaited < 6000 && node.committedConf().m_vVoters.size() != 3;
             nWaited += 20) {
            node.tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        check(node.committedConf().m_vVoters.size() == 3, "驱逐窗口：移除配置已提交");
        check(node.voters().size() == 3 && !node.isVoter("node-4"),
              "驱逐窗口：投票集仍是已提交配置（被移除者不再计票）");
        check(node.evictionPendingForTest("node-4"),
              "驱逐窗口：提交后记录待送达集合（node-4 @ conf_index）");
        const uint64_t u64ConfIndex = node.committedConf().m_u64ConfIndex;
        size_t nConfAppends = 0;
        for (int nTicks = 0; nTicks < 100 && nConfAppends == 0; ++nTicks) {
            node.tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            nConfAppends = countConfAppendsTo(transport, "node-4", u64ConfIndex);
        }
        check(nConfAppends > 0,
              "驱逐窗口(a)：窗口内继续向被移除节点发送携带配置条目的 AppendEntries");
        // 放开应答：下一次心跳轮收到 ACK 且 matchIndex 覆盖 conf_index → delivered。
        transport.clearDropPeers();
        for (int nTicks = 0;
             nTicks < 200 &&
             evictionMetricCounter("sp_raft_eviction_window_delivered_total") ==
                 nDeliveredBefore;
             ++nTicks) {
            node.tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        check(evictionMetricCounter("sp_raft_eviction_window_delivered_total") ==
                  nDeliveredBefore + 1,
              "驱逐窗口(b)：ACK 且 matchIndex 覆盖 conf_index 后 delivered +1");
        check(evictionMetricCounter("sp_raft_eviction_window_expired_total") == nExpiredBefore,
              "驱逐窗口(b)：送达不误记 expired");
        check(!node.evictionPendingForTest("node-4"),
              "驱逐窗口(b)：送达后移出待送达集合");
        const size_t nAppendsAtAck = countAppendsTo(transport, "node-4");
        for (int nTicks = 0; nTicks < 15; ++nTicks) {
            node.tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        check(countAppendsTo(transport, "node-4") == nAppendsAtAck,
              "驱逐窗口(b)：ACK 后停止发送");
        node.stop();
    }

    // (c)：丢弃 node-4 的应答直到窗口到期 → 放弃（expired +1）、停止发送，且不
    // 影响其余两个投票节点（node-2/node-3）的正常复制。窗口压到 300 ms 只为让到期
    // 在用例时限内可观察；生产默认值不变。
    {
        const fs::path pathNode = pathRoot / "raft-eviction-expired";
        fs::remove_all(pathNode);
        ScopedEnvVar envWindow("SP_RAFT_EVICTION_WINDOW_MS", "300");
        sp::Config config = makeEngineConfig(pathNode);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1", "node-2", "node-3", "node-4"};
        ControlledTransport transport;
        RaftNode node(config, "node-1", &transport,
                      [](uint64_t, const std::string &) { return std::string("{}"); },
                      []() { return std::string(); }, [](const std::string &) { return true; });
        node.start();
        for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
            node.tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        check(node.isLeader(), "驱逐窗口到期：四节点选出 Leader");
        check(node.evictionWindowMsForTest() == 300,
              "驱逐窗口到期：窗口可由 SP_RAFT_EVICTION_WINDOW_MS 覆盖（300 ms）");
        const int64_t nDeliveredBefore =
            evictionMetricCounter("sp_raft_eviction_window_delivered_total");
        const int64_t nExpiredBefore =
            evictionMetricCounter("sp_raft_eviction_window_expired_total");
        transport.setDropPeers({"node-4"});
        std::string strError;
        check(node.proposeMembership({"node-1", "node-2", "node-3"}, {}, strError).has_value(),
              "驱逐窗口到期：移除一个投票成员追加成功");
        for (int nWaited = 0; nWaited < 6000 && node.committedConf().m_vVoters.size() != 3;
             nWaited += 20) {
            node.tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        check(node.committedConf().m_vVoters.size() == 3, "驱逐窗口到期：移除配置已提交");
        check(node.evictionPendingForTest("node-4"),
              "驱逐窗口到期：待送达集合已记录");
        for (int nTicks = 0;
             nTicks < 300 &&
             evictionMetricCounter("sp_raft_eviction_window_expired_total") == nExpiredBefore;
             ++nTicks) {
            node.tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        check(evictionMetricCounter("sp_raft_eviction_window_expired_total") ==
                  nExpiredBefore + 1,
              "驱逐窗口(c)：窗口到期未送达 → expired +1（放弃）");
        check(evictionMetricCounter("sp_raft_eviction_window_delivered_total") ==
                  nDeliveredBefore,
              "驱逐窗口(c)：放弃不误记 delivered");
        check(!node.evictionPendingForTest("node-4"),
              "驱逐窗口(c)：到期后移出待送达集合");
        const size_t nAppendsAtExpiry = countAppendsTo(transport, "node-4");
        for (int nTicks = 0; nTicks < 20; ++nTicks) {
            node.tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        check(countAppendsTo(transport, "node-4") == nAppendsAtExpiry,
              "驱逐窗口(c)：到期后停止发送");
        // 其余两个投票节点不受影响：业务命令仍由 node-2/node-3 确认提交。
        const size_t nAppendsNode2 = countAppendsTo(transport, "node-2");
        const size_t nAppendsNode3 = countAppendsTo(transport, "node-3");
        const auto optProposed = node.propose("{\"op\":\"noop\"}");
        check(optProposed.has_value(), "驱逐窗口(c)：其余节点复制正常（业务命令提交成功）");
        if (optProposed.has_value()) {
            const uint64_t u64Index = optProposed->first;
            // 并行复制：应答在发送线程合并，propose 返回时另一个 peer 可能尚未回包。
            // 按"两个 peer 的 matchIndex 都覆盖提交索引"等待（继续 tick 驱动）。
            for (int nWaited = 0; nWaited < 2000; nWaited += 20) {
                if (node.matchIndexForTest("node-2") >= u64Index &&
                    node.matchIndexForTest("node-3") >= u64Index) {
                    break;
                }
                node.tick();
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            check(node.commitIndex() >= u64Index &&
                      node.matchIndexForTest("node-2") >= u64Index &&
                      node.matchIndexForTest("node-3") >= u64Index,
                  "驱逐窗口(c)：其余两个投票节点的 matchIndex 覆盖提交索引");
        }
        for (int nWaited = 0; nWaited < 2000; nWaited += 20) {
            if (countAppendsTo(transport, "node-2") > nAppendsNode2 &&
                countAppendsTo(transport, "node-3") > nAppendsNode3) {
                break;
            }
            node.tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        check(countAppendsTo(transport, "node-2") > nAppendsNode2 &&
                  countAppendsTo(transport, "node-3") > nAppendsNode3,
              "驱逐窗口(c)：其余两个投票节点仍在正常复制");
        node.stop();
    }
}

// P3-1 W1：成员配置首次启动由 CLUSTER_NODES 播种并持久化；重启后以持久化 conf
// 为权威（不回写环境变量），CLUSTER_NODES 不一致只报漂移，不改变投票集。
// 判别性：若构造时每次都用配置表覆盖 conf，下例的两个断言（重启后 voters 仍为
// 播种值、Membership 仍上报播种成员）立即失败。
void testRaftConfStateSeedAndDrift(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathConf = pathRoot / "conf-state";
    fs::remove_all(pathConf);
    {
        RaftLog log(makeEngineConfig(pathConf), "node-1");
        log.open();
        check(log.seedConfState({"node-1", "node-2"}),
              "成员配置：首次启动由 CLUSTER_NODES 播种并落盘");
        const RaftConfState conf = log.confState();
        check(conf.m_bSeeded && conf.m_u64ConfIndex == 0 && conf.m_vVoters.size() == 2,
              "成员配置：播种后 conf_index=0 且投票集完整");
    }
    {
        RaftLog log(makeEngineConfig(pathConf), "node-1");
        log.open();
        check(log.seedConfState({"node-1"}),
              "成员配置：键已存在时播种不报错");
        const RaftConfState conf = log.confState();
        check(conf.m_vVoters.size() == 2 && conf.m_vVoters[1] == "node-2",
              "成员配置：重启后以持久化 conf 为准，不被 CLUSTER_NODES 覆盖");
    }

    // 漂移场景使用独立数据根：conf 播种为仅 node-1（与 CLUSTER_NODES 的
    // {node-1,node-9} 不一致），投票仍由 conf 驱动，因此仍能选出 Leader。
    // 多节点配置要求节点 RPC 可用（无 gRPC 构建下引擎拒绝以单传输多成员启动）。
    const fs::path pathDrift = pathRoot / "conf-drift";
    fs::remove_all(pathDrift);
    {
        RaftLog log(makeEngineConfig(pathDrift), "node-1");
        log.open();
        check(log.seedConfState({"node-1"}), "成员配置：漂移场景播种单节点 conf");
    }
    if (!nodeRpcAvailable()) {
        check(true, "成员配置：本构建未启用节点 RPC，漂移场景跳过");
        return;
    }
    sp::Config config = makeEngineConfig(pathDrift);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-9"};
    config.m_vNodeEndpoints = {{"node-9", "127.0.0.1:1"}};
    config.m_strNodeRpcAddress = "127.0.0.1";
    config.m_nNodeRpcPort = 0;
    DistributedEngine engine(config);
    check(engine.start(), "成员配置：漂移场景引擎启动");
    waitEngineLeader(engine, "成员配置：漂移场景");
    std::string strLeaderId;
    const std::vector<NodeRecord> vNodes = engine.onMembership(strLeaderId);
    check(vNodes.size() == 1 && vNodes[0].m_strNodeId == "node-1",
          "成员配置：Membership 上报持久化 conf 而非 CLUSTER_NODES");
    check(vNodes[0].m_bVoter && vNodes[0].m_strState == "ACTIVE",
          "成员配置：投票成员状态为 ACTIVE/voter");
    check(sp::Metrics::instance().render().find("sp_membership_drift 1") !=
              std::string::npos,
          "成员配置：CLUSTER_NODES 与 conf 不一致时 sp_membership_drift=1");
    engine.stop();
}

// P3-1 W2：format:3 快照描述符携带已提交成员配置；加载与安装标记都能恢复它，
// 且非法 conf 被拒绝。判别性：把 conf 从描述符 JSON 中删掉后，下面前两项断言失败。
void testMembershipSnapshotCarriesConf(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathConfSnap = pathRoot / "conf-snapshot";
    fs::remove_all(pathConfSnap);
    RaftLog log(makeEngineConfig(pathConfSnap), "node-1");
    log.open();
    check(log.seedConfState({"node-1", "node-2"}), "快照携带 conf：播种成功");

    SnapshotFileDescriptor desc;
    desc.m_strPath = (pathConfSnap / "snapshots" / "fake.snap").string();
    desc.m_u64Bytes = 16;
    desc.m_strSha256 = std::string(64, 'a');
    desc.m_u64Index = 5;
    desc.m_u64Term = 1;
    desc.m_u64CommitIndex = 5;
    desc.m_strConfJson = encodeConfStateJson(log.confState());
    check(log.saveSnapshotFile(desc, true), "快照携带 conf：描述符与安装标记落盘");

    const auto optRecord = log.loadSnapshotFile();
    check(optRecord.has_value(), "快照携带 conf：描述符可读回");
    RaftConfState loadedConf;
    std::string strConfError;
    check(optRecord.has_value() &&
              parseConfStateJson(optRecord->m_desc.m_strConfJson, &loadedConf, &strConfError),
          "快照携带 conf：描述符中的 conf 可解析");
    check(loadedConf.m_vVoters.size() == 2 && loadedConf.m_vVoters[1] == "node-2",
          "快照携带 conf：投票集与播种值一致");

    const auto optMarker = log.pendingSnapshotInstall();
    check(optMarker.has_value() && !optMarker->m_desc.m_strConfJson.empty(),
          "快照携带 conf：安装标记也携带 conf（崩溃重入可采纳）");
    log.close();

    // 非法形状必须拒绝：空 voters、重复项、learner 与 voter 重叠。
    RaftConfState parsed;
    std::string strError;
    check(!parseConfStateJson(R"({"voters":[]})", &parsed, &strError),
          "快照携带 conf：空 voters 被拒绝");
    check(!parseConfStateJson(R"({"voters":["a","a"]})", &parsed, &strError),
          "快照携带 conf：重复 voter 被拒绝");
    check(!parseConfStateJson(
              R"({"voters":["a"],"learners":["a"]})", &parsed, &strError),
          "快照携带 conf：learner 与 voter 重叠被拒绝");
    check(parseConfStateJson(R"({"conf_index":3,"committed_index":3,"voters":["a"]})",
                             &parsed, &strError) &&
              parsed.m_u64ConfIndex == 3,
          "快照携带 conf：合法配置可解析");
}

std::vector<sp::engine::LogEntry> makeMembershipCatchupEntries() {
    using namespace sp::engine;
    std::vector<LogEntry> vEntries;
    for (uint64_t u64Index = 1; u64Index <= 3; ++u64Index) {
        RaftConfState conf;
        conf.m_u64ConfIndex = u64Index;
        conf.m_vVoters = {"node-1", "node-2", "node-3"};
        if (u64Index != 2) {
            conf.m_vLearners = {u64Index == 1 ? "node-4" : "node-5"};
        }
        LogEntry entry;
        entry.m_u64Term = 1;
        entry.m_u64Index = u64Index;
        entry.m_strPayload = sp::dumpJson({{"op", "raft_conf"}, {"cv", 4},
            {"conf", sp::parseJsonStrict(encodeConfStateJson(conf), "conf")}});
        vEntries.push_back(std::move(entry));
    }
    return vEntries;
}

int runMembershipAppendCrashChild(const fs::path &pathRoot) {
    using namespace sp::engine;
    sp::Config config = makeEngineConfig(pathRoot);
    config.m_strNodeId = "node-5";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3", "node-5"};
    RaftNode node(config, "node-5", nullptr,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  [] { return std::string(); }, [](const std::string &) { return true; });
    node.start();
    node.setTestFollowerAfterAppend([] { std::_Exit(73); });
    AppendEntriesArgs args;
    args.m_u64Term = 1;
    args.m_strLeaderId = "node-1";
    args.m_vEntries = makeMembershipCatchupEntries();
    args.m_u64LeaderCommit = 2;
    (void)node.handleAppendEntries(args);
    return 74;  // 未命中同步落盘后的硬退出点，父进程必须判失败。
}

void testMembershipCatchupHardExit(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "membership-append-hard-exit";
    fs::remove_all(pathNode);
    const std::string strRoot = pathNode.string();
    const pid_t nChild = ::fork();
    if (nChild == 0) {
        ::execl("/proc/self/exe", "engine-raft_membership-unit",
                "--membership-append-crash", strRoot.c_str(), static_cast<char *>(nullptr));
        std::_Exit(127);
    }
    check(nChild > 0, "配置硬退出：可启动独立进程");
    if (nChild < 0) return;
    int nStatus = 0;
    pid_t nWaited = 0;
    const auto tpDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (nWaited == 0 && std::chrono::steady_clock::now() < tpDeadline) {
        nWaited = ::waitpid(nChild, &nStatus, WNOHANG);
        if (nWaited < 0 && errno == EINTR) nWaited = 0;
        if (nWaited == 0) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const bool bExited = nWaited == nChild;
    if (!bExited) {
        (void)::kill(nChild, SIGKILL);
        (void)::waitpid(nChild, &nStatus, 0);
    }
    check(bExited && WIFEXITED(nStatus) && WEXITSTATUS(nStatus) == 73,
          "配置硬退出：追加后不运行析构或 stop，命中指定退出码");
    if (!bExited || !WIFEXITED(nStatus) || WEXITSTATUS(nStatus) != 73) return;
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-5";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3", "node-5"};
    {
        RaftLog log(config, "node-5");
        log.openReadOnly();
        check(log.lastIndex() == 3 && log.commitIndex() == 2 &&
                  log.confState().m_u64ConfIndex == 0,
              "配置硬退出：日志和提交边界已持久化，配置尚未收尾");
    }
    RaftNode recovered(config, "node-5", nullptr,
                       [](uint64_t, const std::string &) { return std::string("{}"); },
                       [] { return std::string(); }, [](const std::string &) { return true; });
    bool bRecovered = false;
    try {
        recovered.start();
        bRecovered = true;
    } catch (const std::exception &) {
    }
    check(bRecovered, "配置硬退出：真实进程中断后可以启动");
    if (bRecovered) {
        check(recovered.commitIndex() == 2 && recovered.committedConf().m_u64CommittedIndex == 2 &&
                  recovered.learners() == std::vector<std::string>{"node-5"},
              "配置硬退出：恢复提交前缀和末条 pending");
        AppendEntriesArgs args;
        args.m_u64Term = 1;
        args.m_strLeaderId = "node-1";
        args.m_u64PrevLogIndex = 3;
        args.m_u64PrevLogTerm = 1;
        args.m_u64LeaderCommit = 3;
        const auto optReply = recovered.handleAppendEntries(args);
        check(optReply.has_value() && optReply->m_bSuccess &&
                  recovered.committedConf().m_u64CommittedIndex == 3,
              "配置硬退出：重启后可继续提交 pending 配置");
    }
    recovered.stop();
}

// 新节点可能一次收到多条历史配置：历史已提交前缀必须逐条收尾，不能被
// "只允许一条未提交配置"误判为并发变更；最后一条未提交配置仍不得提前发布。
void testMembershipCatchupMultipleConfigurations(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathBatch = pathRoot / ("membership-batch-" + std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto vConfEntries = makeMembershipCatchupEntries();
    for (const uint64_t u64Commit : {0ULL, 2ULL, 3ULL}) {
        sp::Config config = makeEngineConfig(pathBatch / ("commit-" + std::to_string(u64Commit)));
        config.m_strNodeId = "node-5";
        config.m_vClusterNodes = {"node-1", "node-2", "node-3", "node-5"};
        RaftNode node(config, "node-5", nullptr,
                      [](uint64_t, const std::string &) { return std::string("{}"); },
                      [] { return std::string(); }, [](const std::string &) { return true; });
        node.start();
        AppendEntriesArgs args;
        args.m_u64Term = 1;
        args.m_strLeaderId = "node-1";
        args.m_vEntries = vConfEntries;
        args.m_u64LeaderCommit = u64Commit;
        const auto optReply = node.handleAppendEntries(args);
        check(optReply.has_value() && optReply->m_bSuccess == (u64Commit != 0),
              "配置批量追平：已提交历史可接收，两条未提交配置仍拒绝");
        check(node.commitIndex() == u64Commit &&
                  node.committedConf().m_u64CommittedIndex == u64Commit,
              "配置批量追平：已提交配置与 leaderCommit 一致，不提前发布尾部");
        if (u64Commit == 2) {
            check(node.committedConf().m_vLearners.empty() && node.learners() == std::vector<std::string>{"node-5"},
                  "配置批量追平：未提交尾部仅 active 生效，committed 仍为上一配置");
            const auto optReplay = node.handleAppendEntries(args);
            check(optReplay.has_value() && optReplay->m_bSuccess && node.commitIndex() == 2,
                  "配置批量追平：旧已提交前缀重发不与新 pending 冲突");
            AppendEntriesArgs replacement;
            replacement.m_u64Term = 2;
            replacement.m_strLeaderId = "node-1";
            replacement.m_u64PrevLogIndex = 2;
            replacement.m_u64PrevLogTerm = 1;
            replacement.m_u64LeaderCommit = 2;
            LogEntry overwritten;
            overwritten.m_u64Index = 3;
            overwritten.m_u64Term = 2;
            overwritten.m_strPayload = R"({"op":"noop","cv":1})";
            replacement.m_vEntries = {overwritten};
            node.setTestAppendBeforePersist([] { return false; });
            const auto optFailedReplace = node.handleAppendEntries(replacement);
            check(optFailedReplace.has_value() && !optFailedReplace->m_bSuccess &&
                      node.learners() == std::vector<std::string>{"node-5"} &&
                      node.committedConf().m_u64CommittedIndex == 2,
                  "配置批量追平：冲突追加失败不能提前回滚 active 配置");
            const auto optReplace = node.handleAppendEntries(replacement);
            check(optReplace.has_value() && optReplace->m_bSuccess && node.learners().empty(),
                  "配置批量追平：重复 pending 后截断仍回到上一配置");
            args.m_u64Term = 3;
            args.m_u64PrevLogIndex = 2;
            args.m_u64PrevLogTerm = 1;
            args.m_vEntries = {vConfEntries.back()};
            args.m_vEntries.back().m_u64Term = 3;
            const auto optReadopt = node.handleAppendEntries(args);
            check(optReadopt.has_value() && optReadopt->m_bSuccess && node.commitIndex() == 2,
                  "配置批量追平：截断后可重新接收单条 pending");
            args.m_vEntries.clear();
            args.m_u64PrevLogIndex = 3;
            args.m_u64PrevLogTerm = 3;
            args.m_u64LeaderCommit = 3;
            const auto optHeartbeat = node.handleAppendEntries(args);
            check(optHeartbeat.has_value() && optHeartbeat->m_bSuccess &&
                      node.committedConf().m_u64CommittedIndex == 3,
                  "配置批量追平：后续心跳才提交最后一条配置");
        }
        node.stop();
    }
    // 两条以上未提交配置必须在写入 RaftLog 前拒绝，拒绝后重启也不能
    // 遇到无法恢复的多 pending 配置后缀。
    {
        sp::Config config = makeEngineConfig(pathBatch / "rejected-recovery");
        config.m_strNodeId = "node-5";
        config.m_vClusterNodes = {"node-1", "node-2", "node-3", "node-5"};
        {
            RaftNode node(config, "node-5", nullptr,
                          [](uint64_t, const std::string &) { return std::string("{}"); },
                          [] { return std::string(); }, [](const std::string &) { return true; });
            node.start();
            AppendEntriesArgs args;
            args.m_u64Term = 1;
            args.m_strLeaderId = "node-1";
            args.m_vEntries = vConfEntries;
            const auto optReply = node.handleAppendEntries(args);
            check(optReply.has_value() && !optReply->m_bSuccess,
                  "配置批量拒绝：多条未提交配置返回失败");
            node.stop();
        }
        RaftLog log(config, "node-5");
        log.openReadOnly();
        check(log.lastIndex() == 0 && log.commitIndex() == 0,
              "配置批量拒绝：非法后缀未写入日志");
        log.close();
        RaftNode recovered(config, "node-5", nullptr,
                           [](uint64_t, const std::string &) { return std::string("{}"); },
                           [] { return std::string(); }, [](const std::string &) { return true; });
        bool bRecovered = false;
        try {
            recovered.start();
            bRecovered = true;
        } catch (const std::exception &) {
        }
        check(bRecovered, "配置批量拒绝：拒绝后重启正常");
        recovered.stop();
    }
    // 模拟 append 的同步落盘完成后、配置逐条采纳前进程中断。提交前缀必须
    // 和日志同批持久化，恢复后留下最后一条未提交配置，而不是多条 pending。
    {
        sp::Config config = makeEngineConfig(pathBatch / "append-interrupted");
        config.m_strNodeId = "node-5";
        config.m_vClusterNodes = {"node-1", "node-2", "node-3", "node-5"};
        {
            RaftNode node(config, "node-5", nullptr,
                          [](uint64_t, const std::string &) { return std::string("{}"); },
                          [] { return std::string(); }, [](const std::string &) { return true; });
            node.start();
            node.setTestFollowerAfterAppend([] { throw std::runtime_error("simulated interruption"); });
            AppendEntriesArgs args;
            args.m_u64Term = 1;
            args.m_strLeaderId = "node-1";
            args.m_vEntries = vConfEntries;
            args.m_u64LeaderCommit = 2;
            bool bInterrupted = false;
            try {
                (void)node.handleAppendEntries(args);
            } catch (const std::runtime_error &) {
                bInterrupted = true;
            }
            check(bInterrupted, "配置批量中断：在追加落盘后命中中断点");
            node.stop();
        }
        RaftNode recovered(config, "node-5", nullptr,
                           [](uint64_t, const std::string &) { return std::string("{}"); },
                           [] { return std::string(); }, [](const std::string &) { return true; });
        bool bRecovered = false;
        try {
            recovered.start();
            bRecovered = true;
        } catch (const std::exception &) {
        }
        check(bRecovered, "配置批量中断：追加后重启可恢复");
        if (bRecovered) {
            check(recovered.commitIndex() == 2 &&
                      recovered.committedConf().m_u64CommittedIndex == 2 &&
                      recovered.committedConf().m_vLearners.empty() &&
                      recovered.learners() == std::vector<std::string>{"node-5"},
                  "配置批量中断：已提交前缀和单条 pending 状态一致恢复");
        }
        recovered.stop();
    }
    // commit_index 已落盘而 conf_state 尚未收尾的恢复窗口。
    sp::Config config = makeEngineConfig(pathBatch / "recovery");
    config.m_strNodeId = "node-5";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3", "node-5"};
    {
        RaftLog log(config, "node-5");
        log.open();
        check(log.seedConfState(config.m_vClusterNodes) && log.append(vConfEntries) && log.setCommitIndex(2),
              "配置批量恢复：预置已落盘提交前缀与未提交尾部");
        log.close();
    }
    RaftNode node(config, "node-5", nullptr,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  [] { return std::string(); }, [](const std::string &) { return true; });
    bool bStarted = false;
    try {
        node.start();
        bStarted = true;
    } catch (const std::exception &) {
    }
    check(bStarted, "配置批量恢复：多个已提交历史配置不能阻止启动");
    if (bStarted) {
        check(node.committedConf().m_u64CommittedIndex == 2 &&
                  node.committedConf().m_vLearners.empty() &&
                  node.learners() == std::vector<std::string>{"node-5"},
              "配置批量恢复：提交前缀逐条恢复，尾部仍 pending");
    }
    node.stop();
}

// P3：append 预检——只有精确顶层 cv=13 命令在真实在途成员配置时被拒，且拒绝发生在 Raft
// append 之前；其余命令（含 cv11/cv12 与混合批次中的非 13）照旧追加。
//
// 现场严格照 testRaftMembershipChange：CLUSTER_NODES 播种 {node-1,node-2}（start 会用
// 持久化 conf 覆盖 setPeers，故不再预设单投票集），ControlledTransport 初始可达，选举出
// Leader 后**先** transport.setDropPeers({"node-2"}) 再 proposeMembership 追加 learner；
// 两投票成员的 active 配置要求两者确认，node-2 不应答时该条目必然在途。测试直接驱动
// RaftNode（no-op apply 回调），不经过引擎的 P2 预检，也不启用任何真实生产版本。
namespace p3 {

constexpr uint64_t kTopCv13 = 13;
constexpr const char *kMetricRefusal = "sp_raft_propose_predecessor_conf_in_flight_total";
constexpr const char *kMetricAppendBatches = "sp_raft_propose_append_batches_total";
constexpr const char *kMetricAppendedEntries = "sp_raft_propose_appended_entries_total";

// 无标签计数器当前值：缺失返回 0，非数值返回 -1（由调用方断言失败）。
int64_t counter(const std::string &strName) {
    const std::string strRendered = sp::Metrics::instance().render();
    const std::string strNeedle = strName + " ";
    size_t nAt = std::string::npos;
    if (strRendered.rfind(strNeedle, 0) == 0) {
        nAt = 0;
    } else {
        const size_t nFound = strRendered.find("\n" + strNeedle);
        if (nFound != std::string::npos) nAt = nFound + 1;
    }
    if (nAt == std::string::npos) return 0;
    const size_t nValueAt = nAt + strNeedle.size();
    const size_t nEnd = strRendered.find('\n', nValueAt);
    try {
        return std::stoll(strRendered.substr(
            nValueAt, nEnd == std::string::npos ? nEnd : nEnd - nValueAt));
    } catch (const std::exception &) {
        return -1;
    }
}

// 停节点后只读核对持久化日志：openReadOnly() 返回 void，库不存在或打不开会抛异常，
// 这里把异常收敛成一次 check 失败而不是中断进程。返回 (lastIndex, 指定索引载荷)。
struct DurableLogView {
    bool m_bRead = false;
    uint64_t m_u64LastIndex = 0;
    std::string m_strPayloadAtConfIndex;
    // [confIndex+1, lastIndex] 的完整后缀（索引, 载荷），升序；用于不假设固定偏移。
    std::vector<std::pair<uint64_t, std::string>> m_vSuffixEntries;
};

DurableLogView readDurableLog(const sp::Config &config, uint64_t u64ConfIndex,
                              const char *szWhat) {
    DurableLogView view;
    try {
        sp::engine::RaftLog log(config, config.m_strNodeId);
        log.openReadOnly();
        view.m_u64LastIndex = log.lastIndex();
        if (log.entryAt(u64ConfIndex).has_value())
            view.m_strPayloadAtConfIndex = log.entryAt(u64ConfIndex)->m_strPayload;
        // 读完整后缀；每个索引必须可点读（有空洞即不可读，交由调用方判失败）。
        for (uint64_t u64Index = u64ConfIndex + 1; u64Index <= view.m_u64LastIndex; ++u64Index) {
            const auto optEntry = log.entryAt(u64Index);
            if (!optEntry.has_value()) break;
            view.m_vSuffixEntries.emplace_back(u64Index, optEntry->m_strPayload);
        }
        log.close();
        view.m_bRead = true;
    } catch (const std::exception &errorOpen) {
        view.m_bRead = false;
        check(false, std::string(szWhat) + "：只读打开 Raft 库失败（" + errorOpen.what() + "）");
    }
    check(view.m_bRead && view.m_u64LastIndex > 0,
          std::string(szWhat) + "：持久化日志尾部可读");
    return view;
}

// 后缀调试串：只含索引与是否含目标 object_id / 是否 Raft 内部条目，不展开整段正文。
std::string describeSuffix(const std::vector<std::pair<uint64_t, std::string>> &vEntries) {
    std::string strOut;
    for (const auto &[u64Index, strPayload] : vEntries) {
        if (!strOut.empty()) strOut += ", ";
        strOut += std::to_string(u64Index) + ":";
        try {
            const sp::Json js = sp::parseJsonStrict(strPayload, "suffix entry");
            if (js.value("op", std::string()) == "raft_conf")
                strOut += "raft_conf";
            else if (js.value("op", std::string()) == "noop")
                strOut += "noop";
            else
                strOut += js.value("op", std::string()) + "/" +
                          js.value("object_id", std::string()) + "/cv=" +
                          std::to_string(js.value("cv", uint64_t{0}));
        } catch (const std::exception &) {
            strOut += "unparseable";
        }
    }
    return strOut.empty() ? std::string("<empty>") : strOut;
}

std::string cvCommand(const char *szObjectId, uint64_t u64Cv) {
    return sp::dumpJson({{"op", "purge_object"}, {"object_id", szObjectId}, {"cv", u64Cv}});
}

std::string cv13Command(const char *szObjectId) { return cvCommand(szObjectId, kTopCv13); }

void waitLeaderForP3(RaftNode &node, const char *szWhat) {
    for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.isLeader(), std::string(szWhat) + "：两节点选出 Leader");
}

void waitPendingZero(RaftNode &node) {
    for (int nWaited = 0; nWaited < 6000; nWaited += 20) {
        node.tick();
        if (node.lineageAppendContext().m_u64ConfPendingIndex == 0) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

}  // namespace p3

// P3-a：在途成员配置下 cv13 被拒、cv11/cv12 照旧追加、释放后 cv13 恢复（只到 append）。
void testProposeRejectsCv13DuringPendingConf(const fs::path &pathRoot) {
    using namespace sp::engine;
    check(cmd::kCurrentCommandVersion >= 16 && cmd::kLineageCommandVersion == 11,
          "P3：当前 cv 不低于 16，血缘 cv 仍为 11；12/13 保持休眠");
    const fs::path pathNode = pathRoot / "propose-pending-cv13";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2"};  // 与 testRaftMembershipChange 同形：持久化播种。

    ControlledTransport transport;  // 初始可达：先用它选出 Leader。
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  []() { return std::string(); },
                  [](const std::string &) { return true; });
    node.start();
    p3::waitLeaderForP3(node, "P3 在途预检");
    check(node.committedConf().m_u64CommittedIndex == 0 &&
              node.committedConf().m_vVoters == std::vector<std::string>{"node-1", "node-2"} &&
              node.committedConf().m_vLearners.empty(),
          "P3 在途预检：起始为播种的双投票配置（conf index 0，无 learner）");
    check(node.lineageAppendContext().m_u64ConfPendingIndex == 0,
          "P3 在途预检：稳定期无在途配置");
    const int64_t i64RefusalBase = p3::counter(p3::kMetricRefusal);
    const int64_t i64BatchesBase = p3::counter(p3::kMetricAppendBatches);
    const int64_t i64EntriesBase = p3::counter(p3::kMetricAppendedEntries);
    check(i64RefusalBase >= 0 && i64BatchesBase >= 0 && i64EntriesBase >= 0,
          "P3 在途预检：三个计数器均可读");

    // 真实在途配置：先断 node-2 应答，再追加 learner node-3；committed 仍是双投票。
    transport.setDropPeers({"node-2"});
    std::string strError;
    const std::optional<uint64_t> optConfIndex =
        node.proposeMembership({"node-1", "node-2"}, {"node-3"}, strError);
    check(optConfIndex.has_value() && *optConfIndex > 0,
          "P3 在途预检：learner 配置条目已追加且索引非零（错误: " + strError + "）");
    if (!optConfIndex.has_value() || *optConfIndex == 0) { node.stop(); return; }
    const uint64_t u64ConfIndex = *optConfIndex;
    const RaftNode::LineageAppendContext ctx = node.lineageAppendContext();
    check(ctx.m_bIsLeader && ctx.m_u64ConfPendingIndex == u64ConfIndex,
          "P3 在途预检：leader 观察 pending == 配置索引");
    check(ctx.m_bHaveActiveConf && ctx.m_u64ActiveConfIndex == u64ConfIndex,
          "P3 在途预检：active 配置索引 == 配置索引");
    check(ctx.m_confCommitted.m_u64CommittedIndex == 0 &&
              ctx.m_confCommitted.m_vVoters == std::vector<std::string>{"node-1", "node-2"} &&
              ctx.m_confCommitted.m_vLearners.empty(),
          "P3 在途预检：已提交仍是播种双投票、无 learner（在途）");

    // 在途期：拒绝只发生在 cv13（唯一一处断言 propose 的 optional 形状：被拒即 nullopt，
    // 形状不变）；cv11/cv12 照旧追加，但提交需多数派，故**不对**其 optional 做断言，只用
    // 精确计数器增量判定 append 是否发生。
    const int64_t i64RefusalBefore = p3::counter(p3::kMetricRefusal);
    const int64_t i64BatchesBefore = p3::counter(p3::kMetricAppendBatches);
    const int64_t i64EntriesBefore = p3::counter(p3::kMetricAppendedEntries);
    const auto optRejected = node.propose(p3::cv13Command("p3-pending-cv13"));
    check(!optRejected.has_value(), "P3 在途预检：cv13 被拒（propose 返回 nullopt，形状不变）");
    check(p3::counter(p3::kMetricRefusal) == i64RefusalBefore + 1,
          "P3 在途预检：cv13 被拒且 predecessor 计数恰好 +1");
    check(p3::counter(p3::kMetricAppendBatches) == i64BatchesBefore &&
              p3::counter(p3::kMetricAppendedEntries) == i64EntriesBefore,
          "P3 在途预检：被拒的 cv13 不进入 append（批次数与条目数均不变）");

    (void)node.propose(p3::cvCommand("p3-pending-cv11", 11));
    check(p3::counter(p3::kMetricAppendBatches) == i64BatchesBefore + 1 &&
              p3::counter(p3::kMetricAppendedEntries) == i64EntriesBefore + 1,
          "P3 负控：在途期 cv11 正常追加（1 批 / 1 条目）");
    (void)node.propose(p3::cvCommand("p3-pending-cv12", 12));
    check(p3::counter(p3::kMetricAppendBatches) == i64BatchesBefore + 2 &&
              p3::counter(p3::kMetricAppendedEntries) == i64EntriesBefore + 2,
          "P3 负控：在途期 cv12 正常追加（累计 2 批 / 2 条目）");
    check(p3::counter(p3::kMetricRefusal) == i64RefusalBefore + 1,
          "P3 负控：cv11/cv12 不触发 predecessor 拒绝计数");

    // 释放：恢复 node-2 应答，等配置提交（pending 归零），仍是 Leader。
    transport.clearDropPeers();
    p3::waitPendingZero(node);
    check(node.lineageAppendContext().m_u64ConfPendingIndex == 0,
          "P3 现场释放：配置条目已提交（pending 归零）");
    check(node.isLeader() && node.committedConf().m_vLearners == std::vector<std::string>{"node-3"},
          "P3 现场释放：仍为 Leader 且已提交配置含新 learner");

    // 在途结束后 cv13 再次进入 Raft append（test-only append，不声称提交/引擎准入）。
    const auto optAfterRelease = node.propose(p3::cv13Command("p3-after-release-cv13"));
    check(optAfterRelease.has_value() &&
              p3::counter(p3::kMetricAppendBatches) == i64BatchesBefore + 3 &&
              p3::counter(p3::kMetricAppendedEntries) == i64EntriesBefore + 3,
          "P3 现场释放：cv13 恢复进入 append（累计 3 批 / 3 条目）");
    check(p3::counter(p3::kMetricRefusal) == i64RefusalBefore + 1,
          "P3 现场释放：不再触发 predecessor 拒绝计数");

    // 持久化后缀核对（不假设固定偏移：复位后可能插入内部条目）：
    // - 被拒的 p3-pending-cv13 字节**从不**出现；
    // - 允许的 cv11 / cv12 各出现一次，且顺序为先 cv11 后 cv12；
    // - 恢复的 p3-after-release-cv13 恰出现一次，且就在其真实返回索引处、位于允许条目之后；
    // - 后缀必须可完整读出、索引严格递增。
    node.stop();
    const p3::DurableLogView view = p3::readDurableLog(config, u64ConfIndex, "P3 现场释放");
    const std::string strSuffixDebug = p3::describeSuffix(view.m_vSuffixEntries);
    check(view.m_bRead && !view.m_vSuffixEntries.empty(),
          "P3 现场释放：confIndex 之后的后缀可读（" + strSuffixDebug + "）");
    bool bSuffixOrdered = !view.m_vSuffixEntries.empty();
    for (size_t n = 0; bSuffixOrdered && n < view.m_vSuffixEntries.size(); ++n) {
        if (view.m_vSuffixEntries[n].first != u64ConfIndex + 1 + n) bSuffixOrdered = false;
    }
    check(bSuffixOrdered, "P3 现场释放：后缀索引自 confIndex+1 起严格递增无空洞（" +
                             strSuffixDebug + "）");
    check(view.m_bRead && !view.m_strPayloadAtConfIndex.empty() &&
              view.m_strPayloadAtConfIndex.find("raft_conf") != std::string::npos,
          "P3 现场释放：confIndex 处为成员配置条目");

    // 按 object_id + cv 精确匹配请求族，忽略可识别的 Raft 内部条目（noop/raft_conf）。
    const std::string strRefused = p3::cv13Command("p3-pending-cv13");
    const std::string strCv11 = p3::cvCommand("p3-pending-cv11", 11);
    const std::string strCv12 = p3::cvCommand("p3-pending-cv12", 12);
    const std::string strResumed = p3::cv13Command("p3-after-release-cv13");
    size_t nRefused = 0, nCv11 = 0, nCv12 = 0, nResumed = 0;
    int64_t i64Cv11Index = -1, i64Cv12Index = -1, i64ResumedIndex = -1;
    for (const auto &[u64Index, strPayload] : view.m_vSuffixEntries) {
        if (strPayload == strRefused) ++nRefused;
        if (strPayload == strCv11) { ++nCv11; i64Cv11Index = static_cast<int64_t>(u64Index); }
        if (strPayload == strCv12) { ++nCv12; i64Cv12Index = static_cast<int64_t>(u64Index); }
        if (strPayload == strResumed) { ++nResumed; i64ResumedIndex = static_cast<int64_t>(u64Index); }
    }
    check(nRefused == 0,
          "P3 现场释放：被拒的 p3-pending-cv13 字节从不进入持久化日志（" + strSuffixDebug + "）");
    check(nCv11 == 1 && nCv12 == 1 && i64Cv11Index > 0 && i64Cv12Index > i64Cv11Index,
          "P3 现场释放：允许的 cv11/cv12 各出现一次且 cv11 在 cv12 之前（" + strSuffixDebug + "）");
    check(nResumed == 1 && optAfterRelease.has_value() &&
              i64ResumedIndex == static_cast<int64_t>(optAfterRelease->first),
          "P3 现场释放：恢复的 cv13 恰出现一次且位于其返回索引（" + strSuffixDebug + "）");
    check(nResumed == 1 && i64ResumedIndex > i64Cv12Index,
          "P3 现场释放：恢复的 cv13 位于允许条目之后（" + strSuffixDebug + "）");
    // 已知 Raft 内部条目（noop）允许存在；这里只断言请求族的精确计数，不假设总数。
}

// P3-b：混合批次只滤掉 cv13——同批次里 cv11/cv12 照常追加。
//
// 派发钩子在"首条已落盘、尚未派发"之后才触发，所以先发一条牺牲用的 legacy 命令占住
// 该钩子，再并发发三条候选；等到 proposeWaitingForTest()==3 才释放闸门，保证它们进同一批。
void testProposeMixedBatchFiltersOnlyCv13(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "propose-mixed-batch";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2"};

    ControlledTransport transport;
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  []() { return std::string(); },
                  [](const std::string &) { return true; });
    node.start();
    p3::waitLeaderForP3(node, "P3 混合批次");
    check(node.committedConf().m_u64CommittedIndex == 0,
          "P3 混合批次：起始为播种配置（conf index 0）");

    transport.setDropPeers({"node-2"});
    std::string strError;
    const std::optional<uint64_t> optConfIndex =
        node.proposeMembership({"node-1", "node-2"}, {"node-3"}, strError);
    check(optConfIndex.has_value() &&
              node.lineageAppendContext().m_u64ConfPendingIndex > 0,
          "P3 混合批次：在途配置已构造（错误: " + strError + "）");
    if (!optConfIndex.has_value()) { node.stop(); return; }
    const uint64_t u64ConfIndex = *optConfIndex;

    // 闸门：首个批次的"已落盘、尚未派发"回调进入后阻塞；RAII 保证任何退出路径都放行。
    std::mutex mtxGate;
    std::condition_variable cvGate;
    bool bGateOpen = false;
    bool bGateEntered = false;
    node.setTestProposeBeforeDispatch([&] {
        std::unique_lock<std::mutex> lk(mtxGate);
        bGateEntered = true;
        cvGate.notify_all();
        cvGate.wait(lk, [&] { return bGateOpen; });
    });
    struct P3GateGuard {
        std::mutex &m_mtx;
        std::condition_variable &m_cv;
        bool &m_bOpen;
        ~P3GateGuard() {
            {
                std::lock_guard<std::mutex> lk(m_mtx);
                m_bOpen = true;
            }
            m_cv.notify_all();
        }
    } gateGuard{mtxGate, cvGate, bGateOpen};

    // 计数器基线必须在启动牺牲批**之前**取：派发钩子在"已落盘、已计数、尚未派发"之后才
    // 触发，基线若在钩子进入之后再取，会把牺牲批的 1 批 / 1 条目错过，增量断言必然 +2/+3。
    const int64_t i64RefusalBefore = p3::counter(p3::kMetricRefusal);
    const int64_t i64BatchesBefore = p3::counter(p3::kMetricAppendBatches);
    const int64_t i64EntriesBefore = p3::counter(p3::kMetricAppendedEntries);

    // 牺牲命令先单独成批（钩子只在该批"已落盘、尚未派发"时触发），占住闸门。
    std::thread tbSacrificial(
        [&] { (void)node.propose(p3::cvCommand("p3-mix-sacrificial", 1)); });
    bool bEntered = false;
    {
        std::unique_lock<std::mutex> lk(mtxGate);
        bEntered = cvGate.wait_for(lk, std::chrono::seconds(5), [&] { return bGateEntered; });
    }
    const bool bGateOk = bEntered;
    check(bGateOk, "P3 混合批次：派发闸门已进入（牺牲批已落盘、未派发）");

    // 候选三条并发排队；闸门关闭期间等到 proposeWaitingForTest()==3 再做判定。
    std::thread tCv11([&] { (void)node.propose(p3::cvCommand("p3-mix-cv11", 11)); });
    std::thread tCv13([&] { (void)node.propose(p3::cv13Command("p3-mix-cv13")); });
    std::thread tCv12([&] { (void)node.propose(p3::cvCommand("p3-mix-cv12", 12)); });
    // 有界期限轮询（1ms 让步）：5000 次裸 yield 在负载下可能提前放弃而误报未排队。
    bool bQueued = false;
    const auto tpQueueDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < tpQueueDeadline) {
        if (node.proposeWaitingForTest() == 3) {
            bQueued = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    check(bQueued, "P3 混合批次：三条候选都已排队（proposeWaitingForTest()==3）");

    // 释放闸门：牺牲批先派发，之后候选在下一批合并追加（cv13 被单独滤掉）。
    {
        std::lock_guard<std::mutex> lk(mtxGate);
        bGateOpen = true;
    }
    cvGate.notify_all();
    tbSacrificial.join();
    tCv11.join();
    tCv13.join();
    tCv12.join();
    node.setTestProposeBeforeDispatch(nullptr);
    if (!bGateOk || !bQueued) {
        check(false, "P3 混合批次：未能构造同批排队（结果不作混合批次结论）");
        node.stop();
        return;
    }

    // 精确增量（基线在牺牲批启动之前）：牺牲 1 批 / 1 条目 + 候选混合批 1 批 / 2 条目
    // => 2 批 / 3 条目；cv13 被滤掉 1 条。
    check(p3::counter(p3::kMetricAppendBatches) == i64BatchesBefore + 2,
          "P3 混合批次：共 2 个 append 批（牺牲批 + 混合批）");
    check(p3::counter(p3::kMetricAppendedEntries) == i64EntriesBefore + 3,
          "P3 混合批次：共 3 条目（牺牲 1 + cv11 1 + cv12 1）");
    check(p3::counter(p3::kMetricRefusal) == i64RefusalBefore + 1,
          "P3 混合批次：只拒 1 条 cv13（拒绝计数恰好 +1）");

    // 持久化尾部：confIndex 后恰 3 条（牺牲 + cv11 + cv12），被拒 cv13 不占位。
    node.stop();
    const p3::DurableLogView view = p3::readDurableLog(config, u64ConfIndex, "P3 混合批次");
    check(view.m_u64LastIndex == u64ConfIndex + 3,
          "P3 混合批次：持久化尾部 == confIndex+3（被拒 cv13 未占位）");
    check(!view.m_strPayloadAtConfIndex.empty(),
          "P3 混合批次：confIndex 处为成员配置条目");
}

// ---- P5 学习 / 设种回归（空白多节点、join-learner、持久化角色、本地资格围栏）----

namespace p5 {
using namespace sp::engine;

// 合成 scratch 根：每次用例独占，绝不复用真实数据目录。构造前清空，避免残留 conf 影响
// "未播种"的前置条件。
inline fs::path freshRoot(const fs::path &pathRoot, const std::string &strName) {
    const fs::path path = pathRoot / ("p5-seed-" + strName);
    fs::remove_all(path);
    return path;
}

inline sp::Config seedConfig(const fs::path &path, const std::string &strNodeId,
                             std::vector<std::string> vNodes,
                             sp::RaftSeedMode eMode) {
    sp::Config config = makeEngineConfig(path);
    config.m_strNodeId = strNodeId;
    config.m_vClusterNodes = std::move(vNodes);
    config.m_eRaftSeedMode = eMode;
    return config;
}

// 构造成员配置条目的真实载荷（与 proposeMembership 写入的形状一致）。
inline std::string confPayload(const RaftConfState &confIn) {
    RaftConfState conf = confIn;
    conf.m_bSeeded = true;
    return sp::dumpJson(
        {{"op", "raft_conf"},
         {"cv", 4},
         {"conf", sp::parseJsonStrict(encodeConfStateJson(conf), "conf")}});
}
}  // namespace p5

// 外部默认（kAutomatic）未声明意图的空白多节点：必须失败启动，且**不写** conf_state
// （节点保持未播种）。随后显式选择 kBootstrap 可在同一数据根正常播种全部投票者。
// 判别性：若自动模式悄悄按 CLUSTER_NODES 播种，则不抛异常、第一条断言失败；若拒绝时仍写了
// conf_state，后续 bootstrap 会沿用多节点自动配置而断言不成立。
void testRaftAutomaticBlankMultiNodeRefusedThenBootstrap(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path path = p5::freshRoot(pathRoot, "automatic-refuse");

    sp::Config configAuto =
        p5::seedConfig(path, "node-1", {"node-1", "node-2"}, sp::RaftSeedMode::kAutomatic);
    {
        bool bThrew = false;
        try {
            RaftNode node(configAuto, "node-1", nullptr,
                          [](uint64_t, const std::string &) { return std::string("{}"); },
                          []() { return std::string(); },
                          [](const std::string &) { return true; });
            node.start();
            node.stop();
        } catch (const std::exception &) {
            bThrew = true;
        }
        check(bThrew, "P5 设种：自动模式空白多节点拒绝启动");
    }
    // 节点保持未播种：已播种会持有 CLUSTER_NODES 猜测的投票集。
    {
        RaftLog log(configAuto, "node-1");
        log.open();
        check(!log.confState().m_bSeeded,
              "P5 设种：拒绝启动后 conf_state 仍未播种（不落猜测的成员集）");
        log.close();
    }

    // 显式 bootstrap：同一数据根正常启动，全部配置投票者原样播种。
    sp::Config configBoot =
        p5::seedConfig(path, "node-1", {"node-1", "node-2"}, sp::RaftSeedMode::kBootstrap);
    {
        RaftNode node(configBoot, "node-1", nullptr,
                      [](uint64_t, const std::string &) { return std::string("{}"); },
                      []() { return std::string(); },
                      [](const std::string &) { return true; });
        node.start();
        const RaftConfState conf = node.confState();
        check(conf.m_bSeeded && conf.m_vVoters.size() == 2 && conf.m_vLearners.empty(),
              "P5 设种：显式 bootstrap 保留全部配置投票者");
        check(node.voters().size() == 2 && node.learners().empty(),
              "P5 设种：bootstrap 后投票集为两节点且无 learner");
        node.stop();
    }
}

// join-learner：其余 CLUSTER_NODES 落成真实投票者，自身落成唯一 learner（不是投票者）。
void testRaftJoinLearnerSeedRoles(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path path = p5::freshRoot(pathRoot, "join-learner");
    sp::Config config = p5::seedConfig(path, "node-3", {"node-1", "node-2", "node-3"},
                                       sp::RaftSeedMode::kJoinLearner);
    RaftNode node(config, "node-3", nullptr,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  []() { return std::string(); },
                  [](const std::string &) { return true; });
    node.start();
    check(node.voters() == std::vector<std::string>({"node-1", "node-2"}),
          "P5 设种：join-learner 投票者为其余节点");
    check(node.learners() == std::vector<std::string>({"node-3"}),
          "P5 设种：join-learner 自身为唯一 learner");
    check(node.isMember() && !node.isVoter(),
          "P5 设种：join-learner 自身是成员但不是本地投票者");
    const RaftConfState conf = node.confState();
    check(conf.m_vVoters == node.voters() && conf.m_vLearners == node.learners(),
          "P5 设种：join-learner 落盘角色与内存一致");
    node.stop();
}

// 已播种的重启必须沿用磁盘角色，不受与磁盘冲突但合法的 RAFT_SEED_MODE 提示影响。
void testRaftSeededRestartKeepsDurableRoles(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path path = p5::freshRoot(pathRoot, "seeded-restart");
    {
        sp::Config configJoin = p5::seedConfig(path, "node-3", {"node-1", "node-2", "node-3"},
                                               sp::RaftSeedMode::kJoinLearner);
        RaftNode node(configJoin, "node-3", nullptr,
                      [](uint64_t, const std::string &) { return std::string("{}"); },
                      []() { return std::string(); },
                      [](const std::string &) { return true; });
        node.start();
        check(node.learners() == std::vector<std::string>({"node-3"}),
              "P5 重启：首次以 join-learner 落盘自身为 learner");
        node.stop();
    }
    // 重启时给出合法的 bootstrap 提示（本会想把自身与另一节点都当投票者）：磁盘是唯一权威。
    sp::Config configBoot = p5::seedConfig(path, "node-3", {"node-3", "node-4"},
                                           sp::RaftSeedMode::kBootstrap);
    RaftNode node(configBoot, "node-3", nullptr,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  []() { return std::string(); },
                  [](const std::string &) { return true; });
    node.start();
    check(node.voters() == std::vector<std::string>({"node-1", "node-2"}) &&
              node.learners() == std::vector<std::string>({"node-3"}),
          "P5 重启：已播种节点沿用磁盘角色，不被冲突的设种提示改写");
    check(!node.isVoter(), "P5 重启：磁盘 learner 重启后仍非本地投票者");
    node.stop();
}

// 合成真实 raft_conf 的 AppendEntries：本节点以 join-learner 加入（自身仅 learner），
// 随后收到加入自己的配置条目但尚未提交：此刻本地必须仍被围栏（既不算投票者，也不授票）；
// 同一配置提交后才资格翻转。
//
// 现场（品牌新 scratch 根，首启即 kJoinLearner，self=node-3，voters={node-1,node-2}）：
// - 首条 raft_conf idx=1 term=1 把自身加入 voters（{node-1,node-2,node-3}），leaderCommit=0
//   （只追加不提交）。
// - 判别性：去掉"生效与已提交都含自身"的合取后，未提交阶段的两条断言失败。
void testRaftLocalEligibilityFencedUntilConfCommitted(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path path = p5::freshRoot(pathRoot, "eligibility-fence");
    sp::Config config = p5::seedConfig(path, "node-3", {"node-1", "node-2", "node-3"},
                                       sp::RaftSeedMode::kJoinLearner);
    ControlledTransport transport;
    RaftNode node(config, "node-3", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  []() { return std::string(); },
                  [](const std::string &) { return true; });
    node.start();
    // 基线：首启即 learner，投票者为既有两个节点，自身不是本地投票者。
    check(node.voters() == std::vector<std::string>({"node-1", "node-2"}),
          "P5 资格：基线投票者为 node-1/node-2");
    check(node.learners() == std::vector<std::string>({"node-3"}),
          "P5 资格：基线自身为 learner");
    check(node.committedConf().m_vLearners == std::vector<std::string>({"node-3"}) &&
              node.committedConf().m_vVoters == std::vector<std::string>({"node-1", "node-2"}),
          "P5 资格：基线已提交配置为 learner 角色");
    check(!node.isVoter(), "P5 资格：基线本地非投票者");

    // 真实 raft_conf 条目：idx=1 term=1，把自身并入投票集；只追加（leaderCommit=0）。
    RaftConfState promoteConf;
    promoteConf.m_u64ConfIndex = 1;
    promoteConf.m_u64CommittedIndex = 0;
    promoteConf.m_vVoters = {"node-1", "node-2", "node-3"};
    promoteConf.m_vLearners = {};
    AppendEntriesArgs argsPromote;
    argsPromote.m_u64Term = 1;
    argsPromote.m_strLeaderId = "node-1";  // 初始投票集内
    argsPromote.m_u64PrevLogIndex = 0;     // 空日志前缀
    argsPromote.m_u64PrevLogTerm = 0;
    LogEntry confEntry;
    confEntry.m_u64Term = 1;
    confEntry.m_u64Index = 1;
    confEntry.m_strPayload = p5::confPayload(promoteConf);
    argsPromote.m_vEntries = {confEntry};
    argsPromote.m_u64LeaderCommit = 0;
    const auto optPromote = node.handleAppendEntries(argsPromote);
    check(optPromote.has_value() && optPromote->m_bSuccess,
          "P5 资格：加入自身的 raft_conf 条目已追加");
    // 生效（active）投票集已含自身，但已提交（committed）仍是 learner：本地资格被围栏。
    check(node.voters() == std::vector<std::string>({"node-1", "node-2", "node-3"}),
          "P5 资格：生效投票集已含自身（已追加）");
    check(node.committedConf().m_u64ConfIndex == 0 &&
              node.committedConf().m_vLearners == std::vector<std::string>({"node-3"}),
          "P5 资格：已提交配置仍把自身记为 learner");
    check(!node.isVoter(),
          "P5 资格：已追加未提交不翻转 isVoter（生效但未提交不构成资格）");

    // 未提交阶段：有效候选（node-1，term=2，lastTerm=1/index=1 不旧于本地）仍不授票；
    // 只要求观察到的对端任期被采纳（term 2），不假定投票记录。
    RequestVoteArgs argsVote;
    argsVote.m_u64Term = 2;
    argsVote.m_strCandidateId = "node-1";
    argsVote.m_u64LastLogIndex = 1;
    argsVote.m_u64LastLogTerm = 1;
    const auto optVote = node.handleRequestVote(argsVote);
    check(optVote.has_value() && !optVote->m_bVoteGranted,
          "P5 资格：未提交期间不给有效候选授票（本地围栏）");
    check(optVote.has_value() && optVote->m_u64Term == 2 && node.currentTerm() == 2,
          "P5 资格：未授票但观察到候选任期 2");

    // 提交：空 AppendEntries 心跳（term=2, prev=1/term1, leaderCommit=1）。
    AppendEntriesArgs argsCommit;
    argsCommit.m_u64Term = 2;
    argsCommit.m_strLeaderId = "node-1";
    argsCommit.m_u64PrevLogIndex = 1;
    argsCommit.m_u64PrevLogTerm = 1;
    argsCommit.m_vEntries = {};
    argsCommit.m_u64LeaderCommit = 1;
    const auto optCommit = node.handleAppendEntries(argsCommit);
    check(optCommit.has_value() && optCommit->m_bSuccess,
          "P5 资格：心跳提交配置");
    check(node.committedConf().m_u64ConfIndex == 1 &&
              node.committedConf().m_vVoters ==
                  std::vector<std::string>({"node-1", "node-2", "node-3"}),
          "P5 资格：配置提交后已提交投票集含自身");
    check(node.committedConf().m_vLearners.empty(),
          "P5 资格：配置提交后自身不再是 learner");
    check(node.isVoter(), "P5 资格：提交后 isVoter 翻转（生效且已提交都含自身）");

    // 提交后同一有效候选请求被授票（围栏解除，不是永久拒票）。
    RequestVoteArgs argsVote2;
    argsVote2.m_u64Term = 3;
    argsVote2.m_strCandidateId = "node-1";
    argsVote2.m_u64LastLogIndex = 1;
    argsVote2.m_u64LastLogTerm = 1;
    const auto optVote2 = node.handleRequestVote(argsVote2);
    check(optVote2.has_value() && optVote2->m_bVoteGranted,
          "P5 资格：提交后同一有效候选获得授票");
    node.stop();
}

// 定向替换守卫（proposeMembership 第四参数）：陈旧 token 与"旧投票者仍在集合里"都必须在
// 追加前拒绝；门槛上升（3 投票者 → 4）也拒绝。判别性：去掉守卫的前置判据后，这些调用会
// 继续走到追加路径。
void testRaftMembershipReplacementGuardRejects(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path path = p5::freshRoot(pathRoot, "replacement-guard");
    // 三投票者 + 一个 learner（node-4）：守卫要求 target 已是已提交 learner。
    sp::Config config = p5::seedConfig(path, "node-1", {"node-1", "node-2", "node-3"},
                                       sp::RaftSeedMode::kBootstrap);
    ControlledTransport transport;
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  []() { return std::string(); },
                  [](const std::string &) { return true; });
    node.start();
    for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.isLeader(), "P5 守卫：三投票者选出 Leader");
    const auto waitConf = [&](const auto &fnPred) {
        for (int nWaited = 0; nWaited < 6000; nWaited += 20) {
            if (fnPred()) return true;
            node.tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return fnPred();
    };
    std::string strError;
    check(node.proposeMembership({"node-1", "node-2", "node-3"}, {"node-4"}, strError)
              .has_value(),
          "P5 守卫：先加入 learner node-4（错误: " + strError + "）");
    check(waitConf([&] { return node.committedConf().m_vLearners.size() == 1; }),
          "P5 守卫：learner node-4 配置提交");
    const uint64_t u64Committed = node.committedConf().m_u64CommittedIndex;

    // 基线：旧投票者 node-3 与 target node-4 的角色。
    check(node.committedConf().m_vVoters ==
                  std::vector<std::string>({"node-1", "node-2", "node-3"}) &&
              node.committedConf().m_vLearners == std::vector<std::string>({"node-4"}),
          "P5 守卫：基线已提交角色为 3 voters + learner node-4");

    RaftNode::MembershipReplacementGuard guard;
    guard.m_strRetired = "node-3";
    guard.m_strTarget = "node-4";
    guard.m_u64ExpectedConfIndex = u64Committed;

    // 陈旧 token：期望索引比已提交大 1（无符号不减），其余形状合法。
    {
        RaftNode::MembershipReplacementGuard stale = guard;
        stale.m_u64ExpectedConfIndex = u64Committed + 1;
        std::string strErrStale;
        const auto optStale = node.proposeMembership({"node-1", "node-2", "node-4"}, {},
                                                     strErrStale, &stale);
        check(!optStale.has_value() && strErrStale == "membership_replace_stale",
              "P5 守卫：陈旧 expected_conf_index 被拒（" + strErrStale + "）");
    }
    // 旧投票者仍在集合里：期望集合仍含 node-3 → 形状非法（早于门槛判定）。
    {
        std::string strErrOld;
        const auto optOld = node.proposeMembership({"node-1", "node-2", "node-3", "node-4"}, {},
                                                   strErrOld, &guard);
        check(!optOld.has_value() && strErrOld == "membership_replace_invalid",
              "P5 守卫：旧投票者仍在集合被拒（" + strErrOld + "）");
    }
    // 门槛上升：retired 已不在集合、目标集合恰为"已提交投票集 + target"（3 → 4），必须拒绝。
    {
        RaftNode::MembershipReplacementGuard rise = guard;
        rise.m_strRetired = "retired-absent";
        std::string strErrQuorum;
        const auto optRise = node.proposeMembership({"node-1", "node-2", "node-3", "node-4"}, {},
                                                    strErrQuorum, &rise);
        check(!optRise.has_value() && strErrQuorum == "membership_quorum_would_rise",
              "P5 守卫：多数门槛上升被拒（" + strErrQuorum + "）");
    }
    // 以上拒绝都在追加前返回：停止前不得留下在途配置。
    check(node.lineageAppendContext().m_u64ConfPendingIndex == 0,
          "P5 守卫：拒绝后没有在途成员配置");
    node.stop();

    // 持久化无追加证明：只读重开 Raft 库，lastIndex 仍等于最后一次已提交配置条目的索引。
    {
        RaftLog log(config, "node-1");
        log.openReadOnly();
        check(log.lastIndex() == u64Committed,
              "P5 守卫：拒绝后日志 lastIndex 未前进（无新配置条目追加）");
        log.close();
    }
}

void testRaftProposeMembershipExpectedConfIndexAndHandoffDurability(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path path = p5::freshRoot(pathRoot, "expected-conf-guard");
    sp::Config config =
        p5::seedConfig(path, "node-1", {"node-1"}, sp::RaftSeedMode::kBootstrap);
    ControlledTransport transport;
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  []() { return std::string(); },
                  [](const std::string &) { return true; });
    node.start();
    for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.isLeader(), "P1-2 锁内守卫：单节点选出 Leader");
    const auto waitConf = [&](const auto &fnPred) {
        for (int nWaited = 0; nWaited < 6000; nWaited += 20) {
            if (fnPred()) return true;
            node.tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return fnPred();
    };
    const uint64_t u64InitialExpected = node.committedConf().m_u64CommittedIndex;
    const RaftNode::MembershipHandoffMeta meta1{"op-raft-1", std::string(64, 'a')};
    std::string strErr;
    const auto optIdx1 = node.proposeMembership({"node-1"}, {"node-2"}, strErr, nullptr,
                                                &u64InitialExpected, &meta1);
    check(optIdx1.has_value(), "P1-2 锁内守卫：匹配 expected_conf_index 提议成功: " + strErr);
    check(waitConf([&] {
              return optIdx1.has_value() &&
                     node.committedConf().m_u64CommittedIndex == *optIdx1;
          }),
          "P1-2 锁内守卫：首个配置变更已提交");

    const uint64_t u64StaleIndex = u64InitialExpected;
    const RaftNode::MembershipHandoffMeta metaStale{"op-raft-stale", std::string(64, 'b')};
    const auto optStale = node.proposeMembership({"node-1"}, {}, strErr, nullptr,
                                                 &u64StaleIndex, &metaStale);
    check(!optStale.has_value() && strErr == "membership_handoff_stale",
          "P1-2 锁内守卫：陈旧 expected_conf_index 在 Raft 锁内被拒: " + strErr);
    check(node.lineageAppendContext().m_u64ConfPendingIndex == 0,
          "P1-2 锁内守卫：拒绝后无在途成员配置");
    const auto optRecorded = node.lookupMembershipHandoff("op-raft-1");
    check(optRecorded.has_value() &&
              optRecorded->m_strPayloadDigest == meta1.m_strPayloadDigest &&
              optRecorded->m_u64AssignedConfIndex == *optIdx1,
          "P2-01 RaftLog：成功提议的 admin_op_id 已原子写入持久化记录");
    check(!node.lookupMembershipHandoff("op-raft-stale").has_value(),
          "P2-01 RaftLog：被拒绝的陈旧提议不污染去重表");
    const uint64_t u64Committed = node.committedConf().m_u64CommittedIndex;
    node.stop();

    {
        RaftLog log(config, "node-1");
        log.openReadOnly();
        check(log.lastIndex() == u64Committed,
              "P1-2 锁内守卫：被拒后日志未追加任何新条目");
        const auto optReopen = log.lookupMembershipHandoff("op-raft-1");
        check(optReopen.has_value() &&
                  optReopen->m_strPayloadDigest == meta1.m_strPayloadDigest &&
                  optReopen->m_u64AssignedConfIndex == *optIdx1,
              "P2-01 RaftLog：只读重开后仍保留 admin_op_id 持久化去重记录");
        log.close();
    }
    fs::remove_all(path);
}

// ---- P4 B2.3：lineageProbeTokenMatchesForTest 的 scratch 判据（仅测试缝，无真实探测/append/apply）----
//
// 令牌由真实 `lineageAppendContext()` 取样构造（term/epoch/conf_index/角色集），断言在一次性
// 单节点 scratch 集群上逐项判别。仅验证“令牌是否与本地当前角色自洽”这一只读函数；不发送任何
// 探测流量、不 append/apply、不改变 quorum，也不启用任何能力。
namespace b23 {

// 从一次真实 append 上下文构造令牌；角色集按字节字典序、唯一（名册本身已有序，仍拷贝后排序）。
sp::engine::lineage_activation_probe::ProbeToken tokenFromCtx(
    const sp::engine::RaftNode::LineageAppendContext &ctx) {
    sp::engine::lineage_activation_probe::ProbeToken token;
    token.m_u64LeaderTerm = ctx.m_u64Term;
    token.m_u64LeaderEpoch = ctx.m_u64LeaderEpoch;
    token.m_u64ConfIndex = ctx.m_confCommitted.m_u64ConfIndex;
    token.m_vVoters = ctx.m_confCommitted.m_vVoters;
    token.m_vLearners = ctx.m_confCommitted.m_vLearners;
    std::sort(token.m_vVoters.begin(), token.m_vVoters.end());
    std::sort(token.m_vLearners.begin(), token.m_vLearners.end());
    return token;
}

std::chrono::steady_clock::time_point freshDeadline() {
    return std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
}

void waitLeader(RaftNode &node, const char *szWhat) {
    for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.isLeader(), std::string(szWhat) + "：双投票集群选出 Leader");
}

// 用自有 tick 推进，直到 pending 归零且 commit/applied 至少到达 givenIndex（确定性边界）。
void waitCommittedApplied(RaftNode &node, uint64_t u64AtLeastIndex) {
    for (int nWaited = 0; nWaited < 6000; nWaited += 20) {
        if (node.lineageAppendContext().m_u64ConfPendingIndex == 0 &&
            node.commitIndex() >= u64AtLeastIndex && node.appliedIndex() >= u64AtLeastIndex) {
            return;
        }
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(false, "B2.3：等待提交和施加索引 " + std::to_string(u64AtLeastIndex) + " 超时");
}

// 只读快照：仅在“安静 committed+applied 边界”的**只读调用前后**做比较；不声称变更/选举期无写入。
struct QuietSnapshot {
    uint64_t m_u64Commit = 0;
    uint64_t m_u64Applied = 0;
    uint64_t m_u64Term = 0;
    uint64_t m_u64SnapshotIndex = 0;
    uint64_t m_u64ConfIndex = 0;
    uint64_t m_u64PendingIndex = 0;
    bool m_bInstallPending = false;
};

QuietSnapshot quietSnapshot(const RaftNode &node) {
    const RaftNode::LineageAppendContext ctx = node.lineageAppendContext();
    QuietSnapshot snap;
    snap.m_u64Commit = node.commitIndex();
    snap.m_u64Applied = node.appliedIndex();
    snap.m_u64Term = node.currentTerm();
    snap.m_u64SnapshotIndex = node.snapshotIndexForTest();
    snap.m_u64ConfIndex = ctx.m_confCommitted.m_u64ConfIndex;
    snap.m_u64PendingIndex = ctx.m_u64ConfPendingIndex;
    snap.m_bInstallPending = ctx.m_bSnapshotInstallPending;
    return snap;
}

bool sameQuiet(const QuietSnapshot &lhs, const QuietSnapshot &rhs) {
    return lhs.m_u64Commit == rhs.m_u64Commit && lhs.m_u64Applied == rhs.m_u64Applied &&
           lhs.m_u64Term == rhs.m_u64Term &&
           lhs.m_u64SnapshotIndex == rhs.m_u64SnapshotIndex &&
           lhs.m_u64ConfIndex == rhs.m_u64ConfIndex &&
           lhs.m_u64PendingIndex == rhs.m_u64PendingIndex &&
           lhs.m_bInstallPending == rhs.m_bInstallPending;
}

}  // namespace b23

void testLineageProbeTokenMatchesScratch(const fs::path &pathRoot) {
    using namespace sp::engine;
    namespace probe = lineage_activation_probe;
    const fs::path pathNode = pathRoot / "lineage-probe-token-scratch";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    // 双投票播种（与 P3 在途用例同形）：正常变更多数派齐全即提交；断 node-2 可稳定制造在途。
    config.m_vClusterNodes = {"node-1", "node-2"};

    ControlledTransport transport;
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  []() { return std::string(); }, [](const std::string &) { return true; });
    node.start();
    b23::waitLeader(node, "B2.3 令牌");

    // 1) 正向 + 只读重检：在安静 committed+applied 边界上，真实上下文令牌被接受；只读调用前后
    //    快照一致（只比较只读调用前后，不声称选举/变更期无写入）。
    {
        const RaftNode::LineageAppendContext ctx = node.lineageAppendContext();
        check(ctx.m_bIsLeader && ctx.m_u64Term != 0 && ctx.m_u64LeaderEpoch != 0 &&
                  ctx.m_confCommitted.m_bSeeded,
              "B2.3 正向：Leader、term/epoch 非零、已提交配置已播种");
        const probe::ProbeToken token = b23::tokenFromCtx(ctx);
        b23::waitCommittedApplied(node, 1);  // 初次当选追加的 no-op 必须已提交、施加。
        check(node.lineageProbeTokenMatchesForTest(token, b23::freshDeadline()),
              "B2.3 正向：当前健康 Leader 的令牌匹配");
        const b23::QuietSnapshot snapBefore = b23::quietSnapshot(node);
        (void)node.lineageProbeTokenMatchesForTest(token, b23::freshDeadline());
        const b23::QuietSnapshot snapAfter = b23::quietSnapshot(node);
        check(b23::sameQuiet(snapBefore, snapAfter),
              "B2.3 正向：只读匹配调用前后 commit/applied/term/snapshot/conf/pending 不变");
    }

    // 2) 仅 epoch 变化：forceBecomeLeaderForTest 递增领导代际，term/角色集不变；旧令牌失效，
    //    新上下文令牌有效。先证明前提（term/roster 不变、epoch 变），否则本用例判据无意义。
    {
        const RaftNode::LineageAppendContext ctxOld = node.lineageAppendContext();
        const probe::ProbeToken oldToken = b23::tokenFromCtx(ctxOld);
        node.forceBecomeLeaderForTest();
        const RaftNode::LineageAppendContext ctxNew = node.lineageAppendContext();
        check(ctxNew.m_u64Term == ctxOld.m_u64Term,
              "B2.3 epoch 过期：重新当选不改 term");
        check(ctxNew.m_u64LeaderEpoch != ctxOld.m_u64LeaderEpoch,
              "B2.3 epoch 过期：重新当选递增领导代际");
        check(ctxNew.m_confCommitted.m_vVoters == ctxOld.m_confCommitted.m_vVoters &&
                  ctxNew.m_confCommitted.m_vLearners == ctxOld.m_confCommitted.m_vLearners,
              "B2.3 epoch 过期：角色集不变");
        check(!node.lineageProbeTokenMatchesForTest(oldToken, b23::freshDeadline()),
              "B2.3 epoch 过期：旧 epoch 令牌被拒（term/角色相同也不接受）");
        check(node.lineageProbeTokenMatchesForTest(b23::tokenFromCtx(ctxNew),
                                                   b23::freshDeadline()),
              "B2.3 epoch 过期：新上下文令牌有效");
    }

    // 3) 真实提交的成员变更令旧令牌失效（term/epoch 显式不变）：加 learner node-3 并等其提交；
    //    旧令牌（conf_index 0、无 learner）在新配置下不匹配。给出“角色相同但 conf_index 错”
    //    与“非当前角色集”的负例。记录被接受的配置条目索引作为最终日志尾期望。
    uint64_t u64FinalAcceptedIndex = 0;
    {
        const RaftNode::LineageAppendContext ctxBefore = node.lineageAppendContext();
        const probe::ProbeToken oldToken = b23::tokenFromCtx(ctxBefore);
        const uint64_t u64ConfBefore = ctxBefore.m_confCommitted.m_u64ConfIndex;
        std::string strError;
        const auto optAdd = node.proposeMembership({"node-1", "node-2"}, {"node-3"}, strError);
        check(optAdd.has_value(), "B2.3 成员变更：加 learner 追加成功（错误: " + strError + "）");
        if (optAdd.has_value()) {
            u64FinalAcceptedIndex = *optAdd;  // 该配置条目的精确接受索引
            b23::waitCommittedApplied(node, u64FinalAcceptedIndex);
        }
        const RaftNode::LineageAppendContext ctxAfter = node.lineageAppendContext();
        check(ctxAfter.m_u64ConfPendingIndex == 0, "B2.3 成员变更：配置已提交（pending 归零）");
        check(ctxAfter.m_confCommitted.m_u64ConfIndex > u64ConfBefore &&
                  ctxAfter.m_confCommitted.m_vLearners == std::vector<std::string>{"node-3"},
              "B2.3 成员变更：已提交配置含新 learner 且 conf_index 增大");
        // term/epoch 显式不变：成员变更不改本地任期或领导代际。
        check(ctxAfter.m_u64Term == ctxBefore.m_u64Term &&
                  ctxAfter.m_u64LeaderEpoch == ctxBefore.m_u64LeaderEpoch,
              "B2.3 成员变更：term 与 leader epoch 均未变");
        check(!node.lineageProbeTokenMatchesForTest(oldToken, b23::freshDeadline()),
              "B2.3 成员变更：变更前的旧令牌在新配置下被拒");
        check(node.lineageProbeTokenMatchesForTest(b23::tokenFromCtx(ctxAfter),
                                                   b23::freshDeadline()),
              "B2.3 成员变更：新上下文令牌有效");

        // 角色集与当前一致、但 conf_index 写错（更小）-> 拒绝。
        probe::ProbeToken wrongConf = b23::tokenFromCtx(ctxAfter);
        wrongConf.m_u64ConfIndex = u64ConfBefore;
        check(!node.lineageProbeTokenMatchesForTest(wrongConf, b23::freshDeadline()),
              "B2.3 成员变更：角色相同但 conf_index 不符 -> 拒绝");
        // 非当前配置：多加一个 learner -> 角色集比较失败。
        probe::ProbeToken extraRole = b23::tokenFromCtx(ctxAfter);
        extraRole.m_vLearners.push_back("node-9");
        check(!node.lineageProbeTokenMatchesForTest(extraRole, b23::freshDeadline()),
              "B2.3 成员变更：非当前角色集 -> 拒绝");
    }

    // 4) 在途成员变更期间拒绝：断 node-2（投票者）应答，使新配置稳定挂在 pending；令牌（含
    //    刚采样的上下文令牌）被拒。释放后提交，并把 commit/applied 收敛到该接受索引（最终尾）。
    {
        transport.setDropPeers({"node-2"});
        std::string strError;
        const auto optPending =
            node.proposeMembership({"node-1", "node-2"}, {"node-3", "node-4"}, strError);
        check(optPending.has_value(), "B2.3 在途：追加一个在途配置（错误: " + strError + "）");
        const RaftNode::LineageAppendContext ctxPending = node.lineageAppendContext();
        check(ctxPending.m_u64ConfPendingIndex != 0, "B2.3 在途：现场确为 pending 配置");
        check(!node.lineageProbeTokenMatchesForTest(b23::tokenFromCtx(ctxPending),
                                                    b23::freshDeadline()),
              "B2.3 在途：存在 pending 成员配置 -> 拒绝（含刚采样的上下文令牌）");
        transport.clearDropPeers();
        if (optPending.has_value()) {
            u64FinalAcceptedIndex = *optPending;
            b23::waitCommittedApplied(node, u64FinalAcceptedIndex);
        }
        check(node.lineageAppendContext().m_u64ConfPendingIndex == 0,
              "B2.3 在途：释放后配置提交、pending 归零");
    }

    // 5) 快照安装在途拒绝：强制置 pending install，令牌被拒；清除后恢复。
    {
        const probe::ProbeToken token = b23::tokenFromCtx(node.lineageAppendContext());
        node.setSnapshotInstallPendingForTest(true);
        check(!node.lineageProbeTokenMatchesForTest(token, b23::freshDeadline()),
              "B2.3 安装：快照安装 pending -> 拒绝");
        node.setSnapshotInstallPendingForTest(false);
        check(node.lineageProbeTokenMatchesForTest(b23::tokenFromCtx(node.lineageAppendContext()),
                                                   b23::freshDeadline()),
              "B2.3 安装：清除 pending 后同角色令牌恢复有效");
    }

    // 6) 截止：健康 Leader 上，已过期（不睡眠）与剩余 > 5s 均拒绝——与角色无关，隔离“截止”判据。
    {
        const probe::ProbeToken token = b23::tokenFromCtx(node.lineageAppendContext());
        check(node.isLeader(), "B2.3 截止：此处仍为健康 Leader");
        const auto tpPast = std::chrono::steady_clock::now() - std::chrono::milliseconds(1);
        check(!node.lineageProbeTokenMatchesForTest(token, tpPast),
              "B2.3 截止：已过期 steady 截止 -> 拒绝（不睡眠）");
        const auto tpFar = std::chrono::steady_clock::now() + std::chrono::seconds(6);
        check(!node.lineageProbeTokenMatchesForTest(token, tpFar),
              "B2.3 截止：剩余 > 5s 截止 -> 拒绝");
    }

    // 7) 稳态负例（健康 Leader）：畸形角色身份；以及单独改写 term 的令牌——与有效令牌并列断言，
    //    钉住 term 比较器（其它字段全对、仅 term 改成 currentTerm+1 必须被拒）。
    {
        const RaftNode::LineageAppendContext ctx = node.lineageAppendContext();
        check(node.isLeader(), "B2.3 稳态：此处仍为健康 Leader");
        const probe::ProbeToken validToken = b23::tokenFromCtx(ctx);
        check(node.lineageProbeTokenMatchesForTest(validToken, b23::freshDeadline()),
              "B2.3 稳态：有效令牌先通过（term 比较器对照基线）");
        probe::ProbeToken wrongTerm = validToken;
        wrongTerm.m_u64LeaderTerm = ctx.m_u64Term + 1;
        check(!node.lineageProbeTokenMatchesForTest(wrongTerm, b23::freshDeadline()),
              "B2.3 稳态：仅 term 改成 currentTerm+1 -> 拒绝（钉住 term 比较器）");

        probe::ProbeToken dupVoter = validToken;
        if (!dupVoter.m_vVoters.empty()) {
            dupVoter.m_vVoters.push_back(dupVoter.m_vVoters.front());
        }
        check(!node.lineageProbeTokenMatchesForTest(dupVoter, b23::freshDeadline()),
              "B2.3 稳态：重复 voter -> 拒绝");
        probe::ProbeToken emptyId = validToken;
        emptyId.m_vVoters.push_back("");
        check(!node.lineageProbeTokenMatchesForTest(emptyId, b23::freshDeadline()),
              "B2.3 稳态：空 voter id -> 拒绝");
    }

    // 8) 真实角色变换（Leader -> Follower，来自**真实投票成员** node-2）：
    //    先同任期（term 不变）心跳，证明“仅角色”失效且 term/epoch/config 不变；
    //    再更高任期心跳，断言精确角色+任期。空心跳不新增日志条目。
    {
        check(node.isLeader(), "B2.3 角色变换：退位前仍是 Leader");
        const RaftNode::LineageAppendContext ctxBefore = node.lineageAppendContext();
        const probe::ProbeToken leaderToken = b23::tokenFromCtx(ctxBefore);

        // 8a) 同任期、真实投票者 node-2 的有效心跳：仅角色变化（term 不变）。
        AppendEntriesArgs sameTerm;
        sameTerm.m_u64Term = ctxBefore.m_u64Term;
        sameTerm.m_strLeaderId = "node-2";
        sameTerm.m_u64PrevLogIndex = 0;  // 空前缀：一致性检查通过且不触碰任何条目
        sameTerm.m_u64PrevLogTerm = 0;
        const auto optSame = node.handleAppendEntries(sameTerm);
        check(optSame.has_value() && optSame->m_bSuccess &&
                  optSame->m_u64Term == ctxBefore.m_u64Term,
              "B2.3 角色变换：同任期真实投票者心跳成功接受（任期不升高）");
        const RaftNode::LineageAppendContext ctxAfterSame = node.lineageAppendContext();
        check(!node.isLeader() && ctxAfterSame.m_u64Term == ctxBefore.m_u64Term,
              "B2.3 角色变换：同任期心跳后已非 Leader 且任期不变（仅角色失效）");
        check(ctxAfterSame.m_u64LeaderEpoch == ctxBefore.m_u64LeaderEpoch &&
                  ctxAfterSame.m_confCommitted.m_u64ConfIndex ==
                      ctxBefore.m_confCommitted.m_u64ConfIndex,
              "B2.3 角色变换：epoch 与已提交配置索引不变");
        check(!node.lineageProbeTokenMatchesForTest(leaderToken, b23::freshDeadline()),
              "B2.3 角色变换：同任期退位后旧 Leader 令牌被拒");

        // 8b) 更高任期、真实投票者 node-2 的心跳：任期精确推进。
        AppendEntriesArgs higher;
        higher.m_u64Term = ctxBefore.m_u64Term + 5;
        higher.m_strLeaderId = "node-2";
        higher.m_u64PrevLogIndex = 0;
        higher.m_u64PrevLogTerm = 0;
        const auto optHigher = node.handleAppendEntries(higher);
        check(optHigher.has_value() && optHigher->m_bSuccess &&
                  optHigher->m_u64Term == higher.m_u64Term,
              "B2.3 角色变换：更高任期真实投票者心跳成功接受");
        check(!node.isLeader() && node.currentTerm() == higher.m_u64Term,
              "B2.3 角色变换：Follower 且任期精确等于更高任期");
        check(!node.lineageProbeTokenMatchesForTest(leaderToken, b23::freshDeadline()),
              "B2.3 角色变换：更高任期后旧 Leader 令牌仍被拒");
        // 说明：不镜像“新任期新角色下的有效令牌”——那需要重新选举（会新增投票/日志写入）；
        // 留待上层集成覆盖。
    }

    // 9) 停止节点后，只读重开同一 RaftLog，核对最终日志尾仍等于最后一次被接受配置索引
    //    （空心跳不新增条目）。这是“持久化尾仍为期望值”的断言，不是“每次只读调用都未写”。
    node.stop();
    {
        RaftLog logReopen(config, "node-1");
        logReopen.openReadOnly();
        if (u64FinalAcceptedIndex != 0) {
            check(logReopen.lastIndex() == u64FinalAcceptedIndex,
                  "B2.3 持久尾：停止后重开 lastIndex 仍等于接受配置索引（空心跳未新增条目）");
        } else {
            check(false, "B2.3 持久尾：未记录到接受配置索引（前序失败）");
        }
        logReopen.close();
    }
}

#ifdef SP_HAVE_NODE_RPC
// ---- P4 B2.4：探测许可签发 + proposeWithLineageProbeForTest（仅测试；无真实 cv13）----
//
// 一次性双投票 scratch 集群 + 两个一次性严格双向 TLS 监听（node-1/node-2）；命令用无害的
// `put_node`（显式 cv=1、不同 request_id/正文标记）。断言：普通路径仍可追加；许可签发经逐成员
// 真实探测（含自身）后恰一次派发；解析/移动/过期/端点缺失/写入失败均不产生第二次追加或派发。
// 不声称 DistributedEngine 的 put_node 业务效果，只在 Raft 层观察字节/索引，停止后只读核对日志。
namespace b24 {

namespace lpfixture = sp::engine::lineage_probe_fixture;

struct Listener {
    std::unique_ptr<grpc::Server> m_upServer;
    std::uint16_t m_u16Port = 0;
    ~Listener() {
        if (m_upServer != nullptr) {
            m_upServer->Shutdown();
            m_upServer.reset();
        }
    }
};

bool startListener(const lpfixture::ProbeTlsPem &pemServer, grpc::Service *pService,
                   Listener *pOut) {
    int nPort = 0;
    grpc::ServerBuilder builder;
    builder.SetMaxReceiveMessageSize(128 * 1024);
    builder.SetMaxSendMessageSize(128 * 1024);
    builder.AddListeningPort("127.0.0.1:0", lpfixture::makeProbeFixtureServerCredentials(pemServer),
                             &nPort);
    builder.RegisterService(pService);
    std::unique_ptr<grpc::Server> upServer = builder.BuildAndStart();
    if (upServer == nullptr || nPort <= 0 || nPort > 65535) return false;
    pOut->m_upServer = std::move(upServer);
    pOut->m_u16Port = static_cast<std::uint16_t>(nPort);
    return true;
}

lpfixture::ProbeTlsPem toTlsPem(const sp::engine::lineage_probe_fixture::ProbeTestCa &ca,
                                const sp::engine::lineage_probe_fixture::ProbeTestPemPair &pair) {
    lpfixture::ProbeTlsPem pem;
    pem.m_strRootCa = ca.rootPem();
    pem.m_strCertChain = pair.m_strCert;
    pem.m_strPrivateKey = pair.m_strKey;
    return pem;
}

// 无害 put_node 命令：显式整数 cv=1，不同 request_id/正文标记。
std::string putNodeCommand(const std::string &strNode, const std::string &strMarker) {
    return sp::dumpJson({{"op", "put_node"},
                         {"node_id", strNode},
                         {"endpoint", strMarker},
                         {"state", "ACTIVE"},
                         {"voter", 1},
                         {"request_id", strMarker},
                         {"cv", 1}});
}

// 统一在窗口内的新截止（每张许可各自取一个，避免提前耗尽）。
std::chrono::steady_clock::time_point mintDeadline() {
    return std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
}

}  // namespace b24

void testLineageProbeAppendPermitScratch(const fs::path &pathRoot) {
    using namespace sp::engine;
    namespace lpfixture = lineage_probe_fixture;
    const fs::path pathNode = pathRoot / "lineage-probe-append-scratch";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2"};

    // 一次性 CA 与证书：服务器证书 DNS=<id>+IP；caller 叶证书为 node-1（clientAuth）。
    sp::engine::lineage_probe_fixture::ProbeTestCa ca;
    const std::string kA = "node-1";
    const std::string kB = "node-2";
    const auto srvA = ca.issueLeaf(kA, "DNS:node-1,IP:127.0.0.1");
    const auto srvB = ca.issueLeaf(kB, "DNS:node-2,IP:127.0.0.1");
    const auto cliA = ca.issueLeaf(kA, "DNS:node-1,IP:127.0.0.1");

    lpfixture::ProbeFixtureService serviceA("probe-cluster", kA);
    lpfixture::ProbeFixtureService serviceB("probe-cluster", kB);
    b24::Listener listenerA;
    b24::Listener listenerB;
    const bool bServers =
        b24::startListener(b24::toTlsPem(ca, srvA), &serviceA, &listenerA) &&
        b24::startListener(b24::toTlsPem(ca, srvB), &serviceB, &listenerB);
    check(bServers, "B2.4：两个一次性严格双向 TLS 监听启动");
    if (!bServers) return;

    ControlledTransport transport;
    std::mutex mtxApplied;                 // 保护 apply 观察向量（apply 线程写入）
    std::vector<std::string> vApplied;
    RaftNode node(config, "node-1", &transport,
                  [&mtxApplied, &vApplied](uint64_t, const std::string &strCommand) {
                      std::lock_guard<std::mutex> lkGuard(mtxApplied);
                      vApplied.push_back(strCommand);
                      return std::string("{}");
                  },
                  []() { return std::string(); }, [](const std::string &) { return true; });
    node.start();
    b23::waitLeader(node, "B2.4 许可");

    // 成功持久提案的 dispatch 计数（日志已落盘、尚未派发）；拒绝/失败不应触发。
    std::atomic<int> nDispatched{0};
    node.setTestProposeBeforeDispatch([&nDispatched]() { nDispatched.fetch_add(1); });

    // 端点：仅节点 ID + 端口；caller 凭据在签发器上统一使用 cliA。
    std::vector<lpfixture::ProbeAppendMemberEndpoint> vMembers;
    vMembers.push_back(lpfixture::ProbeAppendMemberEndpoint{kA, listenerA.m_u16Port});
    vMembers.push_back(lpfixture::ProbeAppendMemberEndpoint{kB, listenerB.m_u16Port});

    lpfixture::ProbeAppendPermitIssuer issuer(&node, "probe-cluster", kA,
                                              b24::toTlsPem(ca, cliA), vMembers);

    // 普通路径基线：直接 propose 仍可追加（不依赖许可）。
    {
        const auto optOrdinary = node.propose(b24::putNodeCommand(kA, "baseline"));
        check(optOrdinary.has_value(), "B2.4 基线：普通 propose 仍可追加");
    }

    // 正向：签发许可并恰一次派发；apply 观察到精确字节；提交后 applied 前移。
    uint64_t u64PermitIndex = 0;
    uint64_t u64LastSuccessfulIndex = 0;  // 最后一个成功许可追加的返回索引（显式期望尾）
    std::string strPermitCommand;
    {
        strPermitCommand = b24::putNodeCommand(kA, "marker-positive");
        auto upPermit = issuer.mint(strPermitCommand, b24::mintDeadline());
        check(upPermit != nullptr, "B2.4 正向：全员肯定后签发许可");
        if (upPermit != nullptr) {
            const int nDispatchBefore = nDispatched.load();
            const auto optResult = node.proposeWithLineageProbeForTest(std::move(upPermit));
            check(optResult.has_value(), "B2.4 正向：持许可追加返回有效索引/结果");
            if (optResult.has_value()) {
                u64PermitIndex = optResult->first;
                u64LastSuccessfulIndex = optResult->first;
                b23::waitCommittedApplied(node, u64PermitIndex);
            }
            check(nDispatched.load() == nDispatchBefore + 1,
                  "B2.4 正向：成功许可恰触发一次 dispatch（落盘后派发）");
            std::lock_guard<std::mutex> lkGuard(mtxApplied);
            std::size_t nSeen = 0;
            for (const std::string &strApplied : vApplied) {
                if (strApplied == strPermitCommand) ++nSeen;
            }
            check(nSeen == 1, "B2.4 正向：许可命令被 apply 恰一次且字节精确");
        }
    }

    // 不可复用：成功消费后再提交其 moved-from（空）许可，不追加、不派发。
    {
        auto upPermit = issuer.mint(b24::putNodeCommand(kA, "marker-reuse"), b24::mintDeadline());
        check(upPermit != nullptr, "B2.4 复用：先签发一张许可");
        if (upPermit != nullptr) {
            const auto optFirst = node.proposeWithLineageProbeForTest(std::move(upPermit));
            check(optFirst.has_value(), "B2.4 复用：首次消费成功");
            if (optFirst.has_value()) u64LastSuccessfulIndex = optFirst->first;
            const int nDispatchBefore = nDispatched.load();
            const auto optAgain = node.proposeWithLineageProbeForTest(std::move(upPermit));
            check(!optAgain.has_value(), "B2.4 复用：再次提交 moved-from 许可不追加");
            check(nDispatched.load() == nDispatchBefore, "B2.4 复用：空许可不触发 dispatch");
        }
    }

    // 端点缺失：名册不含 node-2 -> 不签发。
    {
        std::vector<lpfixture::ProbeAppendMemberEndpoint> vOnlySelf = {
            lpfixture::ProbeAppendMemberEndpoint{kA, listenerA.m_u16Port}};
        lpfixture::ProbeAppendPermitIssuer partialIssuer(&node, "probe-cluster", kA,
                                                         b24::toTlsPem(ca, cliA), vOnlySelf);
        check(partialIssuer.mint(b24::putNodeCommand(kA, "marker-missing"), b24::mintDeadline()) ==
                  nullptr,
              "B2.4 端点缺失：名册不完整 -> 不签发许可");
    }

    // 端点错误（确定性）：把**期望 node-2** 的端点指向 node-1 的真实监听。严格服务端发现
    // `expected_node_id==node-2` 与本服务节点 node-1 不符（以及客户端随后核对服务器 SAN 为 node-1
    // 而非 node-2），两种不符都使探测失败 -> 不签发。这里不单独隔离“仅客户端 SAN”路径
    // （服务端先以 expected/节点不符拒绝），标签据此如实描述为“错误端点/节点不符”。
    {
        std::vector<lpfixture::ProbeAppendMemberEndpoint> vBad = vMembers;
        for (lpfixture::ProbeAppendMemberEndpoint &endpoint : vBad) {
            if (endpoint.m_strNodeId == kB) {
                endpoint.m_u16Port = listenerA.m_u16Port;  // 真实但错误的端点（期望 B 实达 A）
            }
        }
        lpfixture::ProbeAppendPermitIssuer badIssuer(&node, "probe-cluster", kA,
                                                     b24::toTlsPem(ca, cliA), vBad);
        check(badIssuer.mint(b24::putNodeCommand(kA, "marker-bad-endpoint"),
                             b24::mintDeadline()) == nullptr,
              "B2.4 端点错误：对端 SAN 不符 -> 不签发许可");
    }

    // 过期：已过截止 -> 不签发（无需睡眠）。
    {
        const auto tpPast = std::chrono::steady_clock::now() - std::chrono::milliseconds(1);
        check(issuer.mint(b24::putNodeCommand(kA, "marker-expired"), tpPast) == nullptr,
              "B2.4 过期：已过截止 -> 不签发许可（不睡眠）");
    }

    // 签发后过期（陈旧）：先签发真实许可，再用既有 forceBecomeLeaderForTest 递增 epoch（term/角色
    // 应稳定）；结算其本任期 noop 后，在**截止未过**时提交陈旧许可 -> 不追加/apply/dispatch。
    {
        const std::string strStaleCommand = b24::putNodeCommand(kA, "marker-stale");
        const auto tpDeadline = b24::mintDeadline();
        auto upStale = issuer.mint(strStaleCommand, tpDeadline);
        check(upStale != nullptr, "B2.4 陈旧：先签发真实许可");
        const RaftNode::LineageAppendContext ctxBefore = node.lineageAppendContext();
        // 本任期 noop 将落在 lastIndex+1；此时前缀全部已提交（lastIndex==commitIndex）。
        const uint64_t u64NoopIndex = node.commitIndex() + 1;
        node.forceBecomeLeaderForTest();  // 递增领导代际（追加本任期 noop）
        // 以“已知的接受索引+1（noop）”作为收敛目标，而非 applied>=current commit 的含糊判据。
        b23::waitCommittedApplied(node, u64NoopIndex);
        check(node.commitIndex() >= u64NoopIndex,
              "B2.4 陈旧：本任期 noop 已提交到已知索引");
        const RaftNode::LineageAppendContext ctxAfter = node.lineageAppendContext();
        check(ctxAfter.m_u64Term == ctxBefore.m_u64Term,
              "B2.4 陈旧：epoch 变更不改 term");
        check(ctxAfter.m_u64LeaderEpoch != ctxBefore.m_u64LeaderEpoch,
              "B2.4 陈旧：epoch 已变、term/角色集稳定");
        check(ctxAfter.m_confCommitted.m_vVoters == ctxBefore.m_confCommitted.m_vVoters &&
                  ctxAfter.m_confCommitted.m_vLearners == ctxBefore.m_confCommitted.m_vLearners,
              "B2.4 陈旧：角色集不变");
        check(std::chrono::steady_clock::now() < tpDeadline, "B2.4 陈旧：提交时截止仍未过");
        const int nDispatchBefore = nDispatched.load();
        const uint64_t u64AppliedBefore = node.appliedIndex();
        if (upStale != nullptr) {
            const auto optStale = node.proposeWithLineageProbeForTest(std::move(upStale));
            check(!optStale.has_value(), "B2.4 陈旧：过期 epoch 许可不追加（拒绝）");
        }
        check(nDispatched.load() == nDispatchBefore, "B2.4 陈旧：不触发 dispatch");
        check(node.appliedIndex() == u64AppliedBefore, "B2.4 陈旧：不推进 applied");
        {   // 陈旧命令未进入 apply。
            std::lock_guard<std::mutex> lkGuard(mtxApplied);
            bool bApplied = false;
            for (const std::string &strApplied : vApplied) {
                if (strApplied == strStaleCommand) bApplied = true;
            }
            check(!bApplied, "B2.4 陈旧：陈旧命令未被 apply");
        }
        // 正向对照：新鲜许可在当前（新 epoch）下可追加。
        auto upFresh = issuer.mint(b24::putNodeCommand(kA, "marker-fresh"), b24::mintDeadline());
        check(upFresh != nullptr, "B2.4 陈旧：新鲜许可可签发（对照）");
        if (upFresh != nullptr) {
            const auto optFresh = node.proposeWithLineageProbeForTest(std::move(upFresh));
            check(optFresh.has_value(), "B2.4 陈旧：新鲜许可可追加（对照）");
            if (optFresh.has_value()) u64LastSuccessfulIndex = optFresh->first;
        }
    }

    // 注入写入前失败：mint 成功后再装失败钩子；断言钩子命中，nullopt 来自真实持久化否决；
    // 失败后再次提交其 moved-from 许可不追加。
    {
        const std::string strFailCommand = b24::putNodeCommand(kA, "marker-fail");
        auto upPermit = issuer.mint(strFailCommand, b24::mintDeadline());
        check(upPermit != nullptr, "B2.4 写入失败：签发许可");
        if (upPermit != nullptr) {  // 钩子只在 mint 非空时安装，且使用块内短生命周期计数。
            std::atomic<bool> bHookHit{false};
            node.setTestAppendBeforePersist([&bHookHit]() {
                bHookHit.store(true);
                return false;
            });
            const int nDispatchBefore = nDispatched.load();
            const auto optFail = node.proposeWithLineageProbeForTest(std::move(upPermit));
            // 无论如何先清钩子，确保其 lambda 捕获的 bool 在离开作用域前不再被调用。
            node.setTestAppendBeforePersist({});
            check(!optFail.has_value(), "B2.4 写入失败：持久化失败 -> 不返回索引");
            check(bHookHit.load(), "B2.4 写入失败：失败钩子确实命中（真实持久化否决）");
            check(nDispatched.load() == nDispatchBefore, "B2.4 写入失败：不触发 dispatch");
            const auto optAgain = node.proposeWithLineageProbeForTest(std::move(upPermit));
            check(!optAgain.has_value(), "B2.4 写入失败：再次提交 moved-from 许可不追加");
        }
    }

    const std::string strOrdC = b24::putNodeCommand(kA, "marker-mixed-c");
    const std::string strOrdD = b24::putNodeCommand(kA, "marker-mixed-d");
    // 混合批次（复用 P3 的派发闸门，无新源缝）：牺牲批占住闸门；随后排队 [普通 C, 陈旧许可,
    // 普通 D]。释放后：批1=牺牲(1/1)，批2=普通C+普通D（陈旧按许可不符被逐条滤掉）。
    // 断言：索引按序连续（牺牲 k、C k+1、D k+2，陈旧无索引）；指标 2 批 / 3 条目。
    {
        // 先制造陈旧：签发真实许可后 bump epoch 并结算其本任期 noop（写入发生在取基线之前）。
        const std::string strStale2 = b24::putNodeCommand(kA, "marker-mixed-stale");
        const auto tpPermitDeadline = b24::mintDeadline();
        auto upStale2 = issuer.mint(strStale2, tpPermitDeadline);
        const bool bMinted = upStale2 != nullptr;
        check(bMinted, "B2.4 混合：签发将被陈旧的许可");
        const auto ctxBefore = node.lineageAppendContext();
        const uint64_t u64Noop2 = node.commitIndex() + 1;
        node.forceBecomeLeaderForTest();
        b23::waitCommittedApplied(node, u64Noop2);
        const auto ctxAfter = node.lineageAppendContext();
        check(ctxAfter.m_u64ConfPendingIndex == 0 && ctxAfter.m_u64Term == ctxBefore.m_u64Term &&
                  ctxAfter.m_u64LeaderEpoch != ctxBefore.m_u64LeaderEpoch,
              "B2.4 混合：epoch 已变、任期不变且无在途配置");

        const int64_t i64BatchesBefore = p3::counter(p3::kMetricAppendBatches);
        const int64_t i64EntriesBefore = p3::counter(p3::kMetricAppendedEntries);

        // 闸门：第一笔可持久批"已落盘、尚未派发"时阻塞；RAII 保证一定放行。
        std::mutex mtxGate;
        std::condition_variable cvGate;
        bool bGateOpen = false;
        bool bGateEntered = false;
        node.setTestProposeBeforeDispatch([&] {
            std::unique_lock<std::mutex> lkGate(mtxGate);
            bGateEntered = true;
            cvGate.notify_all();
            cvGate.wait(lkGate, [&] { return bGateOpen; });
        });
        struct GateGuard {
            std::mutex &m_mtx;
            std::condition_variable &m_cv;
            bool &m_bOpen;
            ~GateGuard() {
                {
                    std::lock_guard<std::mutex> lkGuard(m_mtx);
                    m_bOpen = true;
                }
                m_cv.notify_all();
            }
        } gateGuard{mtxGate, cvGate, bGateOpen};

        // 牺牲批（普通命令）先单独成批并占住闸门。
        const std::string strSacrificial = b24::putNodeCommand(kA, "marker-mixed-sacrificial");
        std::optional<std::pair<uint64_t, std::string>> optSacrificial;
        std::thread tSacrificial([&] { optSacrificial = node.propose(strSacrificial); });
        bool bEntered = false;
        {
            std::unique_lock<std::mutex> lkGate(mtxGate);
            bEntered = cvGate.wait_for(lkGate, std::chrono::seconds(5),
                                       [&] { return bGateEntered; });
        }
        check(bEntered, "B2.4 混合：派发闸门已进入（牺牲批已落盘、未派发）");

        // 排队：普通 C、陈旧许可、普通 D。
        std::optional<std::pair<uint64_t, std::string>> optC;
        std::optional<std::pair<uint64_t, std::string>> optD;
        std::optional<std::pair<uint64_t, std::string>> optStale;
        const auto tpQueueDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        const auto fnWaitQueued = [&](std::size_t nExpected) {
            while (std::chrono::steady_clock::now() < tpQueueDeadline) {
                if (node.proposeWaitingForTest() == nExpected) return true;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            return false;
        };
        std::thread tC, tStale, tD;
        bool bQueued = false;
        if (bEntered && bMinted) {
            tC = std::thread([&] { optC = node.propose(strOrdC); });
            if (fnWaitQueued(1)) {
                tStale = std::thread([&] {
                    optStale = node.proposeWithLineageProbeForTest(std::move(upStale2));
                });
                if (fnWaitQueued(2)) {
                    tD = std::thread([&] { optD = node.propose(strOrdD); });
                    bQueued = fnWaitQueued(3);
                }
            }
        }
        check(bQueued, "B2.4 混合：按普通 C、陈旧许可、普通 D 顺序入队");
        check(std::chrono::steady_clock::now() < tpPermitDeadline,
              "B2.4 混合：放行前陈旧许可的截止仍未过");

        // 放行并 join（无论前面断言如何都放行，避免阻塞线程）。
        {
            std::lock_guard<std::mutex> lkGate(mtxGate);
            bGateOpen = true;
        }
        cvGate.notify_all();
        tSacrificial.join();
        if (tC.joinable()) tC.join();
        if (tStale.joinable()) tStale.join();
        if (tD.joinable()) tD.join();
        // 恢复为计数钩子（此前用于 dispatch 计数），并清空闸门 lambda 捕获。
        node.setTestProposeBeforeDispatch([&nDispatched]() { nDispatched.fetch_add(1); });

        if (bEntered && bQueued && optSacrificial.has_value() && optC.has_value() &&
            optD.has_value()) {
            const uint64_t u64Sacrificial = optSacrificial->first;
            check(!optStale.has_value(), "B2.4 混合：陈旧许可在同批被拒（无索引）");
            check(optC->first == u64Sacrificial + 1 && optD->first == u64Sacrificial + 2,
                  "B2.4 混合：普通 C/D 索引紧接牺牲批且按序连续");
            check(p3::counter(p3::kMetricAppendBatches) == i64BatchesBefore + 2,
                  "B2.4 混合：共 2 个 append 批（牺牲批 + 混合批）");
            check(p3::counter(p3::kMetricAppendedEntries) == i64EntriesBefore + 3,
                  "B2.4 混合：共 3 条目（牺牲 + C + D；陈旧被滤除）");
            // 最终成功索引更新为 D。
            if (optD.has_value()) u64LastSuccessfulIndex = optD->first;
        } else {
            check(false, "B2.4 混合：未能构造同批排队（不作混合批次结论）");
            if (optD.has_value()) u64LastSuccessfulIndex = optD->first;
            if (optC.has_value() && !optD.has_value()) u64LastSuccessfulIndex = optC->first;
        }
    }

    // 结算到“最后一个成功追加返回的索引”：此后不应再有新条目。
    b23::waitCommittedApplied(node, u64LastSuccessfulIndex);
    check(node.commitIndex() == u64LastSuccessfulIndex,
          "B2.4 结算：commitIndex 恰等于最后一个成功追加索引（无额外提交条目）");
    const uint64_t u64ExpectedLastIndex = u64LastSuccessfulIndex;
    node.stop();

    // 停止后只读核对：扫描所有保留条目，恰有一个正向标记、零个被拒标记；末条索引等于期望；无缺口。
    {
        RaftLog logReopen(config, "node-1");
        logReopen.openReadOnly();
        const uint64_t u64Snapshot = logReopen.snapshotIndex();
        const uint64_t u64Last = logReopen.lastIndex();
        check(u64Last == u64ExpectedLastIndex, "B2.4 持久：重开 lastIndex 等于期望最终尾");
        std::size_t nPositive = 0;
        std::size_t nRejected = 0;
        bool bNoGap = true;
        for (uint64_t u64Index = u64Snapshot + 1; u64Index <= u64Last; ++u64Index) {
            const auto optEntry = logReopen.entryAt(u64Index);
            if (!optEntry.has_value()) {
                bNoGap = false;
                break;
            }
            if (optEntry->m_strPayload == strPermitCommand) ++nPositive;
            // 被拒/失败/陈旧命令都不得进入持久日志。
            if (optEntry->m_strPayload.find("marker-stale") != std::string::npos ||
                optEntry->m_strPayload.find("marker-mixed-stale") != std::string::npos ||
                optEntry->m_strPayload.find("marker-fail") != std::string::npos ||
                optEntry->m_strPayload.find("marker-bad-endpoint") != std::string::npos ||
                optEntry->m_strPayload.find("marker-expired") != std::string::npos) {
                ++nRejected;
            }
        }
        check(bNoGap, "B2.4 持久：重开日志在 (snapshotIndex, lastIndex] 无缺口");
        check(nPositive == 1, "B2.4 持久：正向许可命令在保留日志中恰出现一次");
        // 正向记录精确落在许可返回索引处。
        if (u64PermitIndex != 0) {
            const auto optPositive = logReopen.entryAt(u64PermitIndex);
            check(optPositive.has_value() && optPositive->m_strPayload == strPermitCommand,
                  "B2.4 持久：正向许可命令精确落在返回索引处");
        }
        check(nRejected == 0, "B2.4 持久：被拒/失败/陈旧标记均未持久化");
        if (u64ExpectedLastIndex >= 2) {
            const auto optC = logReopen.entryAt(u64ExpectedLastIndex - 1);
            const auto optD = logReopen.entryAt(u64ExpectedLastIndex);
            check(optC.has_value() && optC->m_strPayload == strOrdC &&
                      optD.has_value() && optD->m_strPayload == strOrdD,
                  "B2.4 持久：两条普通命令按入队顺序占用连续尾索引");
        }
        logReopen.close();
    }
}
#endif  // SP_HAVE_NODE_RPC

int runEngineRaftMembershipUnitTests(const fs::path &pathRoot) {
    testMembershipCatchupHardExit(pathRoot);
    testMembershipCatchupMultipleConfigurations(pathRoot);
    testRaftMembershipChange(pathRoot);
    testRaftRestartKeepsNewerCommittedConfAfterInlineSnapshot(pathRoot);
    testRaftMembershipRejectsCompoundChange(pathRoot);
    testRaftMembershipPromoteRequiresCatchUp(pathRoot);
    testMembershipChangeRequiresAllVotersNewVersion(pathRoot);
    testMembershipRemoveOfflineVoterPassesVersionGate(pathRoot);
    testMembershipSnapshotConfBoundaryInvariant(pathRoot);
    testRaftEvictionWindow(pathRoot);
    testRaftConfStateSeedAndDrift(pathRoot);
    testMembershipSnapshotCarriesConf(pathRoot);
    // P3：append 预检只滤精确 cv=13（真实在途成员配置），cv11/cv12 与混合批次照旧。
    testProposeRejectsCv13DuringPendingConf(pathRoot);
    testProposeMixedBatchFiltersOnlyCv13(pathRoot);
    // P5：设种策略、持久化角色权威与本地资格围栏。
    testRaftAutomaticBlankMultiNodeRefusedThenBootstrap(pathRoot);
    testRaftJoinLearnerSeedRoles(pathRoot);
    testRaftSeededRestartKeepsDurableRoles(pathRoot);
    testRaftLocalEligibilityFencedUntilConfCommitted(pathRoot);
    testRaftMembershipReplacementGuardRejects(pathRoot);
    testRaftProposeMembershipExpectedConfIndexAndHandoffDurability(pathRoot);
    // P4 B2.3：lineageProbeTokenMatchesForTest 的 scratch 判据（仅测试缝）。
    testLineageProbeTokenMatchesScratch(pathRoot);
#ifdef SP_HAVE_NODE_RPC
    // P4 B2.4：探测许可签发 + proposeWithLineageProbeForTest（仅测试）。
    testLineageProbeAppendPermitScratch(pathRoot);
#endif
    std::cout << (g_nEngineFailures == 0 ? "引擎全部通过" : "引擎存在失败") << ": "
              << g_nEngineChecks << " 项检查，失败 " << g_nEngineFailures << " 项\n";
    return g_nEngineFailures;
}

int main(int nArgc, char **ppszArgv) {
    if (nArgc == 3 && std::string(ppszArgv[1]) == "--membership-append-crash") {
        return runMembershipAppendCrashChild(fs::path(ppszArgv[2]));
    }
    // 子进程模式（testTickerFailStopRealExitCode 会以本二进制重入）：必须在任何用例之前判断。
    if (const char *szFailStopRoot = std::getenv("SP_ENGINE_UNIT_TICKER_FAILSTOP");
        szFailStopRoot != nullptr && *szFailStopRoot != '\0') {
        return runEngineUnitTickerFailStopChild(std::filesystem::path(szFailStopRoot));
    }
    // 现场预置入口：命中环境变量时只写现场并退出（python 集成用例的调用方式）。
    if (seedLegacyProjectsForTest()) {
        return 0;
    }
    if (seedRepairSnapshotForTest()) {
        return 0;
    }
    if (seedLegacyManifestForTest()) {
        return 0;
    }
    const char *szRoot = std::getenv("SP_ENGINE_UNIT_ROOT");
    const std::filesystem::path pathRoot =
        (szRoot != nullptr && *szRoot != '\0') ? std::filesystem::path(szRoot)
                                               : std::filesystem::path("/tmp/sp-engine-unit");
    return runEngineRaftMembershipUnitTests(pathRoot) == 0 ? 0 : 1;
}
