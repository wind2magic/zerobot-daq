// Raft 核心协议：选举、ReadIndex、check-quorum、AppendEntries、RPC 接线（引擎单测，P0-6 按域拆分，纯机械搬移）。
// 测试函数体逐字未改；共享 fixture 见 tests/support/（offline_fixtures 依次包含
// support 与 fixtures）。
#include "support/engine_unit_offline_fixtures.h"
#include "support/engine_unit_entrypoints.h"

#include <array>
#include <future>
#include <map>
#include <memory>
#include <rocksdb/db.h>
#include <rocksdb/perf_context.h>
#include <rocksdb/perf_level.h>
#include <stdexcept>
#include <thread>

#ifdef SP_HAVE_NODE_RPC
#include <grpcpp/grpcpp.h>
#include "engine.grpc.pb.h"
#endif


// 缺陷 6（疑似，本次确认）：新 Leader 选出后没有追加当前任期的 no-op。
// commitIndex 只能由"当前任期且多数派匹配"的条目推进，因此从当选到第一条客户端
// 写入之间 commitIndex 停在旧值，选举窗口内的读可能返回旧状态。
void testRaftLeaderAppendsNoopOnElection(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "raft-noop");
    sp::Config config = makeEngineConfig(pathRoot / "raft-noop");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};

    std::vector<std::string> vApplied;
    RaftNode node(config, "node-1", nullptr,
                  [&vApplied](uint64_t, const std::string &strCommand) {
                      vApplied.push_back(strCommand);
                      return std::string("{}");
                  },
                  []() { return std::string(); },
                  [](const std::string &) { return true; });
    node.setPeers({"node-1"});
    node.start();

    // tick 由上层驱动（引擎用独立线程每 20ms 调一次）；这里手动驱动。
    for (int nWaited = 0; nWaited < 4000 && !node.isLeader(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.isLeader(), "单节点集群选举出 Leader");
    for (int nWaited = 0; nWaited < 4000 && node.appliedIndex() < 1; nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.commitIndex() >= 1,
          "选举后立即追加并提交本任期 no-op（commitIndex 不再停在旧值）");
    check(node.appliedIndex() >= 1, "no-op 已施加到状态机");
    check(!vApplied.empty() && vApplied.front().find("noop") != std::string::npos,
          "施加到状态机的第一条命令就是 no-op");
    node.stop();
}

// 缺陷 6 的**故障转移等价场景**（本环境无 gRPC，无法起多节点集群，因此在
// Raft 层直接构造"上一任 Leader 已复制到多数派但未提交"的日志状态）：
// 日志里只有旧任期的未提交条目。新 Leader 若不追加本任期 no-op，
// advanceCommitIndex 永远找不到"当前任期且多数派匹配"的条目，commitIndex 无法
// 前进，状态机就一直看不到这条已复制到多数派的条目——这正是选举窗口内读陈旧
// 数据的成因。单节点即可判定这个不变量（多数派=自身）。
void testRaftLeaderUnlocksOldTermEntries(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-unlock";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};

    // 预置：日志中已有旧任期（term 5）且未提交的条目。
    {
        RaftLog log(config, "node-1");
        log.open();
        log.setCurrentTerm(5);
        LogEntry legacy;
        legacy.m_u64Term = 5;
        legacy.m_u64Index = 1;
        legacy.m_strPayload = "{\"op\":\"legacy-uncommitted\"}";
        check(log.append({legacy}), "预置旧任期未提交条目成功");
        log.close();
    }

    std::vector<std::string> vApplied;
    RaftNode node(config, "node-1", nullptr,
                  [&vApplied](uint64_t, const std::string &strCommand) {
                      vApplied.push_back(strCommand);
                      return std::string("{}");
                  },
                  []() { return std::string(); },
                  [](const std::string &) { return true; });
    node.setPeers({"node-1"});
    node.start();

    for (int nWaited = 0; nWaited < 6000 && (node.appliedIndex() < 1 || !node.isLeader());
         nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.isLeader(), "带旧任期未提交条目的节点仍能选举出 Leader");
    check(node.appliedIndex() >= 1, "选举后的 no-op 让 commitIndex 前进、状态机追平");
    bool bLegacyApplied = false;
    bool bNoopApplied = false;
    for (const std::string &strCommand : vApplied) {
        if (strCommand.find("legacy-uncommitted") != std::string::npos) {
            bLegacyApplied = true;
        }
        if (strCommand.find("noop") != std::string::npos) {
            bNoopApplied = true;
        }
    }
    check(bNoopApplied, "本任期 no-op 已提交并施加");
    check(bLegacyApplied, "旧任期未提交条目在选举后被提交并施加（全程无客户端写入）");
    node.stop();
}

void testRaftStaleCandidateCannotPostponeElection(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-stale-candidate-election";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-2";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
    {
        RaftLog log(config, "node-2");
        log.open();
        log.setTermAndVote(2, "");
        LogEntry entry;
        entry.m_u64Term = 2;
        entry.m_u64Index = 1;
        entry.m_strPayload = "{\"op\":\"noop\"}";
        check(log.append({entry}), "落后候选人：预置较新的日志");
        log.close();
    }
    ControlledTransport transport;
    RaftNode node(config, "node-2", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  []() { return std::string(); },
                  [](const std::string &) { return true; });
    node.setPeers(config.m_vClusterNodes);
    node.start();
    const int64_t i64Deadline = node.electionDeadlineForTest();
    std::this_thread::sleep_until(std::chrono::steady_clock::time_point(
        std::chrono::milliseconds(i64Deadline + 1)));
    RequestVoteArgs args;
    args.m_strCandidateId = "node-1";
    args.m_u64Term = 3;
    args.m_u64LastLogIndex = 0;
    args.m_u64LastLogTerm = 0;
    const auto optReply = node.handleRequestVote(args);
    check(optReply.has_value() && !optReply->m_bVoteGranted && node.currentTerm() == 3,
          "落后候选人：采纳更高任期但拒绝较旧日志");
    check(node.electionDeadlineForTest() == i64Deadline,
          "落后候选人：拒票不能延后已到期的选举");
    node.tick();
    check(node.isLeader() && node.currentTerm() == 4,
          "落后候选人：日志较新的节点仍能立即竞选并当选");
    node.stop();
}

// ReadIndex 读取边界：Leader 多数派确认后，状态机必须应用到读取边界才
// 能放行读。仅注入一次瞬时 apply 失败即可复现旧行为——多数派确认通过、状态机尚未
// 追平，读却被放行，返回已提交但未恢复的旧状态。
// 本用例确定性覆盖：apply 首次失败时 readIndex() 必须返回 false（拒绝），
// 后续重试追平后必须返回 true（不误拦）。
void testRaftReadIndexWaitsForApplyBoundary(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-readindex-apply";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};

    // 预置：索引1 已应用，索引2 已提交但日志里存在（模拟"重启后待重放"）。
    {
        RaftLog log(config, "node-1");
        log.open();
        LogEntry entryFirst;
        entryFirst.m_u64Term = 1;
        entryFirst.m_u64Index = 1;
        entryFirst.m_strPayload = "applied";
        check(log.append({entryFirst}), "读取边界：预置索引1日志");
        LogEntry entrySecond;
        entrySecond.m_u64Term = 1;
        entrySecond.m_u64Index = 2;
        entrySecond.m_strPayload = "pending";
        check(log.append({entrySecond}), "读取边界：预置索引2日志");
        check(log.setLastApplied(1), "读取边界：已应用边界为 1");
        log.close();
    }

    // apply 在 bBlockApply 为真时持续失败：提交索引（由 tick/advanceCommitIndex 推进）
    // 会超过已应用索引，精确制造"已提交但状态机未追平"的读取窗口。
    bool bBlockApply = true;
    RaftNode node(config, "node-1", nullptr,
                  [&](uint64_t, const std::string &) -> std::string {
                      if (bBlockApply) {
                          throw std::runtime_error("transient apply failure");
                      }
                      return std::string("{}");
                  },
                  []() { return std::string(); },
                  [](const std::string &) { return true; });
    node.setPeers({"node-1"});
    node.start();

    for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.isLeader(), "读取边界：单节点选举出 Leader");
    // 驱动到 commitIndex 至少覆盖预置的索引2：apply 持续失败，lastApplied 停在 1。
    for (int nWaited = 0; nWaited < 6000 && node.commitIndex() < 2; nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.commitIndex() >= 2, "读取边界：提交索引推进到至少 2");
    check(node.appliedIndex() < node.commitIndex(),
          "读取边界：构造出状态机落后于提交索引的窗口（applied < commit）");

    // 落后窗口内读：readIndex 必须拒绝（不得放行已提交但未恢复的旧状态）。
    check(!node.readIndex(),
          "读取边界：状态机落后于提交索引时 readIndex 必须拒绝");

    // 放行 apply 并重试：状态机追平后读取必须放行（不误拦）。
    bBlockApply = false;
    bool bReadAfterCatchUp = false;
    for (int nWaited = 0; nWaited < 4000; nWaited += 20) {
        node.tick();
        bReadAfterCatchUp = node.readIndex();
        if (bReadAfterCatchUp) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(bReadAfterCatchUp && node.appliedIndex() >= node.commitIndex(),
          "读取边界：状态机追平后 readIndex 放行（不误拦）");
    node.stop();
}

void testRaftReadIndexFailsIfLeadershipChangesMidRead(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-readindex-identity";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};

    ControlledTransport transport;
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  []() { return std::string(); },
                  [](const std::string &) { return true; });
    node.setPeers({"node-1", "node-2", "node-3"});
    // 测试缝：在 (a) 通过之后、最终 quorum 轮之前，模拟"另一线程在此窗口推进任期
    // 并重新选举"——先退位到更高任期，再让本节点在新任期重新当选（领导代际递增）。
    // 这样最终轮在**新**身份下发出，而本次读取绑定的是**旧**身份：读取必须失败。
    // 若只退位不重选，角色检查即可拦下，无法检验"必须绑定同一领导代际"这一约束。
    node.setTestReadAfterCommitCheck([&node]() {
        RequestVoteArgs args;
        args.m_u64Term = node.currentTerm() + 5;
        args.m_strCandidateId = "node-2";
        args.m_u64LastLogIndex = 0;
        args.m_u64LastLogTerm = 0;
        (void)node.handleRequestVote(args);  // 退位到更高任期
        node.forceBecomeLeaderForTest();     // 在新任期重新当选（领导代际 +1）
    });
    node.start();
    for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.isLeader(), "读取身份：三节点选举出 Leader");
    // 等本任期 no-op 提交（(a) 条件成立，缝才会被触发）。
    for (int nWaited = 0; nWaited < 6000 && node.commitIndex() == 0; nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.commitIndex() > 0, "读取身份：本任期已有已提交条目");

    check(!node.readIndex(),
          "读取身份：(a)→quorum 窗口内退位并重新当选时 readIndex 必须失败"
          "（不得跨领导代际成功）");
    // 缝内已重新当选：节点仍是 Leader，但已是**新**领导代际，故上面必须失败。
    check(node.isLeader(), "读取身份：缝内已在更高任期重新当选（确认缝生效）");
    node.stop();
}

// ReadIndex 新鲜性：读取开始**之前**派发、读取期间才合并的应答不能确认本次读取。
// 判别性：撤销"作业序号屏障"（回到按 lastAck 合并时刻计数）后，被测试钩子挡住的
// 预读取应答在读取开始后才返回，其合并时刻晚于读取起点 → 多数派（自身 + 该 peer）
// 成立 → readIndex 会错误地返回 true。修复后该应答的作业序号 <= 屏障，必须被排除，
// 而读取期间的新派发一律得不到应答 → 读取必须失败。
void testRaftReadIndexRejectsStalePreReadAck(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-readindex-stale-ack";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};

    ControlledTransport transport;
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  []() { return std::string(); },
                  [](const std::string &) { return true; });
    node.setPeers({"node-1", "node-2", "node-3"});
    node.start();
    for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.isLeader(), "读取新鲜性：三节点选举出 Leader");
    for (int nWaited = 0; nWaited < 6000 && node.commitIndex() == 0; nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.commitIndex() > 0, "读取新鲜性：本任期 no-op 已提交");

    // 让下一轮复制在传输层阻塞：该作业在读取开始前派发，应答在读取期间才返回。
    std::atomic<bool> bHookEntered{false};
    std::atomic<bool> bRelease{false};
    transport.setOnAppendHook([&bHookEntered, &bRelease]() {
        bHookEntered.store(true);
        while (!bRelease.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });
    for (int nWaited = 0; nWaited < 2000 && !bHookEntered.load(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(bHookEntered.load(), "读取新鲜性：读取前的复制作业已在传输层阻塞");
    // 读取期间不再建立任何新鲜应答：新派发的作业一律收不到回复。
    transport.setDropReplies(true);

    std::atomic<bool> bBarrierReached{false};
    node.setTestReadAfterBarrier([&bBarrierReached]() { bBarrierReached.store(true); });
    bool bReadAllowed = true;
    std::thread threadRead([&node, &bReadAllowed]() { bReadAllowed = node.readIndex(); });
    for (int nWaited = 0; nWaited < 2000 && !bBarrierReached.load(); nWaited += 10) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(bBarrierReached.load(), "读取新鲜性：读取已捕获屏障并进入 quorum 轮");
    bRelease.store(true);  // 释放读取开始前派发的旧应答
    threadRead.join();

    check(!bReadAllowed,
          "读取新鲜性：读取开始前派发的应答不得确认本次读取（旧实现会放行）");
    node.stop();
}

// ReadIndex 端到端（进程内三节点真实 RaftNode）：旧 Leader 的一条应答在分区前已
// 产生、读取开始后才被合并；同时新多数派已选出新 Leader 并提交 value=1。旧 Leader
// 必须拒读，且其状态仍是旧值。撤销"作业序号屏障"（回到按 lastAck 合并时刻计数）后
// 旧应答会被当成本次读取的多数派确认，readIndex 返回 true——本用例即判据。
void testRaftReadIndexRejectsStaleClusterAck(const fs::path &pathRoot) {
    using namespace sp::engine;
    struct ClusterNetwork {
        std::map<std::string, RaftNode *> m_mapNodes;
        std::atomic<bool> m_bPartition{false};
        std::atomic<bool> m_bCaptured{false};
        std::atomic<bool> m_bRelease{false};
    };
    // 进程内受控网络：分区后 node-1 与其余节点互相不可达；node-1→node-2 的**首条**
    // 应答在"已经由对端产生、尚未合并"的窗口里被挂起，模拟本地调度延迟。
    class ClusterTransport final : public RaftTransport {
    public:
        ClusterTransport(ClusterNetwork &net, std::string strSelf)
            : m_net(net), m_strSelf(std::move(strSelf)) {}

        std::optional<RequestVoteReply> requestVote(
            const std::string &strPeerId, const RequestVoteArgs &args) override {
            if (blocked(strPeerId)) {
                return std::nullopt;
            }
            return m_net.m_mapNodes.at(strPeerId)->handleRequestVote(args);
        }
        std::optional<AppendEntriesReply> appendEntries(
            const std::string &strPeerId, const AppendEntriesArgs &args) override {
            if (m_net.m_bPartition.load() && m_strSelf == "node-1" &&
                strPeerId == "node-2" && !m_net.m_bCaptured.exchange(true)) {
                auto optReply = m_net.m_mapNodes.at(strPeerId)->handleAppendEntries(args);
                while (!m_net.m_bRelease.load()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                return optReply;
            }
            if (blocked(strPeerId)) {
                return std::nullopt;
            }
            return m_net.m_mapNodes.at(strPeerId)->handleAppendEntries(args);
        }
        std::optional<InstallSnapshotReply> installSnapshot(
            const std::string &, uint64_t, const std::string &, uint64_t, uint64_t,
            const std::string &) override {
            return std::nullopt;
        }

    private:
        bool blocked(const std::string &strPeerId) const {
            return m_net.m_bPartition.load() &&
                   (m_strSelf == "node-1" || strPeerId == "node-1");
        }

        ClusterNetwork &m_net;
        std::string m_strSelf;
    };

    const fs::path pathCluster = pathRoot / "raft-readindex-cluster";
    fs::remove_all(pathCluster);
    ClusterNetwork net;
    std::array<std::atomic<int>, 3> vValues{};
    std::array<std::unique_ptr<ClusterTransport>, 3> vTransports;
    std::array<std::unique_ptr<RaftNode>, 3> vNodes;
    for (int i = 0; i < 3; ++i) {
        const std::string strId = "node-" + std::to_string(i + 1);
        sp::Config config = makeEngineConfig(pathCluster / strId);
        config.m_strNodeId = strId;
        config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
        vTransports[i] = std::make_unique<ClusterTransport>(net, strId);
        vNodes[i] = std::make_unique<RaftNode>(
            config, strId, vTransports[i].get(),
            [&vValues, i](uint64_t, const std::string &strCommand) {
                if (strCommand == "value=1") {
                    vValues[i].store(1);
                }
                return std::string("{}");
            },
            []() { return std::string(); }, [](const std::string &) { return true; });
        net.m_mapNodes[strId] = vNodes[i].get();
        vNodes[i]->setPeers(config.m_vClusterNodes);
    }
    for (auto &upNode : vNodes) {
        upNode->start();
    }
    for (int nWaited = 0;
         nWaited < 6000 && (!vNodes[0]->isLeader() || vNodes[0]->appliedIndex() == 0);
         nWaited += 10) {
        vNodes[0]->tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(vNodes[0]->isLeader() && vNodes[0]->appliedIndex() > 0,
          "集群新鲜性：node-1 当选并提交本任期 no-op");

    // 分区：node-1 与其余节点失联；旧 Leader 的 ticker 不再推进（模拟被暂停），
    // 其余两个 voter 正常竞选。先制造一条"已产生、未合并"的 node-2 应答。
    net.m_bPartition.store(true);
    for (int nWaited = 0; nWaited < 2000 && !net.m_bCaptured.load(); nWaited += 5) {
        vNodes[0]->tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    check(net.m_bCaptured.load(), "集群新鲜性：旧 Leader 的应答已在合并前被挂起");

    int nNewLeader = -1;
    for (int nWaited = 0; nWaited < 6000 && nNewLeader < 0; nWaited += 10) {
        vNodes[1]->tick();
        vNodes[2]->tick();
        for (int k = 1; k < 3; ++k) {
            if (vNodes[k]->isLeader() && vNodes[k]->appliedIndex() > 1) {
                nNewLeader = k;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(nNewLeader >= 0, "集群新鲜性：新多数派选出新任期 Leader");
    bool bNewWriteCommitted = false;
    if (nNewLeader >= 0) {
        bNewWriteCommitted = vNodes[nNewLeader]->propose("value=1").has_value();
    }
    check(bNewWriteCommitted, "集群新鲜性：新 Leader 已提交 value=1");
    check(nNewLeader >= 0 && vValues[nNewLeader].load() == 1,
          "集群新鲜性：新 Leader 状态机已施加 value=1");

    bool bOldReadAllowed = true;
    if (bNewWriteCommitted) {
        std::future<bool> futureRead =
            std::async(std::launch::async, [&vNodes]() { return vNodes[0]->readIndex(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
        net.m_bRelease.store(true);  // 释放读取开始前产生的旧应答
        bOldReadAllowed = futureRead.get();
    }
    check(!bOldReadAllowed,
          "集群新鲜性：新 Leader 写入后旧 Leader 必须拒读（旧实现会放行旧状态）");
    check(vValues[0].load() == 0, "集群新鲜性：旧 Leader 状态仍是 value=0（未看到新写入）");
    net.m_bRelease.store(true);
    for (auto &upNode : vNodes) {
        upNode->stop();
    }
}

// propose 必须绑定原日志身份。追加后、复制返回前节点退位/重选（同索引
// 可能被替换），propose 必须返回失败，绝不把替代命令的结果当成功确认。
// 故障必须发生在目标命令获得多数派确认之前，并单独断言故障确已触发。
void testRaftProposeFailsIfLeadershipChangesMidReplication(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-propose-identity";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};

    class ProposeIdentityTransport final : public ControlledTransport {
    public:
        RaftNode *m_pNode = nullptr;
        std::mutex m_mtxStepDown;
        bool m_bSteppedDown = false;

        std::optional<AppendEntriesReply> appendEntries(
            const std::string &strPeerId, const AppendEntriesArgs &argsAppend) override {
            // 所有携带目标命令的 RPC 都须先完成退位；单个 peer 的回调不能阻止
            // 另一个 peer 抢先确认多数派，旧 no-op/心跳也不能提前消耗故障点。
            const bool bHasProbe = std::any_of(argsAppend.m_vEntries.begin(), argsAppend.m_vEntries.end(),
                [](const LogEntry &entry) { return entry.m_strPayload == "{\"op\":\"identity_probe\"}"; });
            if (bHasProbe) {
                std::lock_guard<std::mutex> lkGuard(m_mtxStepDown);
                if (!m_bSteppedDown) {
                    RequestVoteArgs argsVote;
                    argsVote.m_u64Term = m_pNode->currentTerm() + 5;
                    argsVote.m_strCandidateId = "node-3";
                    argsVote.m_u64LastLogIndex = 0;
                    argsVote.m_u64LastLogTerm = 0;
                    (void)m_pNode->handleRequestVote(argsVote);
                    m_bSteppedDown = true;
                }
            }
            return ControlledTransport::appendEntries(strPeerId, argsAppend);
        }
    } transport;
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{\"ok\":true}"); },
                  []() { return std::string(); },
                  [](const std::string &) { return true; });
    transport.m_pNode = &node;
    node.setPeers({"node-1", "node-2", "node-3"});
    node.start();
    for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.isLeader(), "propose 身份：三节点选举出 Leader");

    const uint64_t u64BumpedTerm = node.currentTerm() + 5;
    const auto optResult = node.propose("{\"op\":\"identity_probe\"}");
    check(node.currentTerm() == u64BumpedTerm && !node.isLeader(),
          "propose 身份：目标命令复制期间确实发生退位");
    check(!optResult.has_value(),
          "propose 身份：复制期间退位/重选时 propose 必须返回失败（不得确认替代命令）");
    node.stop();
}

void testRaftAppendIdentityRejectsStale(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-append-identity";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};

    RaftNode node(config, "node-1", nullptr,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  []() { return std::string(); },
                  [](const std::string &) { return true; });
    node.setPeers({"node-1"});
    node.start();
    for (int nWaited = 0; nWaited < 4000 && !node.isLeader(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.isLeader(), "追加身份：单节点选举出 Leader");
    for (int nWaited = 0; nWaited < 4000 && node.appliedIndex() < 1; nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    const RaftNode::LineageAppendContext ctx = node.lineageAppendContext();
    check(ctx.m_bIsLeader && ctx.m_confCommitted.m_bSeeded,
          "追加身份：Leader 身份与已提交配置可见");
    const RaftNode::AppendIdentity identity{
        ctx.m_u64Term, ctx.m_u64LeaderEpoch,
        ctx.m_confCommitted.m_u64CommittedIndex};
    const uint64_t u64Before = node.lastLogIndexForTest();

    RaftNode::AppendIdentity staleTerm = identity;
    staleTerm.m_u64Term = identity.m_u64Term + 1;
    const auto optStaleTerm =
        node.propose(R"({"op":"identity_term_probe"})", nullptr, false, &staleTerm);
    check(!optStaleTerm.has_value() && node.lastLogIndexForTest() == u64Before,
          "追加身份：旧 term 不占索引");

    RaftNode::AppendIdentity staleEpoch = identity;
    staleEpoch.m_u64LeaderEpoch = identity.m_u64LeaderEpoch + 1;
    const auto optStaleEpoch =
        node.propose(R"({"op":"identity_epoch_probe"})", nullptr, false, &staleEpoch);
    check(!optStaleEpoch.has_value() && node.lastLogIndexForTest() == u64Before,
          "追加身份：旧领导代际不占索引");

    RaftNode::AppendIdentity staleConf = identity;
    staleConf.m_u64ConfIndex = identity.m_u64ConfIndex + 1;
    const auto optStaleConf =
        node.propose(R"({"op":"identity_conf_probe"})", nullptr, false, &staleConf);
    check(!optStaleConf.has_value() && node.lastLogIndexForTest() == u64Before,
          "追加身份：配置索引不符不占索引");

    const auto optOk =
        node.propose(R"({"op":"identity_ok_probe"})", nullptr, false, &identity);
    check(optOk.has_value() && node.lastLogIndexForTest() == u64Before + 1,
          "追加身份：匹配的 term/epoch/conf 才追加");
    node.stop();
}

void testRaftProposeAppendDispositionAndReconcile(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-propose-disposition";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};

    const std::string strBegin =
        cmd::encodeBeginAssemble("upload-disposition", "proj-disposition", 123, "node-1");
    const std::string strPlain =
        cmd::encodeBeginAssemble("upload-plain", "proj-disposition", 456, "node-1");
    const std::string strNoAppend = R"({"op":"append_false_probe"})";
    std::atomic<int> nBeginApplies{0};
    std::atomic<int> nPlainApplies{0};
    RaftNode node(config, "node-1", nullptr,
                  [&](uint64_t, const std::string &strCommand) {
                      if (strCommand == strBegin) nBeginApplies.fetch_add(1);
                      if (strCommand == strPlain) nPlainApplies.fetch_add(1);
                      return strCommand;
                  },
                  [] { return std::string(); }, [](const std::string &) { return true; });
    node.start();
    for (int nWaited = 0; nWaited < 4000 &&
         !(node.isLeader() && node.appliedIndex() > 0); nWaited += 10) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(node.isLeader() && node.appliedIndex() > 0,
          "propose disposition：单节点已提交任期 no-op");
    std::atomic<bool> bTickerStop{false};
    std::thread threadTicker([&] {
        while (!bTickerStop.load(std::memory_order_acquire)) {
            node.tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    });

    // append 返回 false 时必须保守报告 maybe-appended，不能当成确定未追加。
    node.setTestAppendBeforePersist([] { return false; });
    ProposeAppendDisposition eNoAppend = ProposeAppendDisposition::kKnownNotAppended;
    const auto optNoAppend = node.propose(strNoAppend, &eNoAppend);
    check(!optNoAppend.has_value() &&
              eNoAppend == ProposeAppendDisposition::kMaybeAppended,
          "propose disposition：append 失败按 maybe-appended 分类（不得重发）");

    // opt-in：追加已 durable 后先退位到更高任期，再同进程重新当选。核账必须按原
    // index/term/payload 返回原命令结果，且状态机只施加一次；索引只增加原命令 + no-op。
    const uint64_t u64BaseBegin = node.appliedIndex();
    std::atomic<bool> bFirstBegin{true};
    node.setTestProposeBeforeDispatch([&] {
        if (!bFirstBegin.exchange(false)) return;
        AppendEntriesArgs argsAppend;
        argsAppend.m_u64Term = node.currentTerm() + 5;
        argsAppend.m_strLeaderId = "node-1";       // 合法 voter：先退位到更高任期
        (void)node.handleAppendEntries(argsAppend);
        node.forceBecomeLeaderForTest();           // 同进程在新任期重新当选
    });
    ProposeAppendDisposition eBegin = ProposeAppendDisposition::kKnownNotAppended;
    const auto optBegin = node.propose(strBegin, &eBegin, true);
    check(eBegin == ProposeAppendDisposition::kAppended,
          "propose disposition：begin_assemble 已 durable");
    check(optBegin.has_value() && optBegin->first == u64BaseBegin + 1 &&
              optBegin->second == strBegin,
          "propose disposition：opt-in 返回原 index 的原命令结果");
    for (int nWaited = 0; nWaited < 4000 && node.appliedIndex() < u64BaseBegin + 2;
         nWaited += 10) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(nBeginApplies.load() == 1 && node.appliedIndex() == u64BaseBegin + 2,
          "propose disposition：opt-in 原命令只施加一次，索引仅原命令 + no-op");

    // 默认 propose 不核账：同窗口退位/重选仍返回 unknown，但 classification 必须是
    // appended；调用方据此不得重发（不得拿新任期结果冒充）。
    const uint64_t u64BasePlain = node.appliedIndex();
    std::atomic<bool> bFirstPlain{true};
    node.setTestProposeBeforeDispatch([&] {
        if (!bFirstPlain.exchange(false)) return;
        AppendEntriesArgs argsAppend;
        argsAppend.m_u64Term = node.currentTerm() + 5;
        argsAppend.m_strLeaderId = "node-1";
        (void)node.handleAppendEntries(argsAppend);
        node.forceBecomeLeaderForTest();
    });
    ProposeAppendDisposition ePlain = ProposeAppendDisposition::kKnownNotAppended;
    const auto optPlain = node.propose(strPlain, &ePlain);
    check(!optPlain.has_value() &&
              ePlain == ProposeAppendDisposition::kAppended,
          "propose disposition：非 opt-in 身份变化返回 unknown + appended");
    for (int nWaited = 0; nWaited < 4000 && node.appliedIndex() < u64BasePlain + 2;
         nWaited += 10) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(nPlainApplies.load() == 1 && node.appliedIndex() == u64BasePlain + 2,
          "propose disposition：非 opt-in 也不追加重复条目");

    // Follower 在 append 前失败：已知未追加，允许调用方安全重定向/重试。
    bTickerStop.store(true, std::memory_order_release);
    threadTicker.join();
    AppendEntriesArgs argsAppend;
    argsAppend.m_u64Term = node.currentTerm() + 5;
    argsAppend.m_strLeaderId = "node-1";
    (void)node.handleAppendEntries(argsAppend);
    check(!node.isLeader(), "propose disposition：已退位为 Follower");
    ProposeAppendDisposition eFollower = ProposeAppendDisposition::kAppended;
    const auto optFollower = node.propose(R"({"op":"follower_probe"})", &eFollower);
    check(!optFollower.has_value() &&
              eFollower == ProposeAppendDisposition::kKnownNotAppended,
          "propose disposition：Follower 未触达 append 时为 known-not-appended");
    node.stop();
}

void testRaftProposeReconcileRejectsReplacedEntry(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-propose-reconcile-replaced";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};

    const std::string strOriginal = R"({"op":"reconcile_original"})";
    const std::string strReplacement = R"({"op":"reconcile_replacement"})";
    std::atomic<int> nReplacementApplies{0};
    RaftNode node(config, "node-1", nullptr,
                  [&](uint64_t, const std::string &strCommand) {
                      if (strCommand == strReplacement) {
                          nReplacementApplies.fetch_add(1);
                      }
                      return strCommand;
                  },
                  [] { return std::string(); }, [](const std::string &) { return true; });
    node.start();
    for (int nWaited = 0; nWaited < 4000 &&
         !(node.isLeader() && node.appliedIndex() > 0); nWaited += 10) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(node.isLeader() && node.appliedIndex() > 0,
          "reconcile replacement：单节点已提交任期 no-op");

    std::atomic<bool> bTickerStop{false};
    std::thread threadTicker([&] {
        while (!bTickerStop.load(std::memory_order_acquire)) {
            node.tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    });

    const uint64_t u64OriginalIndex = node.appliedIndex() + 1;
    std::atomic<bool> bAppendAccepted{false};
    std::atomic<bool> bReplaced{false};
    node.setTestProposeBeforeDispatch([&] {
        if (bReplaced.exchange(true)) {
            return;
        }
        const uint64_t u64OldTerm = node.currentTerm();
        AppendEntriesArgs argsAppend;
        argsAppend.m_u64Term = u64OldTerm + 5;
        argsAppend.m_strLeaderId = "node-1";
        argsAppend.m_u64PrevLogIndex = u64OriginalIndex - 1;
        argsAppend.m_u64PrevLogTerm = u64OldTerm;
        argsAppend.m_vEntries.push_back(
            {argsAppend.m_u64Term, u64OriginalIndex, strReplacement});
        argsAppend.m_u64LeaderCommit = u64OriginalIndex;
        const auto optReply = node.handleAppendEntries(argsAppend);
        bAppendAccepted.store(optReply.has_value() && optReply->m_bSuccess);
        node.forceBecomeLeaderForTest();
    });

    ProposeAppendDisposition eDisposition = ProposeAppendDisposition::kKnownNotAppended;
    const auto optResult = node.propose(strOriginal, &eDisposition, true);
    check(bAppendAccepted.load(),
          "reconcile replacement：AppendEntries 已替换原索引条目");
    check(eDisposition == ProposeAppendDisposition::kAppended,
          "reconcile replacement：原命令 append 已 durable");
    check(!optResult.has_value(),
          "reconcile replacement：不同 term/payload 替换后不得确认原命令");

    for (int nWaited = 0; nWaited < 4000 &&
         (nReplacementApplies.load() == 0 || node.appliedIndex() < u64OriginalIndex);
         nWaited += 10) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(nReplacementApplies.load() == 1 && node.appliedIndex() >= u64OriginalIndex,
          "reconcile replacement：替换命令确实已正结果施加，原 propose 仍不冒领");

    bTickerStop.store(true, std::memory_order_release);
    threadTicker.join();
    node.stop();
}

void testRaftProposeThrowAfterDurableKeepsAppended(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-propose-throw-after-durable";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};

    RaftNode node(config, "node-1", nullptr,
                  [](uint64_t, const std::string &strCommand) { return strCommand; },
                  [] { return std::string(); }, [](const std::string &) { return true; });
    node.start();
    for (int nWaited = 0; nWaited < 4000 &&
         !(node.isLeader() && node.appliedIndex() > 0); nWaited += 10) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(node.isLeader() && node.appliedIndex() > 0,
          "throw-after-durable：单节点已提交任期 no-op");

    node.setTestProposeBeforeDispatch([] {
        throw std::runtime_error("inject throw after durable before dispatch");
    });
    ProposeAppendDisposition eDisposition = ProposeAppendDisposition::kKnownNotAppended;
    bool bThrew = false;
    try {
        (void)node.propose(R"({"op":"throw_after_durable"})", &eDisposition, true);
    } catch (const std::runtime_error &) {
        bThrew = true;
    }
    node.setTestProposeBeforeDispatch({});
    check(bThrew, "throw-after-durable：注入异常确实从 propose 抛出");
    check(eDisposition == ProposeAppendDisposition::kAppended,
          "throw-after-durable：异常发生在 durable 后仍分类为 appended");
    node.stop();
}

void testRaftReadIndexRequiresCurrentTermCommit(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-readindex-term";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};

    ControlledTransport transport;
    // 先让对端暂不回复：本任期 no-op 无法提交，commitIndex 停在 0。
    transport.setHoldReplies(true);
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  []() { return std::string(); },
                  [](const std::string &) { return true; });
    node.setPeers({"node-1", "node-2", "node-3"});
    node.start();
    for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.isLeader(), "读取任期条件：三节点选举出 Leader（多数派含自身+1 票）");
    check(node.commitIndex() == 0,
          "读取任期条件：对端暂不回复时本任期 no-op 未提交（commitIndex==0）");
    // 本任期无已提交条目即读到旧状态的风险：readIndex 必须失败。
    check(!node.readIndex(),
          "读取任期条件：本任期无已提交条目时 readIndex 必须失败（不得返回旧状态）");

    // 关键交错：放开对端，但**不再 tick**（不借 tick 的 advanceCommitIndex 提交 no-op）。
    // 修复后 readIndex 自身驱动复制与提交推进，返回 true 时 commitIndex 必然已推进到
    // 本任期条目；撤销"本任期提交条件"门控后，readIndex 会在 commitIndex 仍为 0（无本
    // 任期提交）时凭 quorum 放行——判别性即在此。
    transport.setHoldReplies(false);
    const bool bRead = node.readIndex();
    check(bRead, "读取任期条件：对端可达后 readIndex 放行");
    check(node.commitIndex() > 0,
          "读取任期条件：放行读必须已存在本任期已提交条目（commitIndex 前进）");
    const auto optCommitTerm = node.currentTerm();
    check(node.commitIndex() > 0, "读取任期条件：commitIndex 对应本任期条目");
    check(optCommitTerm >= 1, "读取任期条件：任期有效");
    node.stop();
}

// RaftLog 引导命令队列的键 API（最小骨架）：入队项按序号排列、可增删；日志压缩
// （saveSnapshot 会删除 log/ 键）与截断不得触碰队列键——完整队列版本依赖"队列与
// Raft 日志同库但独立键空间、不进快照"这一前提（设计要点 1）。
void testRaftAdminQueueKeys(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathQueue = pathRoot / "raft-admin-queue";
    fs::remove_all(pathQueue);
    RaftLog log(makeEngineConfig(pathQueue), "node-1");
    log.open();
    check(log.listAdminQueueEntries(16).empty(), "引导队列：空队列列表为空");

    // 乱序入队：前缀扫描必须按序号（大端键）升序返回，即入队顺序语义。
    check(log.putAdminQueueEntry(2, "op-2"), "引导队列：入队序号 2");
    check(log.putAdminQueueEntry(1, "op-1"), "引导队列：入队序号 1");
    check(log.putAdminQueueEntry(10, "op-10"), "引导队列：入队序号 10");
    const auto vEntries = log.listAdminQueueEntries(16);
    check(vEntries.size() == 3, "引导队列：三条全部列出");
    check(vEntries.size() == 3 && vEntries[0].first == 1 && vEntries[1].first == 2 &&
              vEntries[2].first == 10,
          "引导队列：按序号升序（大端键保序）");
    check(vEntries.size() == 3 && vEntries[2].second == "op-10", "引导队列：载荷往返");
    check(log.listAdminQueueEntries(2).size() == 2, "引导队列：列表遵守条数上限");

    // 日志压缩与截断不得触碰队列键（键空间独立于 log/）。
    LogEntry entry;
    entry.m_u64Term = 1;
    entry.m_u64Index = 1;
    entry.m_strPayload = "noop";
    check(log.append({entry}), "引导队列：写一条 Raft 日志");
    check(log.saveSnapshot("{\"data\":{}}", 1, 1), "引导队列：压缩日志（保存快照）");
    check(log.listAdminQueueEntries(16).size() == 3, "引导队列：日志压缩不碰队列键");
    check(log.truncateFrom(1), "引导队列：截断日志");
    check(log.listAdminQueueEntries(16).size() == 3, "引导队列：日志截断不碰队列键");

    // 提交完成后删除队列项；重复删除幂等。
    check(log.removeAdminQueueEntry(2), "引导队列：删除已提交队列项");
    const auto vAfter = log.listAdminQueueEntries(16);
    check(vAfter.size() == 2 && vAfter[0].first == 1 && vAfter[1].first == 10,
          "引导队列：删除后仅剩未提交项");
    check(log.removeAdminQueueEntry(99), "引导队列：删除不存在的队列项幂等成功");

    // 与 Raft 日志同库持久化：重开后队列项仍在，且不影响快照边界。
    log.close();
    RaftLog reopened(makeEngineConfig(pathQueue), "node-1");
    reopened.open();
    check(reopened.listAdminQueueEntries(16).size() == 2, "引导队列：重开后队列项仍在");
    check(reopened.snapshotIndex() == 1, "引导队列：重开后快照边界一致");
    reopened.close();
}

// 管理队列序号分配：nextAdminQueueSeq 只能看 admin_queue/<8 字节大端序号> 这一族。
// 同库还有共享 "admin_queue" 字面的兄弟族（admin_queue_status/、admin_queue_archive/），
// 排序紧挨在队列族之后。若实现把"反向 Seek 命中的键不是合法队列键"当成"没有队列键"，
// 函数就退化成恒返回 1，使同一停机窗口的第二条入队命令覆盖第一条（已排队的吊销/建项目
// 请求丢失）。判据：空库为 1；队列键（seq=1）与诊断/归档键（seq=1/5/7）并存时仍为
// "最大队列序号 + 1"=2（不是 1，也不被兄弟族推成 6/8）；队列族为空时回到 1。
void testRaftAdminQueueNextSeq(const fs::path &pathRoot) {
    using namespace sp::engine;

    const fs::path pathEmpty = pathRoot / "raft-admin-queue-seq-empty";
    fs::remove_all(pathEmpty);
    {
        RaftLog log(makeEngineConfig(pathEmpty), "node-1");
        log.open();
        check(log.nextAdminQueueSeq() == 1, "队列序号：空库返回 1");
        log.close();
    }

    const fs::path pathMixed = pathRoot / "raft-admin-queue-seq-mixed";
    fs::remove_all(pathMixed);
    RaftLog log(makeEngineConfig(pathMixed), "node-1");
    log.open();
    check(log.putAdminQueueEntry(1, "op-1"), "队列序号：入队 seq=1");
    check(log.putAdminQueueStatus(1, "{\"format\":1,\"seq\":1}"), "队列序号：写诊断 seq=1");
    check(log.putAdminQueueArchive(1, "{\"format\":1,\"seq\":1}"), "队列序号：写归档 seq=1");
    // 兄弟族的更大序号：分配值不得被它们推大（否则会跳号；命中兄弟族时更会直接退回 1）。
    check(log.putAdminQueueStatus(5, "{\"format\":1,\"seq\":5}"), "队列序号：写诊断 seq=5");
    check(log.putAdminQueueArchive(7, "{\"format\":1,\"seq\":7}"), "队列序号：写归档 seq=7");
    check(log.nextAdminQueueSeq() == 2,
          "队列序号：诊断/归档键不参与分配（最大队列序号 1 → 下一个 2）");

    // 队列族为空、兄弟族键仍在：分配值只由队列族决定，不被诊断/归档推大。
    check(log.removeAdminQueueEntry(1), "队列序号：清理队列项（保留诊断/归档键）");
    check(log.nextAdminQueueSeq() == 1, "队列序号：队列族为空时回到 1（兄弟族不参与）");
    log.close();
}

// ============================================================================
// 服务端 P1 回归。
// ============================================================================

// 3.1（1/2）节点 RPC 身份判定（纯函数部分，无需 gRPC）。
// 缺陷：身份只来自请求头 node_id，不核对对端证书；请求体的 candidate_id/leader_id
// 也不与请求头比对。判别性：撤销"请求体身份必须等于请求头"的检查后第二条断言失败；
// 开关打开（强制模式）后第三条断言失败。
void testRpcIdentityChecks() {
    using namespace sp::engine;

    // ① 请求体身份与请求头不一致 → 拒绝。
    check(rpcBodyIdentityMatchesHeader("node-1", "node-1"), "RPC 身份：体/头一致放行");
    check(!rpcBodyIdentityMatchesHeader("node-1", "node-2"),
          "RPC 身份：请求体身份与请求头不一致必须被拒（伪造 leader_id）");
    check(!rpcBodyIdentityMatchesHeader("node-1", ""),
          "RPC 身份：请求体身份为空必须被拒（不得回退成只看请求头）");

    // ② 证书身份绑定：证书 SAN/CN 与请求头 node_id 一致才通过。
    NodeRpcIdentity good;
    good.m_strHeaderNodeId = "node-1";
    good.m_vCertNames = {"node-1", "sp-node-1.internal"};
    good.m_bPeerAuthenticated = true;
    std::string strDetail;
    check(rpcPeerIdentityAccepted(good, /*bRequireCert=*/true, strDetail),
          "RPC 身份：合法证书（SAN 含 node-1）强制模式下放行");
    check(strDetail.empty(), "RPC 身份：匹配时无告警详情");

    // 合法证书但错误 node_id：证书名字属于别的节点 → 强制模式必须拒绝。
    NodeRpcIdentity wrongId;
    wrongId.m_strHeaderNodeId = "node-2";
    wrongId.m_vCertNames = {"node-1"};
    wrongId.m_bPeerAuthenticated = true;
    strDetail.clear();
    check(!rpcPeerIdentityAccepted(wrongId, /*bRequireCert=*/true, strDetail),
          "RPC 身份：合法证书但错误 node_id 在强制模式下必须被拒");
    check(!strDetail.empty(), "RPC 身份：强制拒绝时给出原因");

    // 告警模式（两段式发布的默认段）：放行但留下告警详情。
    strDetail.clear();
    check(rpcPeerIdentityAccepted(wrongId, /*bRequireCert=*/false, strDetail),
          "RPC 身份：告警模式下证书身份不绑定仍放行（先告警后强制）");
    check(!strDetail.empty(), "RPC 身份：告警模式留有可观测详情");

    // 无证书身份：强制拒绝、告警放行。
    NodeRpcIdentity noCert;
    noCert.m_strHeaderNodeId = "node-1";
    noCert.m_bPeerAuthenticated = false;
    strDetail.clear();
    check(!rpcPeerIdentityAccepted(noCert, /*bRequireCert=*/true, strDetail),
          "RPC 身份：无证书身份在强制模式下必须被拒");
    strDetail.clear();
    check(rpcPeerIdentityAccepted(noCert, /*bRequireCert=*/false, strDetail),
          "RPC 身份：无证书身份在告警模式下放行");
}

// 被（多数派外）隔离的旧 Leader 永远自认 Leader，readiness 不撤销。
// check-quorum：Leader 在判定窗口（2 × 选举超时）内拿不到多数派应答必须主动退位。
// 判别性：撤销 tick 中的 check-quorum 判定后，Leader 在应答全丢时永不退位。
void testRaftCheckQuorumLeaderStepsDown(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-check-quorum";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};

    ControlledTransport transport;
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  []() { return std::string(); },
                  [](const std::string &) { return true; });
    node.setPeers({"node-1", "node-2", "node-3"});
    node.start();
    for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.isLeader(), "check-quorum：三节点选举出 Leader");
    check(node.hasRecentQuorumForTest(), "check-quorum：当选初期窗口内视为有多数派");

    // 应答全丢（分区隔离在少数派）+ 拒票（避免退位后立刻重选造成采样振荡）。
    transport.setDropReplies(true);
    transport.setDenyVotes(true);
    // 窗口下界 = 2×300ms = 600ms；仅过 250ms 时仍在窗口内，不得提前退位
    // （判别"窗口判定"而非"任意一丢就退"）。
    const auto tpStart = std::chrono::steady_clock::now();
    while (std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - tpStart).count() < 250) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.isLeader(), "check-quorum：窗口内仍有多数派应答时不得退位（不敏感误判）");

    // 持续超窗口：必须退位（isLeader 变 false、leaderId 清空）。
    bool bSteppedDown = false;
    const auto tpWait = std::chrono::steady_clock::now();
    while (std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - tpWait).count() < 6000) {
        node.tick();
        if (!node.isLeader()) {
            bSteppedDown = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(bSteppedDown, "check-quorum：超窗口无多数派应答时主动退位（isLeader 变 false）");
    check(node.leaderId().empty(), "check-quorum：退位后 leaderId 清空（readiness 随之撤销）");
    node.stop();
}

// P1-1 回归：**多数派恒按当前投票配置计算**，快照在途不得缩小 quorum。
// 判别性：旧实现把在途快照 peer 从分母剔除，三节点只剩自身确认（多数派从 2 降到 1），
// 于是在两个 peer 都处于慢快照、所有应答都被丢弃时 readIndex 仍立刻返回成功，且节点永不
// 退位——其余 voter 已选出新 Leader 时，旧 Leader 会继续对外返回过期状态。
void testRaftQuorumNotReducedBySnapshotInFlight(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-quorum-snapshot-leader";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
    config.m_u64SnapshotThreshold = 1;
    config.m_u64SnapshotMinIntervalMs = 0;

    ControlledTransport transport;
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  [&]() { return std::string("{\"data\":{\"meta\":{\"k\":\"v\"}}}"); },
                  [](const std::string &) { return true; });
    node.setPeers({"node-1", "node-2", "node-3"});
    node.start();
    for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.isLeader(), "quorum 快照：三节点选举出 Leader");
    for (int nWaited = 0; nWaited < 6000 && node.appliedIndex() == 0; nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    (void)node.maybeSnapshot();
    check(node.snapshotIndexForTest() > 0, "quorum 快照：已生成快照");

    // 两个 peer 都推进到需要快照，并让快照发送长期阻塞（都进入在途）。
    node.forcePeerNextIndexForTest("node-2", 1);
    node.forcePeerNextIndexForTest("node-3", 1);
    transport.m_bBlockSnapshot.store(true);
    bool bBothInFlight = false;
    for (int nWaited = 0; nWaited < 4000; nWaited += 20) {
        node.tick();
        if (node.snapshotInFlightCountForTest() >= 2) {
            bBothInFlight = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(bBothInFlight, "quorum 快照：两个 peer 均进入快照在途");

    // 无任何 peer 应答（分区隔离在少数派）+ 拒票（避免退位后立刻重选造成采样振荡）。
    transport.setDropReplies(true);
    transport.setDenyVotes(true);
    // 核心断言：两个 peer 在途、零新鲜应答时，ReadIndex 绝不放行（旧实现立即 true）。
    check(!node.readIndex(),
          "quorum 快照：快照在途且无 peer 确认时 ReadIndex 必须失败");

    // 超过判定窗口（2 × 选举超时）：多数派阈值仍是 voters/2+1 = 2，只有自身确认，
    // 必须同任期退位——不能凭"在途"把多数派缩小到 1。
    bool bSteppedDown = false;
    const auto tpWait = std::chrono::steady_clock::now();
    while (std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - tpWait).count() < 3000) {
        node.tick();
        if (!node.isLeader()) {
            bSteppedDown = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(bSteppedDown, "quorum 快照：无 peer 确认且多数派不足时 Leader 必须退位");
    check(!node.hasRecentQuorumForTest(),
          "quorum 快照：在途快照不改变 quorum，零确认时无多数派");
    // 必须放开阻塞的快照发送：stop() 会 join 发送线程，仍在阻塞的发送会让停机挂死。
    transport.m_bBlockSnapshot.store(false);
    for (int nWaited = 0; nWaited < 6000 && node.snapshotInFlightCountForTest() != 0;
         nWaited += 20) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    node.stop();
}

// 快照在途与正常多数派并存：一个 peer 慢快照、另一个 peer 正常应答时，Leader 必须继续
// 服务（不因慢快照退位），且 InstallSnapshot 的成功应答刷新该 peer 的应答时刻。这条保证
// "完整分母"不会把正常的慢快照变成可用性事故。
void testRaftCheckQuorumSlowSnapshotKeepsQuorum(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-check-quorum-snapshot-slow";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
    config.m_u64SnapshotThreshold = 1;
    config.m_u64SnapshotMinIntervalMs = 0;

    ControlledTransport transport;
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  [&]() { return std::string("{\"data\":{\"meta\":{\"k\":\"v\"}}}"); },
                  [](const std::string &) { return true; });
    node.setPeers({"node-1", "node-2", "node-3"});
    node.start();
    for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.isLeader(), "慢快照：三节点选举出 Leader");
    for (int nWaited = 0; nWaited < 6000 && node.appliedIndex() == 0; nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    (void)node.maybeSnapshot();
    check(node.snapshotIndexForTest() > 0, "慢快照：已生成快照");

    // 只有 node-2 慢快照（在途且不应答），node-3 一切正常。
    node.forcePeerNextIndexForTest("node-2", 1);
    transport.setBlockSnapshotPeer("node-2", true);
    transport.setDropPeers({"node-2"});
    bool bInFlight = false;
    for (int nWaited = 0; nWaited < 4000; nWaited += 20) {
        node.tick();
        if (node.snapshotInFlightCountForTest() >= 1) {
            bInFlight = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(bInFlight, "慢快照：node-2 进入快照在途");

    // 超过判定窗口仍应有多数派（自身 + node-3）——慢快照不得把 Leader 拖下水。
    const auto tpWait = std::chrono::steady_clock::now();
    while (std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - tpWait).count() < 2500) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.hasRecentQuorumForTest(),
          "慢快照：一个 peer 慢快照、另一个正常应答时仍有（完整分母下的）多数派");
    check(node.isLeader(), "慢快照：慢快照超过窗口后 Leader 不退位");
    check(node.readIndex(), "慢快照：多数派可用时读取屏障仍通过");

    // 放开 node-2 的快照：InstallSnapshot 成功应答必须刷新该 peer 的应答时刻，
    // 否则它刚脱离在途就会被判失联。这里**不 tick**，单看快照应答的贡献。
    transport.setBlockSnapshotPeer("node-2", false);
    bool bCleared = false;
    for (int nWaited = 0; nWaited < 6000; nWaited += 20) {
        if (node.snapshotInFlightCountForTest() == 0) {
            bCleared = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(bCleared, "慢快照：快照发送完成后在途标记清除");
    const int64_t i64Now = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now().time_since_epoch())
                               .count();
    check(i64Now - node.lastAckMsForTest("node-2") < 2000,
          "慢快照：InstallSnapshot 应答刷新了 peer 应答时刻（非陈旧）");
    node.stop();
}

// 单节点集群多数派=1 且自身恒新鲜，check-quorum 恒不触发（不得因"无对端
// 应答"退位——那会让单节点引擎永远无法服务）。
void testRaftCheckQuorumSingleNodeNeverStepsDown(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-check-quorum-single";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};

    RaftNode node(config, "node-1", nullptr,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  []() { return std::string(); },
                  [](const std::string &) { return true; });
    node.setPeers({"node-1"});
    node.start();
    for (int nWaited = 0; nWaited < 4000 && !node.isLeader(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.isLeader(), "check-quorum 单节点：选举出 Leader");
    // 远超判定窗口（2×~300~600ms）持续运行：恒不退位、恒有"多数派"。
    const auto tpWait = std::chrono::steady_clock::now();
    while (std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - tpWait).count() < 2000) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.isLeader(), "check-quorum 单节点：长时间运行恒不退位");
    check(node.hasRecentQuorumForTest(), "check-quorum 单节点：恒有多数派（自身）");
    check(node.readIndex(), "check-quorum 单节点：读取屏障仍可用（未误退位）");
    node.stop();
}

// 冲突快速回退：Follower 回 conflict_term/conflict_first_index 后，Leader 必须
// **一轮**把 nextIndex 跳到任期末尾（或对端的任期末尾），而非逐任期探测。
// 判别性：撤销快速回退（只按 conflict_index 走现行分支）后，下一轮 nextIndex 会落在
// conflict_index（99）而非任期末尾（106），断言失败。
void testRaftConflictBackoffConvergesInOneRound(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-conflict-backoff";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};

    // 预置：Leader 日志 1..105 全为任期 5（此时 currentTerm=5）。选举后新 Leader 追加
    // 本任期 no-op（任期 6，索引 106），lastIndexOfTerm(5) == 105。
    {
        RaftLog log(config, "node-1");
        log.open();
        log.setCurrentTerm(5);
        std::vector<LogEntry> vEntries;
        for (uint64_t u64Index = 1; u64Index <= 105; ++u64Index) {
            LogEntry entry;
            entry.m_u64Index = u64Index;
            entry.m_u64Term = 5;
            entry.m_strPayload = "old-" + std::to_string(u64Index);
            vEntries.push_back(std::move(entry));
        }
        check(log.append(vEntries), "快速回退：预置任期 5 的日志 1..105");
        log.close();
    }

    ControlledTransport transport;
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  []() { return std::string(); },
                  [](const std::string &) { return true; });
    node.setPeers({"node-1", "node-2", "node-3"});
    node.start();
    for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.isLeader(), "快速回退：三节点选举出 Leader（新任期 6，no-op 索引 106）");

    // 并发复制下应答在复制发送线程合并，propose 返回时该 peer 的冲突提示可能尚未
    // 应用：这里按"收敛到期望值"等待（同时继续 tick 驱动后续轮次），断言仍是一步回退
    // 而不是逐任期探测（否则会停在 105/49/69 之类）。
    const auto fnWaitNextIndex = [&node](uint64_t u64Want) {
        for (int nWaited = 0; nWaited < 2000; nWaited += 20) {
            if (node.nextIndexForTest("node-3") == u64Want) {
                return true;
            }
            node.tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return node.nextIndexForTest("node-3") == u64Want;
    };

    // 情形 1：Leader **有**该冲突任期（term 5，尾索引 105）→ nextIndex 跳到 106。
    transport.setConflictReply("node-3", 5, 100, 99);
    (void)node.propose("{\"op\":\"x\"}");
    check(fnWaitNextIndex(106),
          "快速回退：conflict_term 命中时一轮跳到该任期末尾+1（106，非 conflict_index=99；"
          "实际 " + std::to_string(node.nextIndexForTest("node-3")) + "）");

    // 情形 2：Leader **没有**该冲突任期（term 7）→ nextIndex 跳到对端该任期首索引。
    transport.setConflictReply("node-3", 7, 50, 40);
    (void)node.propose("{\"op\":\"y\"}");
    check(fnWaitNextIndex(50),
          "快速回退：Leader 无该任期时一轮跳到 conflict_first_index（50，非 conflict_index=40；"
          "实际 " + std::to_string(node.nextIndexForTest("node-3")) + "）");

    // 情形 3：旧 Follower 混跑（conflict_term=0）→ 退化现行 conflict_index 回退，仍收敛。
    transport.setConflictReply("node-3", 0, 0, 70);
    node.forcePeerNextIndexForTest("node-3", 100);
    (void)node.propose("{\"op\":\"z\"}");
    check(fnWaitNextIndex(70),
          "快速回退：旧 Follower（conflict_term=0）走现行 conflict_index 兼容分支（实际 " +
              std::to_string(node.nextIndexForTest("node-3")) + "）");
    node.stop();
}

// Follower 提交边界：commitIndex 不得超过本消息**已验证复制**的边界
// （prevLogIndex + entries.size()）。本地尾部可能有一段未经本消息确认、来自旧 Leader
// 的未提交后缀——按 lastIndex 提交会把它们当作已提交施加，使状态机与 Leader 永久分叉。
// 判别性：撤销该边界（回到 min(leaderCommit, lastIndex)）后 commitIndex 会推进到 140。
void testRaftIdenticalReplayDoesNotPersistAgain(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-identical-replay";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    const auto fnPersistCount = [] {
        const std::string strMetrics = "\n" + sp::Metrics::instance().render();
        const std::string strName = "\nsp_raft_log_append_persist_total ";
        const auto nAt = strMetrics.find(strName);
        return nAt == std::string::npos ? uint64_t{0} :
            std::stoull(strMetrics.substr(nAt + strName.size()));
    };
    RaftLog log(config, "node-1");
    log.open();
    const std::vector<LogEntry> vInitial = {
        {3, 1, "first"}, {3, 2, "second"}, {3, 3, "retained-suffix"}};
    const uint64_t u64Before = fnPersistCount();
    check(log.append(vInitial), "幂等日志：首次条目持久化成功");
    check(fnPersistCount() == u64Before + 1, "幂等日志：首次追加确实执行 durable 写入");
    for (int nRepeat = 0; nRepeat < 20; ++nRepeat) {
        check(log.append({vInitial[0], vInitial[1]}), "幂等日志：已持久化前缀重放可确认");
    }
    check(fnPersistCount() == u64Before + 1, "幂等日志：相同前缀不重复写入及 fsync");
    const auto optSuffix = log.entryAt(3);
    check(log.lastIndex() == 3 && optSuffix.has_value() &&
              optSuffix->m_strPayload == "retained-suffix",
          "幂等日志：重放短前缀不截断更长后缀");
    check(log.append({vInitial[2], {3, 4, "new-tail"}}), "幂等日志：相同前缀加新尾部仍落盘");
    check(fnPersistCount() == u64Before + 2 && log.lastIndex() == 4,
          "幂等日志：缺失条目不能走免写路径");
    check(log.append({{3, 2, "changed-body"}}), "幂等日志：同任期不同正文保留既有写入语义");
    const auto optChanged = log.entryAt(2);
    check(fnPersistCount() == u64Before + 3 && optChanged.has_value() &&
              optChanged->m_strPayload == "changed-body",
          "幂等日志：不能仅比较任期而漏掉正文变化");
    check(log.append({{4, 2, "replacement"}}), "幂等日志：不同任期仍截断冲突后缀");
    check(fnPersistCount() == u64Before + 4 && log.lastIndex() == 2,
          "幂等日志：冲突必须执行 durable 写入");
    log.close();
    log.open();
    const auto optReplacement = log.entryAt(2);
    check(optReplacement.has_value() && optReplacement->m_u64Term == 4 &&
              optReplacement->m_strPayload == "replacement" && !log.entryAt(3).has_value(),
          "幂等日志：重新打开后替换及截断真实持久化");
    log.close();
}

void testRaftAppendCommitBatchDurability(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-append-commit-batch";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    RaftLog log(config, "node-1");
    log.open();
    const std::vector<LogEntry> vEntries = {
        {3, 1, "first"}, {3, 2, "second"}, {3, 3, "third"}};
    check(log.append(vEntries, 2) && log.commitIndex() == 2,
          "日志提交同批：日志及已确认提交前缀持久化后发布");
    log.close();
    log.open();
    check(log.lastIndex() == 3 && log.commitIndex() == 2 &&
              log.entryAt(3)->m_strPayload == "third",
          "日志提交同批：重开同时保留正文和提交位置，未提交尾部仍存在");
    check(log.append(vEntries, 3) && log.commitIndex() == 3,
          "日志提交同批：相同日志重发仍必须持久化新的提交边界");
    check(!log.append({{3, 4, "not-written"}}, 5) &&
              log.lastIndex() == 3 && log.commitIndex() == 3 && !log.entryAt(4),
          "日志提交同批：越过真实尾部的提交在任何写入前拒绝");
    check(log.append({{3, 4, "uncommitted-tail"}}, 3),
          "日志提交同批：提交位置相等不妨碍追加未提交尾部");
    log.close();
    log.openReadOnly();
    check(log.commitIndex() == 3 && log.lastIndex() == 4,
          "日志提交同批：重开没有把未提交尾部算作提交");
    check(!log.append({{3, 5, "failed-write"}}, 4) &&
              log.commitIndex() == 3 && log.lastIndex() == 4 && !log.entryAt(5),
          "日志提交同批：真实 DB 写失败不能发布正文或提交边界");
    check(!log.append({{3, 4, "uncommitted-tail"}}, 4) && log.commitIndex() == 3,
          "日志提交同批：免正文重写分支的边界写失败同样不能发布");
    log.close();
    log.open();
    check(log.append({}, 4) && log.commitIndex() == 4,
          "日志提交同批：空消息只能推进已经持久化的前缀");
    log.close();
    log.openReadOnly();
    check(log.commitIndex() == 4 && log.lastIndex() == 4,
          "日志提交同批：最终提交边界实际持久化");
    log.close();
}

void testRaftFollowerCombinesAppendAndCommitSync(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-follower-combined-sync";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-2";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
    const auto fnCount = [](const std::string &strName) {
        const std::string strMetrics = std::string(1, '\n') + sp::Metrics::instance().render();
        const std::string strSample = std::string(1, '\n') + strName + " ";
        const auto nAt = strMetrics.find(strSample);
        return nAt == std::string::npos ? uint64_t{0} :
            std::stoull(strMetrics.substr(nAt + strSample.size()));
    };
    RaftNode node(config, "node-2", nullptr,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  [] { return std::string(); }, [](const std::string &) { return true; });
    node.start();
    const uint64_t u64AppendBefore = fnCount("sp_raft_log_append_persist_total");
    const uint64_t u64CommitBefore = fnCount("sp_raft_commit_index_persist_total");
    const uint64_t u64BatchBefore = fnCount("sp_raft_log_append_commit_batches_total");
    AppendEntriesArgs args;
    args.m_u64Term = 1;
    args.m_strLeaderId = "node-1";
    args.m_u64LeaderCommit = 1;
    args.m_vEntries = {{1, 1, "ordinary-command"}};
    const auto optReply = node.handleAppendEntries(args);
    check(optReply && optReply->m_bSuccess && node.commitIndex() == 1,
          "副本同批：真实 handler 只在正文及提交边界落盘后 ACK");
    check(fnCount("sp_raft_log_append_persist_total") == u64AppendBefore + 1 &&
              fnCount("sp_raft_commit_index_persist_total") == u64CommitBefore &&
              fnCount("sp_raft_log_append_commit_batches_total") == u64BatchBefore + 1,
          "副本同批：一个同步日志批次，无独立提交边界 fsync");
    node.stop();
    RaftLog log(config, "node-2");
    log.openReadOnly();
    check(log.commitIndex() == 1 && log.entryAt(1)->m_strPayload == "ordinary-command",
          "副本同批：ACK 的正文和提交边界均可从磁盘恢复");
    log.close();
}

void testRaftAppendEntriesCommitBoundary(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-commit-boundary";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2"};

    // 预置混合任期日志：1..99 任期 4，100..140 任期 6（尾部一段未经本消息确认的条目）。
    {
        RaftLog log(config, "node-1");
        log.open();
        log.setCurrentTerm(6);
        std::vector<LogEntry> vEntries;
        for (uint64_t u64Index = 1; u64Index <= 140; ++u64Index) {
            LogEntry entry;
            entry.m_u64Index = u64Index;
            entry.m_u64Term = u64Index <= 99 ? 4 : 6;
            entry.m_strPayload = "stale-" + std::to_string(u64Index);
            vEntries.push_back(std::move(entry));
        }
        check(log.append(vEntries), "提交边界：预置日志 1..140（尾部 100..140 任期 6）");
        log.close();
    }

    RaftNode node(config, "node-1", nullptr,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  []() { return std::string(); },
                  [](const std::string &) { return true; });
    node.setPeers({"node-1"});
    node.start();
    check(!node.isLeader(), "提交边界：未 tick 前仍为 Follower（不追加 no-op）");

    // Leader 只发 prev=99 起、100..110 共 11 条（与本地 100..110 同任期 → 不触发截断，
    // 本地 111..140 仍留在日志中），却宣告 leaderCommit=140。
    AppendEntriesArgs args;
    args.m_u64Term = 6;
    args.m_strLeaderId = "node-2";
    args.m_u64PrevLogIndex = 99;
    args.m_u64PrevLogTerm = 4;
    for (uint64_t u64Index = 100; u64Index <= 110; ++u64Index) {
        LogEntry entry;
        entry.m_u64Index = u64Index;
        entry.m_u64Term = 6;
        entry.m_strPayload = "new-" + std::to_string(u64Index);
        args.m_vEntries.push_back(std::move(entry));
    }
    args.m_u64LeaderCommit = 140;
    const auto optReply = node.handleAppendEntries(args);
    check(optReply.has_value() && optReply->m_bSuccess, "提交边界：追加成功");
    check(node.commitIndex() == 110,
          "提交边界：commitIndex == prevLogIndex+条数（110），不暴露未收到的 111..140");
    node.stop();
}

// entriesFrom 字节预算：约束单轮 AppendEntries 的序列化/持久化耗时上界，使其与
// 100ms Raft 截止相容。判别性：撤销字节预算后 64×64KiB 会整批发（64 条而非 ≤16 条）；
// 撤销"至少携带 1 条"后单条超预算命令会返回 0 条 → nextIndex 永不前进（复制死锁）。
void testRaftAppendEntriesByteBudget(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathEntry = pathRoot / "raft-byte-budget-entry";
    fs::remove_all(pathEntry);
    const fs::path pathNode = pathRoot / "raft-byte-budget-node";
    fs::remove_all(pathNode);

    // (a) 64 条小命令（1KiB）全部携带：远低于 1MiB 预算，条数上限（64）才是约束。
    {
        RaftLog log(makeEngineConfig(pathEntry), "node-1");
        log.open();
        std::vector<LogEntry> vSmall;
        for (uint64_t u64Index = 1; u64Index <= 64; ++u64Index) {
            LogEntry entry;
            entry.m_u64Index = u64Index;
            entry.m_u64Term = 1;
            entry.m_strPayload = std::string(1024, 'a');
            vSmall.push_back(std::move(entry));
        }
        check(log.append(vSmall), "字节预算：预置 64 条 1KiB 命令");
        check(log.entriesFrom(1, 64, kAppendEntriesByteBudget).size() == 64,
              "字节预算：64 条小命令全部携带（预算不截断小消息）");

        // (b) 64 条 64KiB 命令：1MiB 预算 → 单轮最多 16 条。
        std::vector<LogEntry> vLarge;
        for (uint64_t u64Index = 1; u64Index <= 64; ++u64Index) {
            LogEntry entry;
            entry.m_u64Index = u64Index;
            entry.m_u64Term = 1;
            entry.m_strPayload = std::string(64 * 1024, 'b');
            vLarge.push_back(std::move(entry));
        }
        check(log.append(vLarge), "字节预算：预置 64 条 64KiB 命令");
        check(log.entriesFrom(1, 64, kAppendEntriesByteBudget).size() == 16,
              "字节预算：64×64KiB 单轮最多 16 条（≤1MiB）");

        // (c) 单条 2MiB 命令：首条即超预算仍必须携带（否则复制死锁）。
        LogEntry huge;
        huge.m_u64Index = 1;
        huge.m_u64Term = 1;
        huge.m_strPayload = std::string(2 * 1024 * 1024, 'c');
        check(log.append({huge}), "字节预算：预置单条 2MiB 命令");
        check(log.entriesFrom(1, 64, kAppendEntriesByteBudget).size() == 1,
              "字节预算：单条超预算命令仍携带（至少 1 条，不死锁）");
        log.close();
    }

    // (d) 接线到节点复制循环：Leader 对落后 peer 单轮携带条数受字节预算约束（≤16）。
    {
        sp::Config config = makeEngineConfig(pathNode);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
        {
            RaftLog log(config, "node-1");
            log.open();
            log.setCurrentTerm(5);
            std::vector<LogEntry> vEntries;
            for (uint64_t u64Index = 1; u64Index <= 64; ++u64Index) {
                LogEntry entry;
                entry.m_u64Index = u64Index;
                entry.m_u64Term = 5;
                entry.m_strPayload = std::string(64 * 1024, 'd');
                vEntries.push_back(std::move(entry));
            }
            check(log.append(vEntries), "字节预算：节点预置 64 条 64KiB 命令");
            log.close();
        }
        ControlledTransport transport;
        RaftNode node(config, "node-1", &transport,
                      [](uint64_t, const std::string &) { return std::string("{}"); },
                      []() { return std::string(); },
                      [](const std::string &) { return true; });
        node.setPeers({"node-1", "node-2", "node-3"});
        node.start();
        for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
            node.tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        check(node.isLeader(), "字节预算：三节点选举出 Leader");
        node.forcePeerNextIndexForTest("node-2", 1);
        node.forcePeerNextIndexForTest("node-3", 1);
        transport.clearAppendEntryCounts();
        (void)node.propose("{\"op\":\"budget\"}");
        size_t nMaxCarried = 0;
        for (const auto &pairPeerCount : transport.appendEntryCounts()) {
            nMaxCarried = std::max(nMaxCarried, pairPeerCount.second);
        }
        check(nMaxCarried > 0 && nMaxCarried <= 16,
              "字节预算：复制循环单轮携带条数受 1MiB 预算约束（≤16，非整批 64）");
        node.stop();
    }
}

// setTermAndVote：涨任期与清/置投票必须同批落盘（单次 persistMeta）。
// 判别性：若实现只更新 term 而漏更新 votedFor（或反之），重开后的 term/votedFor 会不一致。
void testRaftSetTermAndVotePersistsTogether(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathRaft = pathRoot / "raft-term-vote";
    fs::remove_all(pathRaft);
    {
        RaftLog log(makeEngineConfig(pathRaft), "node-1");
        log.open();
        log.setTermAndVote(3, "node-2");
        check(log.currentTerm() == 3 && log.votedFor() == "node-2",
              "setTermAndVote：内存中 term 与投票同时更新");
        log.close();
    }
    {
        RaftLog reopened(makeEngineConfig(pathRaft), "node-1");
        reopened.open();
        check(reopened.currentTerm() == 3 && reopened.votedFor() == "node-2",
              "setTermAndVote：重开后 term 与投票同批一致");
        // 第二次状态迁移：涨任期 + 清投票（becomeFollower 路径），两字段仍须同批。
        reopened.setTermAndVote(7, "");
        reopened.close();
    }
    {
        RaftLog again(makeEngineConfig(pathRaft), "node-1");
        again.open();
        check(again.currentTerm() == 7, "setTermAndVote：重开后新任期生效");
        check(again.votedFor().empty(), "setTermAndVote：重开后投票已清空（同批写入）");
        again.close();
    }

    // becomeCandidate 走 setTermAndVote：选举后重开须 term 与自投票同批持久化。
    const fs::path pathNode = pathRoot / "raft-term-vote-node";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    {
        RaftNode node(config, "node-1", nullptr,
                      [](uint64_t, const std::string &) { return std::string("{}"); },
                      []() { return std::string(); },
                      [](const std::string &) { return true; });
        node.setPeers({"node-1"});
        node.start();
        for (int nWaited = 0; nWaited < 4000 && !node.isLeader(); nWaited += 20) {
            node.tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        check(node.isLeader(), "setTermAndVote：单节点选举出 Leader");
        node.stop();
    }
    {
        RaftLog after(makeEngineConfig(pathNode), "node-1");
        after.open();
        check(after.currentTerm() >= 1, "setTermAndVote：becomeCandidate 后新任期已落盘");
        check(after.votedFor() == "node-1",
              "setTermAndVote：becomeCandidate 后自投票与新任期同批持久化");
        after.close();
    }
}

void testRaftRpcConflictFieldsRoundTrip(const fs::path &pathRoot) {
    using namespace sp::engine;
    (void)pathRoot;
    if (!nodeRpcAvailable()) {
        check(true, "RPC 冲突字段：本构建未启用节点 RPC，跳过");
        return;
    }
    // 取一个空闲端口（bind 0 后读回端口，再关闭）。
    int nPort = 0;
    {
        const int nFd = ::socket(AF_INET, SOCK_STREAM, 0);
        check(nFd >= 0, "RPC 冲突字段：创建探测 socket");
        sockaddr_in addrProbe{};
        addrProbe.sin_family = AF_INET;
        addrProbe.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addrProbe.sin_port = 0;
        (void)::bind(nFd, reinterpret_cast<sockaddr *>(&addrProbe), sizeof(addrProbe));
        socklen_t nLen = sizeof(addrProbe);
        (void)::getsockname(nFd, reinterpret_cast<sockaddr *>(&addrProbe), &nLen);
        nPort = ntohs(addrProbe.sin_port);
        (void)::close(nFd);
    }
    check(nPort > 0, "RPC 冲突字段：取得空闲端口");

    StubAppendBackend backend;
    sp::Config configServer;
    configServer.m_strNodeId = "node-1";
    configServer.m_vClusterNodes = {"node-1", "node-2"};
    configServer.m_strNodeRpcAddress = "127.0.0.1";
    configServer.m_nNodeRpcPort = nPort;
    // 不配证书 → 明文回环（仅测试）。
    NodeRpcServer server(configServer, &backend);
    std::string strError;
    if (!server.start(strError)) {
        check(false, "RPC 冲突字段：启动节点 RPC 服务失败：" + strError);
        return;
    }

    sp::Config configClient = configServer;
    configClient.m_vNodeEndpoints = {{"node-2", "127.0.0.1:" + std::to_string(nPort)}};
    NodeRpcTransport transport(configClient);
    AppendEntriesArgs args;
    args.m_u64Term = 9;
    // leader_id 必须等于发送方（本传输）自身的 node_id：服务端 requestIdentityValid
    // 强制"请求体身份 == 请求头 node_id"（拒绝伪造 leader_id）。
    args.m_strLeaderId = "node-1";
    args.m_u64PrevLogIndex = 10;
    args.m_u64PrevLogTerm = 4;
    const auto optReply = transport.appendEntries("node-2", args);
    check(optReply.has_value(), "RPC 冲突字段：AppendEntries 往返成功");
    if (optReply.has_value()) {
        check(optReply->m_u64ConflictIndex == 77, "RPC 冲突字段：conflict_index 往返一致");
        check(optReply->m_u64ConflictTerm == 5, "RPC 冲突字段：conflict_term 往返一致");
        check(optReply->m_u64ConflictFirstIndex == 55,
              "RPC 冲突字段：conflict_first_index 往返一致");
        check(optReply->m_bHasAppliedIndex && optReply->m_u64AppliedIndex == 42,
              "RPC 施加反馈：能力位及 applied 索引真实往返一致");
    }
    backend.m_bAppliedSupported.store(false);
    const auto optLegacy = transport.appendEntries("node-2", args);
    check(optLegacy && !optLegacy->m_bHasAppliedIndex && optLegacy->m_u64AppliedIndex == 0,
          "RPC 施加反馈：未声明能力时保留兼容默认值");
    server.stop();
}

void testRepairServiceRpcRoundTrip(const fs::path &pathRoot) {
    using namespace sp::engine;
    (void)pathRoot;
    if (!nodeRpcAvailable()) {
        check(true, "修复 RPC：本构建未启用节点 RPC，跳过");
        return;
    }
    int nPort = 0;
    {
        const int nFd = ::socket(AF_INET, SOCK_STREAM, 0);
        check(nFd >= 0, "修复 RPC：创建探测 socket");
        sockaddr_in addrProbe{};
        addrProbe.sin_family = AF_INET;
        addrProbe.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addrProbe.sin_port = 0;
        (void)::bind(nFd, reinterpret_cast<sockaddr *>(&addrProbe), sizeof(addrProbe));
        socklen_t nLen = sizeof(addrProbe);
        (void)::getsockname(nFd, reinterpret_cast<sockaddr *>(&addrProbe), &nLen);
        nPort = ntohs(addrProbe.sin_port);
        (void)::close(nFd);
    }
    check(nPort > 0, "修复 RPC：取得空闲端口");

    StubRepairBackend backend;
    sp::Config configServer;
    configServer.m_strNodeId = "node-1";
    configServer.m_vClusterNodes = {"node-1", "node-2"};
    configServer.m_strNodeRpcAddress = "127.0.0.1";
    configServer.m_nNodeRpcPort = nPort;
    NodeRpcServer server(configServer, &backend);
    std::string strError;
    if (!server.start(strError)) {
        check(false, "修复 RPC：启动节点 RPC 服务失败：" + strError);
        return;
    }
    sp::Config configClient = configServer;
    configClient.m_vNodeEndpoints = {{"node-2", "127.0.0.1:" + std::to_string(nPort)}};
    NodeRpcTransport transport(configClient);

    const std::string strChunkA = std::string(64, 'a');
    const std::string strChunkB = std::string(64, 'b');
    std::vector<ChunkDigestInfo> vDigests(2);
    vDigests[0].m_strChunkId = strChunkA;
    vDigests[0].m_u64Length = 10;
    vDigests[0].m_strSha256 = strChunkA;
    vDigests[1].m_strChunkId = strChunkB;
    vDigests[1].m_u64Length = 20;
    vDigests[1].m_strSha256 = strChunkB;
    const auto optMissing = transport.exchangeDigest("node-2", 9, vDigests);
    check(optMissing.has_value(), "修复 RPC：ExchangeDigest 往返成功");
    if (optMissing.has_value()) {
        check(optMissing->size() == 1 && optMissing->at(0).m_strChunkId == strChunkB,
              "修复 RPC：摘要交换只回缺失/不符的块");
    }

    const auto optClaim = transport.claimRepairTask("node-2", 9, strChunkA, 7, "node-3");
    check(optClaim.has_value(), "修复 RPC：ClaimRepairTask 往返成功");
    if (optClaim.has_value()) {
        check(optClaim->m_bAccepted, "修复 RPC：领取应答 accepted");
        check(optClaim->m_strTaskId == "repair/" + strChunkA + "/7",
              "修复 RPC：任务 ID 往返一致");
        check(optClaim->m_i64LeaseExpiresMs == 123456, "修复 RPC：租约截止往返一致");
        check(optClaim->m_strDetail == "ok:node-1", "修复 RPC：请求头身份传给后端");
    }

    const auto optReport =
        transport.reportRepairProgress("node-2", "repair/" + strChunkA + "/7", false, "retry");
    check(optReport.has_value() && optReport->m_bRecorded, "修复 RPC：ReportRepairProgress 往返成功");
    if (optReport.has_value()) {
        check(optReport->m_i64NextRetryMs == 5000, "修复 RPC：失败回报带回重试建议");
    }
    server.stop();
}

// P3-1 W3/W4：引擎入口的成员变更与 Membership 上报。单节点加入 learner 后，
// Membership 必须区分 ACTIVE/voter 与 LEARNING/learner；重启后仍以持久化 conf 为准。
void testEngineMembershipChangeReporting(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathConf = pathRoot / "engine-membership";
    fs::remove_all(pathConf);
    sp::Config config = makeEngineConfig(pathConf);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    {
        DistributedEngine engine(config);
        check(engine.start(), "引擎成员：引擎启动");
        waitEngineLeader(engine, "引擎成员");
        std::string strError;
        check(engine.changeMembership({"node-1"}, {"node-2"}, strError).has_value(),
              "引擎成员：加入 learner 成功");
        std::string strLeaderId;
        const std::vector<NodeRecord> vNodes = engine.onMembership(strLeaderId);
        check(vNodes.size() == 2, "引擎成员：Membership 返回 voters+learners");
        if (vNodes.size() == 2) {
            check(vNodes[0].m_strNodeId == "node-1" && vNodes[0].m_bVoter &&
                      vNodes[0].m_strState == "ACTIVE",
                  "引擎成员：投票成员 ACTIVE/voter");
            check(vNodes[1].m_strNodeId == "node-2" && !vNodes[1].m_bVoter &&
                      vNodes[1].m_strState == "LEARNING",
                  "引擎成员：learner LEARNING/非 voter");
        }
        engine.stop();
    }
    {
        DistributedEngine engine(config);
        check(engine.start(), "引擎成员：重启启动");
        waitEngineLeader(engine, "引擎成员：重启");
        std::string strLeaderId;
        const std::vector<NodeRecord> vNodes = engine.onMembership(strLeaderId);
        check(vNodes.size() == 2 && vNodes[1].m_strNodeId == "node-2",
              "引擎成员：重启后 learner 仍在（持久化 conf）");
        engine.stop();
    }
}

#ifdef SP_HAVE_NODE_RPC
void testRpcControlConnectionIsolatedFromBulk() {
    using namespace sp::engine;
    class ControlObserver final : public sp::rpc::RaftTransport::Service {
    public:
        std::vector<std::string> m_vPeers;
        grpc::Status AppendEntries(grpc::ServerContext *pCtx,
                                   const sp::rpc::AppendEntriesRequest *pReq,
                                   sp::rpc::AppendEntriesResponse *pRes) override {
            m_vPeers.push_back(pCtx->peer());
            pRes->set_term(pReq->header().term());
            pRes->set_success(true);
            return grpc::Status::OK;
        }
    } control;
    std::promise<void> promiseEntered;
    std::promise<void> promiseRelease;
    class BulkObserver final : public sp::rpc::ChunkService::Service {
    public:
        std::vector<std::string> m_vPeers;
        std::promise<void> &m_entered;
        std::shared_future<void> m_release;
        BulkObserver(std::promise<void> &entered, std::shared_future<void> release)
            : m_entered(entered), m_release(std::move(release)) {}
        grpc::Status ReplicateChunk(grpc::ServerContext *pCtx,
                                    const sp::rpc::ReplicateChunkRequest *pReq,
                                    sp::rpc::ReplicateChunkResponse *pRes) override {
            m_vPeers.push_back(pCtx->peer());
            if (m_vPeers.size() == 1) {
                m_entered.set_value();
                m_release.wait();
            }
            pRes->set_durable(pReq->data().size() == (8ULL << 20));
            return grpc::Status::OK;
        }
    } bulk(promiseEntered, promiseRelease.get_future().share());
    grpc::ServerBuilder builder;
    int nPort = 0;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &nPort);
    builder.SetMaxReceiveMessageSize(9 << 20);
    builder.RegisterService(&control);
    builder.RegisterService(&bulk);
    auto upServer = builder.BuildAndStart();
    check(upServer != nullptr && nPort > 0, "RPC 通道隔离：真实 gRPC 服务启动");
    if (upServer == nullptr) return;
    sp::Config config;
    config.m_strNodeId = "node-1";
    config.m_vNodeEndpoints = {{"node-2", "127.0.0.1:" + std::to_string(nPort)}};
    NodeRpcTransport transport(config);
    AppendEntriesArgs args;
    args.m_u64Term = 1;
    args.m_strLeaderId = "node-1";
    const auto optWarm = transport.appendEntries("node-2", args);
    check(optWarm.has_value() && optWarm->m_bSuccess, "RPC 通道隔离：控制连接预热");
    const std::string strData(8ULL << 20, 'x');
    auto futureWrite = std::async(std::launch::async, [&] {
        return transport.writeChunk("node-2", sp::sha256Hex(strData), 1,
                                    strData.data(), strData.size());
    });
    check(promiseEntered.get_future().wait_for(std::chrono::seconds(5)) ==
              std::future_status::ready, "RPC 通道隔离：大块 RPC 已进入阻塞处理器");
    const auto optHeartbeat = transport.appendEntries("node-2", args);
    check(optHeartbeat.has_value() && optHeartbeat->m_bSuccess &&
              futureWrite.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready,
          "RPC 通道隔离：大块 RPC 阻塞时心跳仍成功");
    promiseRelease.set_value();
    check(futureWrite.get() == sp::ReplicaWriteStatus::kDurable, "RPC 通道隔离：大块 RPC 释放后完成");
    check(transport.writeChunk("node-2", sp::sha256Hex(strData), 1, strData.data(), strData.size()) ==
              sp::ReplicaWriteStatus::kDurable, "RPC 通道隔离：数据连接可复用");
    const auto optAfter = transport.appendEntries("node-2", args);
    check(optAfter.has_value() && optAfter->m_bSuccess, "RPC 通道隔离：控制连接继续可用");
    check(control.m_vPeers.size() == 3 && bulk.m_vPeers.size() == 2 &&
              control.m_vPeers[0] == control.m_vPeers[1] &&
              control.m_vPeers[1] == control.m_vPeers[2] &&
              bulk.m_vPeers[0] == bulk.m_vPeers[1] &&
              control.m_vPeers[0] != bulk.m_vPeers[0],
          "RPC 通道隔离：同类复用连接，控制与大块流量使用不同 TCP peer");
    upServer->Shutdown();
}

void testRpcHeaderIdentityUsesCommittedMembership(const fs::path &pathRoot) {
    using namespace sp::engine;
    sp::Config config = makeEngineConfig(pathRoot / "rpc-header-identity");
    config.m_vClusterNodes = {"node-1", "node-2"};

    StubMemberBackend backendMember{true};
    check(rpcHeaderNodeAccepted(config, &backendMember, "node-3"),
          "身份判定：已提交配置认可的新成员被接受（即使不在静态 CLUSTER_NODES 里）");

    StubMemberBackend backendStranger{false};
    check(!rpcHeaderNodeAccepted(config, &backendStranger, "node-2"),
          "身份判定：已提交配置否认时，静态表里的名字也不能放行（配置权威）");

    StubMemberBackend backendNoView{std::nullopt};
    check(!rpcHeaderNodeAccepted(config, &backendNoView, "node-3"),
          "身份判定：无成员视图时退回静态表，表外节点仍被拒");
    check(rpcHeaderNodeAccepted(config, &backendNoView, "node-2"),
          "身份判定：无成员视图时静态表内的节点照旧放行");
    check(!rpcHeaderNodeAccepted(config, nullptr, "node-3"),
          "身份判定：完全没有后端时退回静态表，表外节点被拒");
}
#endif  // SP_HAVE_NODE_RPC

// ---- P0-1 步骤 2：并行复制 + 多数派早返回 ----
// 判别性：把 replicateToFollowers 改回"逐 peer 串行、等全部应答"后，下面的
// 400ms 慢 peer 用例必然超时失败；把"成功合并"误改回"仅最新一轮才合并"后，慢 peer
// 追平用例失败；把多数派判定改为"任一应答即可"后，无多数派用例失败。
void testRaftParallelReplicationEarlyQuorum(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-parallel-quorum";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
    ControlledTransport transport;
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  []() { return std::string(); }, [](const std::string &) { return true; });
    node.start();
    for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.isLeader(), "并行复制：三节点选出 Leader");

    // node-2 的复制延迟 400ms（> 心跳 100ms）：串行实现下写延迟下界 = 400ms + ；
    // 并行 + 多数派早返回应远小于它（node-3 立刻应答，self+node-3 即多数派）。
    transport.setPeerDelayMs("node-2", 400);
    const uint64_t u64CommitBefore = node.commitIndex();
    const auto tpStart = std::chrono::steady_clock::now();
    const auto optResult = node.propose("{\"op\":\"parallel_early\"}");
    const int64_t i64ElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now() - tpStart)
                                     .count();
    check(optResult.has_value(), "并行复制：慢 peer 不阻止多数派提交");
    check(i64ElapsedMs < 300, "并行复制：多数派达标即返回（实测 " +
                                  std::to_string(i64ElapsedMs) + " ms，慢 peer 延迟 400ms）");
    check(node.commitIndex() > u64CommitBefore, "并行复制：提交索引前进");
    const uint64_t u64Index = optResult->first;
    check(node.matchIndexForTest("node-3") >= u64Index,
          "并行复制：快 peer 的 matchIndex 已覆盖提交索引");

    // 慢 peer 的迟到应答仍要合并（单调 max）：否则 RTT > 心跳的 peer 永远追不上。
    bool bSlowCaughtUp = false;
    for (int nWaited = 0; nWaited < 4000 && !bSlowCaughtUp; nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        bSlowCaughtUp = node.matchIndexForTest("node-2") >= u64Index;
    }
    check(bSlowCaughtUp, "并行复制：慢 peer 的迟到应答仍被合并（matchIndex 单调追平）");
    transport.setPeerDelayMs("node-2", 0);
    node.stop();
}

// 语义不变量③：单节点（无 peer）路径不变——不派发任何复制作业、不等多数派
// 往返，propose 只受本地持久化耗时约束。
void testRaftParallelReplicationSingleNode(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-parallel-single";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    ControlledTransport transport;
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  []() { return std::string(); }, [](const std::string &) { return true; });
    node.start();
    for (int nWaited = 0; nWaited < 3000 && !node.isLeader(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.isLeader(), "并行复制单节点：立即成为 Leader");
    const auto tpStart = std::chrono::steady_clock::now();
    const auto optFirst = node.propose("{\"op\":\"single_a\"}");
    const auto optSecond = node.propose("{\"op\":\"single_b\"}");
    const int64_t i64ElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now() - tpStart)
                                     .count();
    check(optFirst.has_value() && optSecond.has_value(),
          "并行复制单节点：连续 propose 均提交成功（无 peer 也满足多数派）");
    check(node.commitIndex() >= (optSecond.has_value() ? optSecond->first : 0) &&
              node.appliedIndex() == node.commitIndex(),
          "并行复制单节点：提交与施加边界一致");
    check(i64ElapsedMs < 2000,
          "并行复制单节点：不等待复制往返（实测 " + std::to_string(i64ElapsedMs) + " ms）");
    check(transport.appendCalls() == 0, "并行复制单节点：没有对 peer 的复制调用");
    node.stop();
}

void testRaftParallelReplicationRequiresMajority(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-parallel-majority";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
    ControlledTransport transport;
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  []() { return std::string(); }, [](const std::string &) { return true; });
    node.start();
    for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.isLeader(), "并行复制语义：三节点选出 Leader");
    // 两个 peer 都不可达：只有自身一份，不构成多数派 → 不得提交。
    transport.setDropReplies(true);
    const uint64_t u64CommitBefore = node.commitIndex();
    const auto optResult = node.propose("{\"op\":\"no_quorum\"}");
    check(!optResult.has_value(), "并行复制语义：多数派不可达时 propose 失败");
    check(node.commitIndex() == u64CommitBefore,
          "并行复制语义：多数派不可达时 commitIndex 不前进");
    transport.setDropReplies(false);
    node.stop();
}

void testRaftParallelReplicationStaleReplyIgnored(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-parallel-stale";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
    ControlledTransport transport;
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  []() { return std::string(); }, [](const std::string &) { return true; });
    node.start();
    for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.isLeader(), "并行复制迟到应答：三节点选出 Leader");
    const uint64_t u64MatchSlowBefore = node.matchIndexForTest("node-2");
    // node-2 的应答晚到 300ms；本节点先靠 node-3 提交，再在迟到应答到达前换任。
    transport.setPeerDelayMs("node-2", 300);
    const auto optResult = node.propose("{\"op\":\"stale_late\"}");
    check(optResult.has_value(), "并行复制迟到应答：多数派提交成功");
    RequestVoteArgs argsVote;
    argsVote.m_u64Term = node.currentTerm() + 5;
    argsVote.m_strCandidateId = "node-3";
    argsVote.m_u64LastLogIndex = node.appliedIndex();
    argsVote.m_u64LastLogTerm = node.currentTerm();
    (void)node.handleRequestVote(argsVote);  // 退位：任期+5
    check(!node.isLeader(), "并行复制迟到应答：更高任期投票使本节点退位");
    // 等待迟到应答结算（它必须被逐条身份校验丢弃，不得推进 matchIndex）。
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    check(node.matchIndexForTest("node-2") == u64MatchSlowBefore,
          "并行复制迟到应答：退位后的迟到应答被身份校验丢弃（matchIndex 不前进）");
    transport.setPeerDelayMs("node-2", 0);
    node.stop();
}

void testRaftReplicationQueueRejectsOlderDispatch(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-replication-enqueue-order";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
    RaftNode node(config, "node-1", nullptr,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  [] { return std::string(); }, [](const std::string &) { return true; });
    node.start();
    check(node.enqueueReplicationSeqForTest("node-2", 100) == 100,
          "复制队列：接纳新派发序号");
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    check(node.enqueueReplicationSeqForTest("node-2", 99) == 100 &&
              node.enqueueReplicationSeqForTest("node-2", 100) == 100,
          "复制队列：已出队的新作业也不会被迟到旧参数或重复序号覆盖");
    check(node.enqueueReplicationSeqForTest("node-2", 101) == 101,
          "复制队列：更大的派发序号仍能推进");
    node.stop();
}

void testRaftReplicationRetriesTransientRpcWithoutTicker(const fs::path &pathRoot) {
    using namespace sp::engine;
    class TransientTransport : public ControlledTransport {
    public:
        std::atomic<int> m_nNode2Calls{0};
        std::atomic<int> m_nNode3Calls{0};

        std::optional<AppendEntriesReply> appendEntries(
            const std::string &strPeer, const AppendEntriesArgs &args) override {
            auto &nCalls = strPeer == "node-2" ? m_nNode2Calls : m_nNode3Calls;
            if (nCalls.fetch_add(1) == 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(60));
                return std::nullopt;
            }
            return ControlledTransport::appendEntries(strPeer, args);
        }
    } transport;
    const fs::path pathNode = pathRoot / "raft-replication-transient-retry";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
    {
        RaftLog log(config, "node-1");
        log.open();
        log.setTermAndVote(1, "node-1");
        log.close();
    }
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  [] { return std::string(); }, [](const std::string &) { return true; });
    node.start();
    node.forceBecomeLeaderForTest();
    // 整个窗口不调用 tick，也没有后续业务请求替本条日志投递新作业。
    const auto optResult = node.propose("{\"op\":\"after-transient-rpc\"}");
    check(optResult.has_value() && node.appliedIndex() >= optResult->first,
          "复制重试：瞬时 RPC 失败后在原提交期限内取得真实施加结果");
    check(transport.m_nNode2Calls.load() >= 2 || transport.m_nNode3Calls.load() >= 2,
          "复制重试：发送者确实以新作业完成后续尝试");
    node.stop();
}

void testRaftProposeWaitsForSlowReplicationPeer(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-propose-slow-replication-peer";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
    ControlledTransport transport;
    // 一个慢副本仍然是可用多数派的一部分；提交不能在旧 300ms 窗口内提前返回
    // database_unavailable。两个对端都延迟，确保用例走真实的多数派等待路径。
    transport.setPeerDelayMs("node-2", 350);
    transport.setPeerDelayMs("node-3", 350);
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  [] { return std::string(); }, [](const std::string &) { return true; });
    node.start();
    node.forceBecomeLeaderForTest();
    const auto optResult = node.propose("{\"op\":\"slow-replication-peer\"}");
    check(optResult.has_value() && node.appliedIndex() >= optResult->first,
          "复制等待：350ms 慢副本仍在提交窗口内取得真实施加结果");
    node.stop();
}

void testRaftReplicationCatchupDoesNotRequireTicker(const fs::path &pathRoot) {
    using namespace sp::engine;
    class CatchupTransport final : public ControlledTransport {
    public:
        std::mutex m_mtxProgress;
        std::map<std::string, uint64_t> m_mapDurable;
        std::map<std::string, int> m_mapPeerBatches;  // 每个 peer 的非空批次数
        std::atomic<int> m_nConflicts{0};
        std::atomic<int> m_nBatches{0};

        std::optional<AppendEntriesReply> appendEntries(
            const std::string &strPeer, const AppendEntriesArgs &args) override {
            std::lock_guard<std::mutex> lkGuard(m_mtxProgress);
            AppendEntriesReply reply;
            reply.m_u64Term = args.m_u64Term;
            uint64_t &u64Durable = m_mapDurable[strPeer];
            if (args.m_u64PrevLogIndex > u64Durable) {
                reply.m_u64ConflictIndex = u64Durable + 1;
                ++m_nConflicts;
                return reply;
            }
            reply.m_bSuccess = true;
            u64Durable = std::max(u64Durable, args.m_u64PrevLogIndex +
                                                args.m_vEntries.size());
            if (!args.m_vEntries.empty()) {
                ++m_nBatches;
                ++m_mapPeerBatches[strPeer];
            }
            return reply;
        }
    } transport;
    const fs::path pathNode = pathRoot / "raft-replication-catchup-no-ticker";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
    {
        RaftLog log(config, "node-1");
        log.open();
        log.setTermAndVote(1, "node-1");
        // 预置 10 条未提交前缀：未提交前缀 10 + force-leader 的 noop 1 = 11 > 8
        // （kApplyAdmissionWindow），保留原用例的本地入口背压分支。前两条 (~600KiB) 合起来
        // 放不进 1MiB 的 AppendEntries 预算，因此复制必须拆成多次非空批次；其余 8 条保持
        // 微小，避免 70 次逐条 fsync，也不改任何预算常量。
        const std::string strPad(600 * 1024, 'x');
        std::vector<LogEntry> vEntries;
        for (uint64_t u64Index = 1; u64Index <= 10; ++u64Index) {
            LogEntry entry;
            entry.m_u64Index = u64Index;
            entry.m_u64Term = 1;
            entry.m_strPayload =
                u64Index <= 2
                    ? sp::dumpJson({{"op", "catchup-prefix"}, {"pad", strPad}, {"index", u64Index}})
                    : sp::dumpJson({{"op", "catchup-prefix"}, {"index", u64Index}});
            vEntries.push_back(std::move(entry));
        }
        check(log.append(vEntries), "复制追赶：持久化超过一批的未提交前缀");
    }
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  [] { return std::string(); }, [](const std::string &) { return true; });
    node.start();
    node.forceBecomeLeaderForTest();
    // 无 ticker、无后续写入：冲突回退与后续每个非空批次成功后都必须自行继续，
    // 否则尾部已落盘条目会空等完整提交窗口，并被误报为数据库不可用。
    const auto optResult = node.propose("{\"op\":\"catchup-tail\"}");
    check(optResult.has_value() && node.appliedIndex() >= optResult->first,
          "复制追赶：冲突回退及多批确认无需 ticker 即在原期限内施加尾部");
    check(transport.m_nConflicts.load() > 0 && transport.m_nBatches.load() >= 2,
          "复制追赶：确实经过冲突提示与多次非空日志批次");
    // 发送线程可能仍在写 progress：先停节点再在锁内取样，避免无锁读取 m_mapPeerBatches。
    // 判别性：单个 peer 自己就必须跨 >=2 个非空批次，且它的 durable 前缀确实到达返回尾部；
    // 把所有 peer 的批次数加起来可能每个只 1 批而误判为"多批"。
    node.stop();
    bool bOnePeerMultiBatch = false;
    bool bPeerReachedTail = false;
    {
        std::lock_guard<std::mutex> lkProgress(transport.m_mtxProgress);
        for (const auto &[strPeer, nPeerBatches] : transport.m_mapPeerBatches) {
            if (nPeerBatches < 2) continue;
            bOnePeerMultiBatch = true;
            const auto iterDurable = transport.m_mapDurable.find(strPeer);
            if (optResult.has_value() && iterDurable != transport.m_mapDurable.end() &&
                iterDurable->second >= optResult->first)
                bPeerReachedTail = true;
        }
    }
    check(bOnePeerMultiBatch, "复制追赶：单个 peer 自己跨 >=2 个非空批次追平");
    check(bPeerReachedTail, "复制追赶：该 peer 的 durable 前缀确实到达返回尾部");
}

void testRaftLowerTermReplyCannotConfirmReplication(const fs::path &pathRoot) {
    using namespace sp::engine;
    class OldTermTransport final : public ControlledTransport {
    public:
        std::optional<AppendEntriesReply> appendEntries(
            const std::string &strPeer, const AppendEntriesArgs &args) override {
            auto optReply = ControlledTransport::appendEntries(strPeer, args);
            if (optReply) {
                optReply->m_u64Term = args.m_u64Term - 1;
                optReply->m_bHasAppliedIndex = true;
                optReply->m_u64AppliedIndex = 1000;
            }
            return optReply;
        }
    } transport;
    const fs::path pathNode = pathRoot / "raft-old-term-replication-reply";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
    {
        RaftLog log(config, "node-1");
        log.open();
        log.setTermAndVote(5, "node-1");
    }
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  [] { return std::string(); }, [](const std::string &) { return true; });
    node.start();
    node.forceBecomeLeaderForTest();
    const auto optResult = node.propose("{}");
    check(!optResult && node.commitIndex() == 0 && node.appliedIndex() == 0,
          "低任期回包：success/施加反馈不能确认当前任期日志，多数派条件不被绕过");
    check(!node.readIndex(), "低任期回包：不能用于当前读取的领导身份确认");
    node.stop();
}

// 反馈容量约束的是“继续施加中的副本”，不是新的 quorum 条件。
// 不运行 ticker：等待者自身必须刷新反馈并在停滞租约到期时继续前进。
void testRaftPeerApplyFeedbackAdmission(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathLog = pathRoot / "peer-apply-admission.log";
    fs::create_directories(pathRoot);
    fs::remove(pathLog);
    sp::logConfigure(pathLog.string(), "", sp::LogLevel::kWarn);
    const auto fnBlockedCount = [] {
        const std::string strMetrics = "\n" + sp::Metrics::instance().render();
        const std::string strName = "\nsp_raft_peer_apply_capacity_blocked_checks_total ";
        const auto nAt = strMetrics.find(strName);
        return nAt == std::string::npos ? uint64_t{0} :
            std::stoull(strMetrics.substr(nAt + strName.size()));
    };
    for (int nMode = 0; nMode < 6; ++nMode) {
        class FeedbackTransport final : public ControlledTransport {
        public:
            std::atomic<uint64_t> m_u64Applied{0};
            bool m_bSupported = true;
            std::optional<AppendEntriesReply> appendEntries(
                const std::string &strPeer, const AppendEntriesArgs &args) override {
                auto optReply = ControlledTransport::appendEntries(strPeer, args);
                if (optReply && strPeer == "node-2") {
                    optReply->m_bHasAppliedIndex = m_bSupported;
                    optReply->m_u64AppliedIndex = m_u64Applied.load();
                }
                return optReply;
            }
        } transport;
        transport.m_bSupported = nMode != 2;
        const fs::path pathNode = pathRoot / ("raft-peer-apply-feedback-" + std::to_string(nMode));
        fs::remove_all(pathNode);
        sp::Config config = makeEngineConfig(pathNode);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
        if (nMode == 4) {
            config.m_vClusterNodes = {"node-1", "node-3"};
            RaftLog log(config, "node-1");
            log.open();
            RaftConfState conf;
            conf.m_vVoters = config.m_vClusterNodes;
            conf.m_vLearners = {"node-2"};
            conf.m_bSeeded = true;
            check(log.saveConfState(conf), "副本容量：预置不参与 quorum 的 learner");
        }
        if (nMode == 3) {
            // 新 Leader 继承较长前缀，反馈为 0 的副本尚在追赶，不能持有入口容量。
            RaftLog log(config, "node-1");
            log.open();
            std::vector<LogEntry> vEntries;
            for (uint64_t u64Index = 1; u64Index <= 32; ++u64Index)
                vEntries.push_back({0, u64Index, "{}"});
            check(log.append(vEntries), "副本容量：预置新副本尚未追上的长前缀");
        }
        if (nMode <= 1) {
            // 模式 0/1：预置 1..13 为**已提交且已施加**，使反馈为 0 的副本在接近
            // 入口窗口边界（16）时才激活，而不是在窗口起点（12/14）就因租约到期释放容量。
            // 之后 force-leader 的 noop 落在 14，再 2 条真实 propose 填到 16：
            // 预置 13 + noop 1 + 2 = 16，与窗口常量逐一对应。
            RaftLog log(config, "node-1");
            log.open();
            log.setTermAndVote(1, "node-1");
            std::vector<LogEntry> vPreseed;
            for (uint64_t u64Index = 1; u64Index <= 13; ++u64Index)
                vPreseed.push_back({1, u64Index, "{}"});
            check(log.append(vPreseed, 13) && log.setLastApplied(13),
                  "副本容量：预置 1..13 为已提交且已施加（模式 0/1 边界现场）");
            log.close();
        }
        RaftNode node(config, "node-1", &transport,
                      [](uint64_t, const std::string &) { return std::string("{}"); },
                      [] { return std::string(); }, [](const std::string &) { return true; });
        node.start();
        node.forceBecomeLeaderForTest();
        if (nMode >= 2 && nMode <= 4) {
            const uint64_t u64BlockedBefore = fnBlockedCount();
            bool bSuccess = true;
            for (int n = 0; n < 24; ++n) bSuccess = node.propose("{}").has_value() && bSuccess;
            check(bSuccess && fnBlockedCount() == u64BlockedBefore, nMode == 2 ? "副本容量：旧协议未声明反馈，默认零值不施加背压" :
                                       (nMode == 3 ? "副本容量：尚在追赶的新副本不阻断多数派继续写入" :
                                                     "副本容量：learner 反馈不持有投票副本的入口容量"));
            node.stop();
            continue;
        }
        bool bFilled = true;
        if (nMode <= 1) {
            // 预置 13 + noop(14) + 2 条 propose(15,16) 恰填到入口窗口边界 16。
            for (int n = 0; n < 2; ++n) bFilled = node.propose("{}").has_value() && bFilled;
        } else {
            // 模式 5：无预置，no-op 占索引 1；最多 16 个尚未施加的条目是两级入口窗口。
            for (int n = 0; n < 15; ++n) bFilled = node.propose("{}").has_value() && bFilled;
        }
        check(bFilled && node.commitIndex() == 16, "副本容量：原 quorum 正常提交到窗口边界");
        if (nMode == 5) {
            node.forceBecomeLeaderForTest();
            auto futureNewEpoch = std::async(std::launch::async, [&] { return node.propose("{}"); });
            const bool bFresh = futureNewEpoch.wait_for(std::chrono::milliseconds(200)) ==
                std::future_status::ready;
            const auto optNewEpoch = futureNewEpoch.get();
            check(bFresh && optNewEpoch && optNewEpoch->first == 18,
                  "副本容量：重新当选清除旧代际容量，不能沿用旧进度阻塞新 Leader");
            node.stop();
            continue;
        }
        auto futureWrite = std::async(std::launch::async, [&] { return node.propose("{}"); });
        const bool bWaiting = futureWrite.wait_for(std::chrono::milliseconds(50)) ==
            std::future_status::timeout;
        check(bWaiting && node.commitIndex() == 16,
              "副本容量：反馈落后时在追加之前等待，不继续制造复制积压");
        if (nMode == 0) transport.m_u64Applied.store(16);
        const bool bFinished = futureWrite.wait_for(std::chrono::seconds(2)) ==
            std::future_status::ready;
        if (!bFinished) std::quick_exit(1);
        const auto optResult = futureWrite.get();
        check(optResult && optResult->first == 17,
              nMode == 0 ? "副本容量：取得前进反馈后无需 ticker 即释放容量" :
                           "副本容量：重复 ACK 不续施加租约，停滞副本不能永久阻断多数派");
        node.stop();
    }
    sp::logShutdown();
    const std::string strLog = readFileBytesForTest(pathLog.string());
    sp::logConfigure("", "", sp::LogLevel::kInfo);
    bool bSlow = false;
    bool bExpired = false;
    size_t nSlowEvents = 0;
    std::istringstream streamLog(strLog);
    std::string strLine;
    while (std::getline(streamLog, strLine)) {
        const auto jsLine = sp::parseJsonStrict(strLine, "peer apply admission diagnostic");
        if (jsLine.value("event", "") == "engine.raft_peer_apply_admission_slow") {
            if (jsLine.value("last_index", uint64_t{0}) == 16) ++nSlowEvents;
            bSlow = bSlow || (jsLine.value("elapsed_ms", 0.0) >= 50.0 &&
                jsLine.value("peer_window", 0) == 16 && jsLine.contains("last_applied") &&
                jsLine.contains("last_index") && jsLine.contains("peers"));
        }
        if (jsLine.value("event", "") == "engine.raft_peer_apply_capacity_expired") {
            bExpired = bExpired || (jsLine.value("peer", "") == "node-2" &&
                jsLine.value("progress_idle_ms", int64_t{0}) >= 500 &&
                jsLine.value("action", "") == "release_soft_capacity");
        }
    }
    check(bSlow && bExpired && nSlowEvents <= 2,
          "副本容量日志：慢等待含双方边界，到期含动作，同一批次不重复刷日志");
}

void testRaftReplicationAckDoesNotWaitForApply(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-ack-independent-of-apply";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-2";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
    std::promise<void> promiseEntered;
    std::promise<void> promiseRelease;
    const auto futureRelease = promiseRelease.get_future().share();
    RaftNode node(config, "node-2", nullptr,
                  [&promiseEntered, &futureRelease](uint64_t, const std::string &) {
                      promiseEntered.set_value();
                      futureRelease.wait();
                      return std::string("{}");
                  }, [] { return std::string(); },
                  [](const std::string &) { return true; });
    node.start();
    AppendEntriesArgs args;
    args.m_u64Term = 1;
    args.m_strLeaderId = "node-1";
    args.m_u64LeaderCommit = 1;
    LogEntry entry;
    entry.m_u64Term = 1;
    entry.m_u64Index = 1;
    entry.m_strPayload = "{\"op\":\"blocked-apply\"}";
    args.m_vEntries.push_back(entry);
    auto futureAppend = std::async(std::launch::async, [&node, &args] {
        return node.handleAppendEntries(args);
    });
    const bool bEntered = promiseEntered.get_future().wait_for(
        std::chrono::seconds(2)) == std::future_status::ready;
    const bool bAckBeforeApply = futureAppend.wait_for(
        std::chrono::milliseconds(100)) == std::future_status::ready;
    AppendEntriesArgs heartbeat = args;
    heartbeat.m_u64PrevLogIndex = 1;
    heartbeat.m_u64PrevLogTerm = 1;
    heartbeat.m_vEntries.clear();
    auto futureHeartbeat = std::async(std::launch::async, [&node, &heartbeat] {
        return node.handleAppendEntries(heartbeat);
    });
    const bool bHeartbeatBeforeApply = futureHeartbeat.wait_for(
        std::chrono::milliseconds(100)) == std::future_status::ready;
    const bool bNotApplied = node.appliedIndex() == 0 && node.commitIndex() == 1;
    promiseRelease.set_value();
    const auto optAppend = futureAppend.get();
    const auto optHeartbeat = futureHeartbeat.get();
    check(bEntered && bNotApplied, "复制 ACK：施加确实阻塞且未谎报 applied 边界");
    check(bAckBeforeApply && optAppend.has_value() && optAppend->m_bSuccess,
          "复制 ACK：日志持久化后无需等待状态机施加");
    check(bHeartbeatBeforeApply && optHeartbeat.has_value() && optHeartbeat->m_bSuccess,
          "复制 ACK：施加阻塞期间后续心跳仍及时确认");
    check(optHeartbeat && optHeartbeat->m_bHasAppliedIndex &&
              optHeartbeat->m_u64AppliedIndex == 0,
          "复制 ACK：反馈明确支持但不把已提交/未施加的条目当作 applied");
    for (int nWaited = 0; nWaited < 2000 && node.appliedIndex() < 1; nWaited += 5) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    check(node.appliedIndex() == 1, "复制 ACK：解除磁盘阻塞后施加到提交边界");
    node.stop();
}

void testRaftAppliedPersistenceDoesNotBlockHeartbeat(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-applied-persist-heartbeat";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-2";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
    RaftNode node(config, "node-2", nullptr,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  [] { return std::string(); }, [](const std::string &) { return true; });
    node.start();
    std::promise<void> promiseEntered;
    std::promise<void> promiseRelease;
    const auto futureRelease = promiseRelease.get_future().share();
    node.setTestLastAppliedBeforePersist([&] {
        promiseEntered.set_value();
        futureRelease.wait();
    });
    AppendEntriesArgs args;
    args.m_u64Term = 1;
    args.m_strLeaderId = "node-1";
    args.m_u64LeaderCommit = 1;
    args.m_vEntries = {{1, 1, "ordinary-command"}};
    const auto optAppend = node.handleAppendEntries(args);
    const bool bEntered = promiseEntered.get_future().wait_for(
        std::chrono::seconds(2)) == std::future_status::ready;
    const bool bUnpublished = node.appliedIndex() == 0;
    args.m_u64PrevLogIndex = 1;
    args.m_u64PrevLogTerm = 1;
    args.m_vEntries.clear();
    auto futureHeartbeat = std::async(std::launch::async, [&] {
        return node.handleAppendEntries(args);
    });
    const bool bHeartbeatReady = futureHeartbeat.wait_for(
        std::chrono::milliseconds(100)) == std::future_status::ready;
    promiseRelease.set_value();
    const auto optHeartbeat = futureHeartbeat.get();
    check(bEntered && bUnpublished && optAppend && optAppend->m_bSuccess,
          "applied 持久化：前条日志已 durable，但未谎报 applied 边界");
    check(bHeartbeatReady && optHeartbeat && optHeartbeat->m_bSuccess,
          "applied 持久化：独立 last_applied 写入阻塞不能卡住后续心跳");
    check(optHeartbeat && optHeartbeat->m_bHasAppliedIndex &&
              optHeartbeat->m_u64AppliedIndex == 0,
          "applied 持久化：反馈不越过尚未完成的 last_applied 同步写入");
    for (int nWaited = 0; nWaited < 2000 && node.appliedIndex() < 1; nWaited += 5) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    check(node.appliedIndex() == 1, "applied 持久化：真实落盘后才发布已施加边界");
    node.stop();
}

void testRaftSlowApplyStageDiagnostics(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-apply-stage-diagnostics";
    fs::remove_all(pathNode);
    fs::create_directories(pathNode);
    const fs::path pathLog = pathNode / "stages.log";
    sp::logConfigure(pathLog.string(), "", sp::LogLevel::kWarn);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-2";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
    std::promise<void> promiseApplyEntered;
    std::promise<void> promiseApplyRelease;
    const auto futureApplyRelease = promiseApplyRelease.get_future().share();
    RaftNode node(config, "node-2", nullptr,
                  [&](uint64_t u64Index, const std::string &) {
                      if (u64Index == 1) {
                          promiseApplyEntered.set_value();
                          futureApplyRelease.wait();
                      }
                      return std::string("{}");
                  }, [] { return std::string(); }, [](const std::string &) { return true; });
    node.start();
    AppendEntriesArgs args;
    args.m_u64Term = 1;
    args.m_strLeaderId = "node-1";
    args.m_u64LeaderCommit = 1;
    args.m_vEntries = {{1, 1, R"({"op":"noop","secret":"test_sensitive_payload_must_not_be_logged"})"}};
    const auto optFirst = node.handleAppendEntries(args);
    const bool bApplyEntered = promiseApplyEntered.get_future().wait_for(
        std::chrono::seconds(2)) == std::future_status::ready;
    std::this_thread::sleep_for(std::chrono::milliseconds(70));
    promiseApplyRelease.set_value();
    for (int nWaited = 0; nWaited < 2000 && node.appliedIndex() < 1; nWaited += 5) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    std::promise<void> promiseSyncEntered;
    std::promise<void> promiseSyncRelease;
    const auto futureSyncRelease = promiseSyncRelease.get_future().share();
    node.setTestLastAppliedBeforePersist([&] {
        promiseSyncEntered.set_value();
        futureSyncRelease.wait();
    });
    args.m_u64PrevLogIndex = 1;
    args.m_u64PrevLogTerm = 1;
    args.m_u64LeaderCommit = 2;
    args.m_vEntries = {{1, 2, R"({"op":"noop"})"}};
    const auto optSecond = node.handleAppendEntries(args);
    const bool bSyncEntered = promiseSyncEntered.get_future().wait_for(
        std::chrono::seconds(2)) == std::future_status::ready;
    std::this_thread::sleep_for(std::chrono::milliseconds(70));
    const bool bNotPublished = node.appliedIndex() == 1;
    promiseSyncRelease.set_value();
    for (int nWaited = 0; nWaited < 2000 && node.appliedIndex() < 2; nWaited += 5) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const bool bApplied = node.appliedIndex() == 2;
    node.stop();
    sp::logShutdown();
    const std::string strLog = readFileBytesForTest(pathLog.string());
    sp::logConfigure("", "", sp::LogLevel::kInfo);
    check(optFirst && optFirst->m_bSuccess && optSecond && optSecond->m_bSuccess &&
              bApplyEntered && bSyncEntered && bNotPublished && bApplied,
          "慢施加诊断：两个阶段真实阻塞，未落盘时不提前发布 applied");
    bool bStateMachine = false;
    bool bSync = false;
    std::istringstream streamLog(strLog);
    std::string strLine;
    while (std::getline(streamLog, strLine)) {
        const auto jsLine = sp::parseJsonStrict(strLine, "slow apply diagnostic");
        if (jsLine.value("event", "") != "engine.raft_apply_stage_slow") continue;
        const bool bFields = jsLine.value("node_id", "") == "node-2" &&
            jsLine.value("op", "") == "noop" && jsLine.value("elapsed_ms", 0.0) >= 50.0 &&
            jsLine.value("thread_cpu_ms", -1.0) >= 0.0 &&
            jsLine.value("voluntary_switches", -1L) >= 0 &&
            jsLine.value("involuntary_switches", -1L) >= 0;
        if (jsLine.value("index", 0U) == 1 &&
            jsLine.value("phase", "") == "state_machine") bStateMachine = bFields;
        if (jsLine.value("index", 0U) == 2 &&
            jsLine.value("phase", "") == "last_applied_sync") bSync = bFields;
    }
    check(bStateMachine && bSync, "慢施加诊断：命令索引、阶段、CPU 和调度计数可关联");
    check(strLog.find("test_sensitive_payload_must_not_be_logged") == std::string::npos,
          "慢施加诊断：不记录命令正文");
    const std::string strMetrics = sp::Metrics::instance().render();
    check(strMetrics.find("sp_raft_apply_stage_seconds_count{phase=\"state_machine\"}") !=
              std::string::npos &&
          strMetrics.find("sp_raft_apply_stage_seconds_count{phase=\"last_applied_sync\"}") !=
              std::string::npos,
          "慢施加诊断：指标只以固定阶段作标签");
}

void testRaftAppliedPersistenceSerializesLifecycle(const fs::path &pathRoot) {
    using namespace sp::engine;
    for (const bool bSnapshot : {false, true}) {
        const fs::path pathNode = pathRoot / (bSnapshot
            ? "raft-applied-persist-snapshot" : "raft-applied-persist-close");
        fs::remove_all(pathNode);
        sp::Config config = makeEngineConfig(pathNode);
        RaftLog log(config, "node-1");
        log.open();
        check(log.append({{1, 1, "first"}, {1, 2, "second"}}, 2),
              "applied 生命周期：预置已提交日志");
        std::promise<void> promiseEntered;
        std::promise<void> promiseRelease;
        const auto futureRelease = promiseRelease.get_future().share();
        log.setLastAppliedBeforePersistForTest([&] {
            promiseEntered.set_value();
            futureRelease.wait();
        });
        auto futureApplied = std::async(std::launch::async, [&] {
            return log.setLastApplied(1);
        });
        const bool bEntered = promiseEntered.get_future().wait_for(
            std::chrono::seconds(2)) == std::future_status::ready;
        auto futureLifecycle = std::async(std::launch::async, [&] {
            if (bSnapshot) return log.completeSnapshotInstall(2);
            log.close();
            return true;
        });
        const bool bWaiting = futureLifecycle.wait_for(
            std::chrono::milliseconds(50)) == std::future_status::timeout;
        promiseRelease.set_value();
        const bool bApplied = futureApplied.get();
        const bool bLifecycle = futureLifecycle.get();
        check(bEntered && bWaiting && bApplied && bLifecycle,
              "applied 生命周期：关闭/快照收尾等待在飞持久化，不提前释放 DB");
        if (bSnapshot) log.close();
        log.openReadOnly();
        check(log.lastApplied() == (bSnapshot ? 2U : 1U) && log.commitIndex() == 2,
              "applied 生命周期：重开边界正确，较早写入不覆盖快照新边界");
        log.close();
    }
}

// 未获多数派确认的尾部不能提交，也不应在每次 tick/等待轮询时逐条查库。
// 用真实 RocksDB 点读计数区分协议工作量，不依赖机器速度或吞吐阈值。
void testRaftCommitScanSkipsUnreplicatedTail(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-commit-scan-unreplicated-tail";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
    {
        RaftLog log(config, "node-1");
        log.open();
        log.setTermAndVote(2, "node-1");
        check(log.currentTerm() == 2, "提交扫描：预置当前任期");
        std::vector<LogEntry> vEntries;
        for (uint64_t u64Index = 1; u64Index <= 512; ++u64Index) {
            vEntries.push_back({1, u64Index, "{\"op\":\"old-tail\"}"});
        }
        check(log.append(vEntries), "提交扫描：预置512条未确认旧任期日志");
    }
    ControlledTransport transport;
    transport.setDropReplies(true);
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  [] { return std::string(); }, [](const std::string &) { return true; });
    node.start();
    node.forceBecomeLeaderForTest();
    RaftLog::resetEntryReadCounterForTest();
    node.tick();
    const uint64_t u64Reads = RaftLog::entryReadCounterForTest();
    check(node.commitIndex() == 0, "提交扫描：仅Leader持久化不能越过多数派边界");
    std::cout << "Commit scan unreplicated-tail point reads: " << u64Reads << '\n';
    check(u64Reads <= 16,
          "提交扫描：多数派尚未覆盖的尾部不逐条读取任期（实际 " +
              std::to_string(u64Reads) + " 次）");
    transport.setDropReplies(false);
    for (int nWaited = 0; nWaited < 4000 && node.commitIndex() < 513; nWaited += 10) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(node.commitIndex() == 513,
          "提交扫描：本任期no-op获多数派确认后仍提交整个旧任期前缀");
    node.stop();
}

void testRaftAppendDispatchPrecedesNextAppend(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-append-dispatch-order";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    RaftNode node(config, "node-1", nullptr,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  [] { return std::string(); }, [](const std::string &) { return true; });
    node.start();
    for (int nWaited = 0; nWaited < 4000 && node.appliedIndex() == 0; nWaited += 10) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(node.isLeader() && node.appliedIndex() > 0, "追加派发：本任期 no-op 已施加");
    const uint64_t u64Before = node.commitIndex();
    std::promise<void> promiseEntered;
    std::promise<void> promiseRelease;
    const auto futureRelease = promiseRelease.get_future().share();
    std::atomic<int> nEntered{0};
    node.setTestProposeBeforeDispatch([&] {
        if (nEntered.fetch_add(1) == 0) {
            promiseEntered.set_value();
            futureRelease.wait();
        }
    });
    auto futureFirst = std::async(std::launch::async, [&] {
        return node.propose("{\"op\":\"first-dispatch\"}");
    });
    const bool bEntered = promiseEntered.get_future().wait_for(std::chrono::seconds(2)) ==
                          std::future_status::ready;
    std::promise<void> promiseSecondStarted;
    auto futureSecond = std::async(std::launch::async, [&] {
        promiseSecondStarted.set_value();
        return node.propose("{\"op\":\"second-dispatch\"}");
    });
    promiseSecondStarted.get_future().wait();
    const bool bSecondWaiting = futureSecond.wait_for(std::chrono::milliseconds(100)) ==
                                std::future_status::timeout;
    const bool bSecondNotAppended = nEntered.load() == 1 && node.commitIndex() == u64Before;
    promiseRelease.set_value();
    const auto optFirst = futureFirst.get();
    const auto optSecond = futureSecond.get();
    check(bEntered && bSecondWaiting && bSecondNotAppended,
          "追加派发：已落盘条目未派发时，后续追加不得抢先做 fsync");
    check(nEntered.load() == 2 && optFirst.has_value() && optSecond.has_value() &&
              optSecond->first == optFirst->first + 1 &&
              node.appliedIndex() == optSecond->first,
          "追加派发：释放窗口后两条均取得真实施加结果");
    node.stop();
}

void testRaftApplyPublicationPrecedesNewAppend(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-apply-publication-priority";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    RaftNode node(config, "node-1", nullptr,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  [] { return std::string(); }, [](const std::string &) { return true; });
    node.start();
    for (int nWaited = 0; nWaited < 4000 && node.appliedIndex() == 0; nWaited += 10) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(node.isLeader() && node.appliedIndex() > 0, "施加发布：本任期 no-op 已施加");
    std::promise<void> promiseEntered;
    std::promise<void> promiseRelease;
    const auto futureRelease = promiseRelease.get_future().share();
    std::atomic<bool> bFirst{true};
    node.setTestApplyBeforePublish([&] {
        if (bFirst.exchange(false)) {
            promiseEntered.set_value();
            futureRelease.wait();
        }
    });
    auto futureFirst = std::async(std::launch::async, [&] {
        return node.propose("{\"op\":\"first-publish\"}");
    });
    const bool bEntered = promiseEntered.get_future().wait_for(std::chrono::seconds(2)) ==
                          std::future_status::ready;
    const uint64_t u64Before = node.commitIndex();
    std::promise<void> promiseSecondStarted;
    auto futureSecond = std::async(std::launch::async, [&] {
        promiseSecondStarted.set_value();
        return node.propose("{\"op\":\"second-publish\"}");
    });
    promiseSecondStarted.get_future().wait();
    const bool bSecondWaiting = futureSecond.wait_for(std::chrono::milliseconds(100)) ==
                                std::future_status::timeout;
    const bool bNoNewCommit = node.commitIndex() == u64Before;
    promiseRelease.set_value();
    const auto optFirst = futureFirst.get();
    const auto optSecond = futureSecond.get();
    check(bEntered && bSecondWaiting && bNoNewCommit,
          "施加发布：已落盘结果待发布期间，新追加不抢占 Raft 锁做 fsync");
    check(optFirst.has_value() && optSecond.has_value() &&
              optSecond->first == optFirst->first + 1 &&
              node.appliedIndex() == optSecond->first,
          "施加发布：释放窗口后两次写按序取得真实施加结果");
    node.stop();
}

// ReadIndex 已有端到端 1s 期限；quorum 不能误用写复制的 300ms 窗口。
// 两个副本延迟 500ms 时仍可获得新鲜确认；永久失联和换任仍必须拒绝。
void testRaftReadIndexUsesSharedDeadline(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-read-shared-deadline";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
    ControlledTransport transport;
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  [] { return std::string(); },
                  [](const std::string &) { return true; });
    node.start();
    for (int nWaited = 0; nWaited < 4000 && node.appliedIndex() == 0; nWaited += 10) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const uint64_t u64Boundary = node.commitIndex();
    check(node.isLeader() && u64Boundary > 0, "读取期限：本任期 no-op 已施加");
    transport.setPeerDelayMs("node-2", 500);
    transport.setPeerDelayMs("node-3", 500);
    uint64_t u64ReadBoundary = 0;
    const auto tpStart = std::chrono::steady_clock::now();
    const bool bRead = node.readIndex(&u64ReadBoundary);
    const auto nElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - tpStart).count();
    check(bRead && u64ReadBoundary == u64Boundary && nElapsedMs >= 450 && nElapsedMs < 1300,
          "读取期限：500ms 新鲜 quorum 应在已有 1s 总预算内成功");

    transport.setPeerDelayMs("node-2", 0);
    transport.setPeerDelayMs("node-3", 0);
    transport.setDropReplies(true);
    // 前阶段消耗 600ms，quorum 只可用剩余约 400ms，不能重新开启 1s。
    node.setTestReadAfterCommitCheck([] {
        std::this_thread::sleep_for(std::chrono::milliseconds(600));
    });
    const auto tpIsolated = std::chrono::steady_clock::now();
    check(!node.readIndex(), "读取期限：永久失联不能放行");
    const auto nIsolatedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - tpIsolated).count();
    check(nIsolatedMs >= 950 && nIsolatedMs < 1400,
          "读取期限：前阶段与 quorum 共用 1s 期限，不为每阶段重新计时");

    transport.setDropReplies(false);
    node.setTestReadAfterBarrier([&node] {
        RequestVoteArgs args;
        args.m_u64Term = node.currentTerm() + 1;
        args.m_strCandidateId = "node-2";
        (void)node.handleRequestVote(args);
    });
    check(!node.readIndex(), "读取期限：等待预算不允许跨领导身份读取");
    node.stop();
}

void testRaftReadIndexDoesNotChaseLaterWrites(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-read-boundary-before-quorum";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
    ControlledTransport transport;
    std::promise<void> promiseEntered;
    auto futureEntered = promiseEntered.get_future();
    std::promise<void> promiseRelease;
    const auto futureRelease = promiseRelease.get_future().share();
    RaftNode node(config, "node-1", &transport,
                  [&promiseEntered, &futureRelease](uint64_t, const std::string &strCommand) {
                      if (strCommand.find("later-write") != std::string::npos) {
                          promiseEntered.set_value();
                          futureRelease.wait();
                      }
                      return std::string("{}");
                  }, [] { return std::string(); },
                  [](const std::string &) { return true; });
    node.start();
    for (int nWaited = 0; nWaited < 4000 && node.appliedIndex() == 0; nWaited += 10) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const uint64_t u64Before = node.commitIndex();
    check(node.isLeader() && u64Before > 0, "读取边界：已提交本任期 no-op");
    std::future<std::optional<std::pair<uint64_t, std::string>>> futureWrite;
    bool bEntered = false;
    node.setTestReadAfterBarrier([&] {
        futureWrite = std::async(std::launch::async, [&node] {
            return node.propose("{\"op\":\"later-write\"}");
        });
        bEntered = futureEntered.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
    });
    uint64_t u64ReadBoundary = 0;
    const bool bRead = node.readIndex(&u64ReadBoundary);
    const bool bLaterStillUnapplied = node.appliedIndex() == u64Before &&
                                     node.commitIndex() > u64Before;
    promiseRelease.set_value();
    const auto optWrite = futureWrite.get();
    check(bEntered && bLaterStillUnapplied, "读取边界：屏障后的写已提交但施加仍阻塞");
    check(bRead && u64ReadBoundary == u64Before,
          "读取边界：读取覆盖起点的提交状态，无需等待后来的无关写入");
    check(optWrite.has_value(), "读取边界：解除阻塞后原写入仍获真实施加确认");
    node.stop();
}

void testRaftReadIndexBoundarySurvivesCompaction(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-read-boundary-compaction";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    config.m_u64SnapshotThreshold = 1;
    config.m_u64SnapshotMinIntervalMs = 0;
    RaftNode node(config, "node-1", nullptr,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  [] { return std::string(R"({"format":2,"data":{}})"); },
                  [](const std::string &) { return true; });
    node.start();
    for (int nWaited = 0; nWaited < 4000 && node.appliedIndex() == 0; nWaited += 10) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const uint64_t u64Before = node.commitIndex();
    node.setTestReadAfterBarrier([&] {
        check(node.propose("{\"op\":\"after-read\"}").has_value(),
              "读取压缩：屏障后的写入实际提交并施加");
        check(node.maybeSnapshot() && node.snapshotIndexForTest() > u64Before,
              "读取压缩：较新快照确实覆盖旧读取边界");
    });
    uint64_t u64Boundary = 0;
    check(node.readIndex(&u64Boundary) && u64Boundary == u64Before,
          "读取压缩：有效快照压缩不撤销本次读取已确认的提交边界");
    node.stop();
}

void testRaftSnapshotCompactionDoesNotScanLogs(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path path = pathRoot / "raft-snapshot-range-compaction";
    fs::remove_all(path);
    const sp::Config config = makeEngineConfig(path);
    const std::string strSnapshot(16U << 20, 's');
    {
        RaftLog log(config, "node-1");
        log.open();
        std::vector<LogEntry> vEntries;
        for (uint64_t u64Index = 1; u64Index <= 20001; ++u64Index) {
            vEntries.push_back({1, u64Index, std::string(512, 'v')});
        }
        check(log.append(vEntries) && log.saveSnapshot(strSnapshot, 10000, 1) &&
                  log.flushForTest(), "快照压缩：预置真实 SST 与一万条待压缩日志");
        const auto eOldPerfLevel = rocksdb::GetPerfLevel();
        rocksdb::SetPerfLevel(rocksdb::PerfLevel::kEnableCount);
        rocksdb::get_perf_context()->Reset();
        const bool bSaved = log.saveSnapshot(strSnapshot, 20000, 1);
        const uint64_t u64IteratorBytes = rocksdb::get_perf_context()->iter_read_bytes;
        const uint64_t u64BlockBytes = rocksdb::get_perf_context()->block_read_byte;
        const uint64_t u64CacheHits = rocksdb::get_perf_context()->block_cache_hit_count;
        rocksdb::SetPerfLevel(eOldPerfLevel);
        std::cout << "Raft snapshot compaction: iter_read_bytes=" << u64IteratorBytes
                  << " block_read_bytes=" << u64BlockBytes << '\n';
        check(bSaved && u64IteratorBytes == 0 && (u64BlockBytes > 0 || u64CacheHits > 0),
              "快照压缩：原子范围删除不在 Raft 锁内逐条读取待压缩日志");
        check(log.snapshotIndex() == 20000 && log.lastIndex() == 20001 &&
                  log.entryAt(20001).has_value() && !log.entryAt(19999).has_value(),
              "快照压缩：保留边界后缀且压缩区不可读");
    }
    {
        RaftLog log(config, "node-1");
        log.open();
        check(log.snapshotIndex() == 20000 && log.lastIndex() == 20001 &&
                  log.entryAt(20001).has_value() && log.loadSnapshot() == strSnapshot,
              "快照压缩：范围墓碑与正文/边界在重开后保持一致");
    }
}

// 大 v2 正文可能落在一个超过默认 block cache 的 SST 数据块中。已知边界之外
// 不应再做点读；尾索引缓存随每次成功写入更新，重开从真实日志重新建立。
void testRaftLogBoundsAfterLargeSnapshot(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path path = pathRoot / "raft-large-snapshot-bounds";
    fs::remove_all(path);
    const sp::Config config = makeEngineConfig(path);
    const std::string strSnapshot(16U << 20, 'x');
    {
        RaftLog log(config, "node-1");
        log.open();
        check(log.append({{1, 1, "a"}, {1, 2, "b"}, {1, 3, "c"}}),
                    "大快照边界：初始日志落盘");
        check(log.saveSnapshot(strSnapshot, 2, 1), "大快照边界：正文落盘");
        check(log.lastIndex() == 3, "大快照边界：压缩保留后缀末条");
        check(log.flushForTest(), "大快照边界：强制写入真实 SST");
        const auto eOldPerfLevel = rocksdb::GetPerfLevel();
        rocksdb::SetPerfLevel(rocksdb::PerfLevel::kEnableCount);
        rocksdb::get_perf_context()->Reset();
        const auto optTail = log.entryAt(3);
        const uint64_t u64ReadBytes = rocksdb::get_perf_context()->block_read_byte;
        const uint64_t u64CacheHits = rocksdb::get_perf_context()->block_cache_hit_count;
        rocksdb::SetPerfLevel(eOldPerfLevel);
        check(optTail.has_value() && optTail->m_strPayload == "c" &&
                  (u64ReadBytes > 0 || u64CacheHits > 0) &&
                  u64ReadBytes < (1U << 20),
              "大快照边界：小日志点读不连带读取16MiB快照数据块");
        std::cout << "Raft SST tail lookup: block_read_bytes=" << u64ReadBytes
                  << " cache_hits=" << u64CacheHits << '\n';
        RaftLog::resetEntryReadCounterForTest();
        for (int n = 0; n < 100; ++n) {
            check(!log.entryAt(1).has_value() && !log.entryAt(2).has_value() &&
                            !log.entryAt(4).has_value() && log.entriesFrom(4, 64).empty() &&
                            log.lastIndex() == 3,
                        "大快照边界：压缩区和未追加区直接返回空");
        }
        check(RaftLog::entryReadCounterForTest() == 0,
                    "大快照边界：已知空区不触发 RocksDB 点读");
        check(log.append({{2, 3, "replacement"}}) && log.lastIndex() == 3 &&
                        log.termAt(3) == 2,
                    "大快照边界：冲突替换刷新末条");
        check(log.truncateFrom(3) && log.lastIndex() == 2,
                    "大快照边界：截断退到快照边界");
        check(log.append({{2, 3, "new"}, {2, 4, "tail"}}) && log.lastIndex() == 4,
                    "大快照边界：截断后追加推进末条");
    }
    {
        RaftLog log(config, "node-1");
        log.open();
        check(log.lastIndex() == 4 && log.entryAt(4).has_value() &&
                        log.entryAt(4)->m_strPayload == "tail" &&
                        log.loadSnapshot() == strSnapshot,
                    "大快照边界：重开从持久化日志重建且保留原正文");
        check(log.saveSnapshot(strSnapshot, 4, 2) && log.lastIndex() == 4 &&
                        !log.entryAt(4).has_value() && log.termAt(4) == 2,
                    "大快照边界：全量压缩仍保留快照任期");
    }
    {
        RaftLog log(config, "node-1");
        log.openReadOnly();
        check(log.lastIndex() == 4 && log.lastTerm() == 2,
                    "大快照边界：只读重开空日志使用快照边界");
    }
}

void testRaftConcurrentProposalsShareDurableAppend(const fs::path &pathRoot,
                                                  size_t nQueued = 12,
                                                  size_t nPadding = 0,
                                                  uint64_t u64ExpectedWrites = 3) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / ("raft-propose-batch-" + std::to_string(nQueued) +
                                         "-" + std::to_string(nPadding));
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    std::promise<void> promiseApplyEntered;
    std::promise<void> promiseApplyRelease;
    const auto futureApplyRelease = promiseApplyRelease.get_future().share();
    std::atomic<bool> bBlockApply{nQueued >= 16};
    RaftNode node(config, "node-1", nullptr,
                  [&](uint64_t, const std::string &strCommand) {
                      if (strCommand.find("\"op\":\"batch\"") != std::string::npos &&
                          bBlockApply.exchange(false)) {
                          promiseApplyEntered.set_value();
                          futureApplyRelease.wait();
                      }
                      return strCommand;
                  },
                  [] { return std::string(); }, [](const std::string &) { return true; });
    node.start();
    for (int nWaited = 0; nWaited < 4000 && node.appliedIndex() == 0; nWaited += 10) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const auto fnPersistCount = [] {
        const std::string strMetrics = "\n" + sp::Metrics::instance().render();
        const std::string strName = "\nsp_raft_log_append_persist_total ";
        const auto nAt = strMetrics.find(strName);
        return nAt == std::string::npos ? uint64_t{0} :
            std::stoull(strMetrics.substr(nAt + strName.size()));
    };
    std::promise<void> promiseEntered;
    std::promise<void> promiseRelease;
    const auto futureRelease = promiseRelease.get_future().share();
    std::atomic<bool> bFirst{true};
    node.setTestProposeBeforeDispatch([&] {
        if (bFirst.exchange(false)) {
            promiseEntered.set_value();
            futureRelease.wait();
        }
    });
    auto futureFirst = std::async(std::launch::async, [&] {
        return node.propose("{\"op\":\"batch-first\"}");
    });
    const bool bEntered = promiseEntered.get_future().wait_for(std::chrono::seconds(2)) ==
                          std::future_status::ready;
    const size_t kQueued = nQueued;
    const auto fnCommand = [nPadding](size_t n) {
        return "{\"op\":\"batch\",\"item\":" + std::to_string(n) +
               ",\"padding\":\"" + std::string(nPadding, 'x') + "\"}";
    };
    std::vector<std::future<std::optional<std::pair<uint64_t, std::string>>>> vFutures;
    for (size_t n = 0; n < kQueued; ++n) {
        vFutures.push_back(std::async(std::launch::async, [&, n] {
            return node.propose(fnCommand(n));
        }));
    }
    for (int nWaited = 0; nWaited < 2000 && node.proposeWaitingForTest() < kQueued; nWaited += 5) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const bool bAllQueued = node.proposeWaitingForTest() == kQueued;
    const uint64_t u64Before = fnPersistCount();
    promiseRelease.set_value();
    if (nQueued >= 16) {
        const bool bApplyEntered = promiseApplyEntered.get_future().wait_for(
            std::chrono::seconds(2)) == std::future_status::ready;
        const uint64_t u64Applied = node.appliedIndex();
        const uint64_t u64Committed = node.commitIndex();
        // apply 回调已进入并被 promise 挂起；在释放前采窗口。不要再用固定墙钟
        // sleep 延长挂起：apply 与 last_applied 的 fsync 会和暂停一起消耗产品 1s
        // 施加预算，慢机下同批 propose 会合法触发 apply_timeout，测到的就不再是
        // 合并/窗口不变量。
        promiseApplyRelease.set_value();
        check(bApplyEntered && u64Committed - u64Applied <= 8,
              "追加合并：施加阻塞时在途窗口不超过8条（实际 " +
                  std::to_string(u64Committed - u64Applied) + " 条）");
    }
    const auto optFirst = futureFirst.get();
    bool bExactResults = optFirst.has_value();
    size_t nMissingResults = optFirst.has_value() ? 0 : 1;
    std::set<uint64_t> setIndexes;
    if (optFirst) setIndexes.insert(optFirst->first);
    for (size_t n = 0; n < kQueued; ++n) {
        const auto optResult = vFutures[n].get();
        bExactResults = bExactResults && optResult.has_value() &&
            optResult->second == fnCommand(n);
        if (optResult) {
            setIndexes.insert(optResult->first);
        } else {
            ++nMissingResults;
        }
    }
    const uint64_t u64Writes = fnPersistCount() - u64Before;
    check(bEntered && bAllQueued, "追加合并：请求已确定性地排在首条派发之后");
    check(u64Writes == u64ExpectedWrites,
          "追加合并：按4条/1MiB边界合并同步追加（预期 " +
              std::to_string(u64ExpectedWrites) + " 次，实际 " + std::to_string(u64Writes) + " 次）");
    const std::string strIndexSpan = setIndexes.empty()
        ? std::string("empty")
        : std::to_string(*setIndexes.rbegin() - *setIndexes.begin());
    check(bExactResults && setIndexes.size() == kQueued + 1 &&
              *setIndexes.rbegin() - *setIndexes.begin() == kQueued &&
              node.appliedIndex() == *setIndexes.rbegin(),
          "追加合并：每条独立索引、原始结果和施加边界不变（queued=" +
              std::to_string(kQueued) + "，missing=" + std::to_string(nMissingResults) +
              "，results=" + std::to_string(setIndexes.size()) +
              "，span=" + strIndexSpan +
              "，applied=" + std::to_string(node.appliedIndex()) + "）");
    const uint64_t u64Last = node.appliedIndex();
    node.stop();
    RaftLog log(config, "node-1");
    log.openReadOnly();
    check(log.lastIndex() == u64Last && log.commitIndex() == u64Last &&
              log.lastApplied() == u64Last && log.entryAt(u64Last).has_value(),
          "追加合并：重开后日志、提交和施加水位均已持久化");
}

// 固定首批派发窗口，让同批的全部等待者共同经历故障。异常不等于未提交：
// durable append 后的错误允许后续恢复提交，但绝不能向旧调用返回成功。
void testRaftQueuedProposalBatchFaults(const fs::path &pathRoot, int nFault) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / ("raft-batch-fault-" + std::to_string(nFault));
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    RaftNode node(config, "node-1", nullptr,
                  [](uint64_t, const std::string &strCommand) { return strCommand; },
                  [] { return std::string(); }, [](const std::string &) { return true; });
    node.start();
    for (int nWaited = 0; nWaited < 4000 && node.appliedIndex() == 0; nWaited += 10) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(node.isLeader() && node.appliedIndex() != 0, "批量故障：单节点已提交任期 no-op");
    std::promise<void> promiseEntered;
    std::promise<void> promiseRelease;
    const auto futureRelease = promiseRelease.get_future().share();
    std::atomic<int> nDispatches{0};
    std::atomic<bool> bInjected{false};
    node.setTestProposeBeforeDispatch([&] {
        const int nDispatch = ++nDispatches;
        if (nDispatch == 1) {
            promiseEntered.set_value();
            futureRelease.wait();
        } else if (nDispatch == 2 && nFault == 2) {
            bInjected = true;
            throw std::runtime_error("injected batch dispatch exception");
        } else if (nDispatch == 2 && nFault == 3) {
            RequestVoteArgs args;
            args.m_u64Term = node.currentTerm() + 1;
            args.m_strCandidateId = "node-1";
            (void)node.handleRequestVote(args);
            bInjected = !node.isLeader();
        }
    });
    auto futureFirst = std::async(std::launch::async, [&] {
        return node.propose(R"({"op":"fault-first"})");
    });
    const bool bEntered = promiseEntered.get_future().wait_for(std::chrono::seconds(2)) ==
                          std::future_status::ready;
    constexpr size_t kQueued = 4;
    using Result = std::optional<std::pair<uint64_t, std::string>>;
    std::atomic<int> nExceptions{0};
    std::vector<std::future<Result>> vFutures;
    for (size_t n = 0; n < kQueued; ++n) {
        vFutures.push_back(std::async(std::launch::async, [&, n]() -> Result {
            try {
                return node.propose("{\"op\":\"fault-queued\",\"item\":" + std::to_string(n) + "}");
            } catch (const std::runtime_error &) {
                ++nExceptions;
                return std::nullopt;
            }
        }));
    }
    for (int nWaited = 0; nWaited < 2000 && node.proposeWaitingForTest() < kQueued; nWaited += 5) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    check(bEntered && node.proposeWaitingForTest() == kQueued,
          "批量故障：所有目标请求已排在首批之后");
    if (nFault < 2) {
        node.setTestAppendBeforePersist([&]() -> bool {
            bInjected = true;
            if (nFault == 1) throw std::runtime_error("injected append exception");
            return false;
        });
    }
    const auto tpDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    promiseRelease.set_value();
    const auto fnAwait = [&](auto &future) {
        if (future.wait_until(tpDeadline) != std::future_status::ready) {
            check(false, "批量故障：等待者超过三秒截止，队列可能永久阻塞");
            // async future 的析构也会等待，直接失败退出，避免把死锁拖到 CTest 超时。
            std::abort();
        }
    };
    fnAwait(futureFirst);
    (void)futureFirst.get();
    bool bNoFalseSuccess = true;
    for (auto &future : vFutures) {
        fnAwait(future);
        bNoFalseSuccess = !future.get().has_value() && bNoFalseSuccess;
    }
    check(bInjected && bNoFalseSuccess && node.proposeWaitingForTest() == 0,
          "批量故障：注入命中，全部等待者有界退出且无错误成功确认");
    check(nExceptions == ((nFault == 1 || nFault == 2) ? 1 : 0),
          "批量故障：仅批次执行者传播注入异常，其余等待者返回失败");
    node.setTestProposeBeforeDispatch({});
    if (nFault == 3) {
        node.forceBecomeLeaderForTest();
        for (int nWaited = 0; nWaited < 2000; nWaited += 10) {
            node.tick();
            if (node.appliedIndex() == node.commitIndex() && node.appliedIndex() != 0) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    const auto optRetry = node.propose(R"({"op":"fault-recovered"})");
    check(optRetry.has_value() && optRetry->second == R"({"op":"fault-recovered"})",
          "批量故障：后续提案仍可提交并返回自己的结果");
    const uint64_t u64Applied = node.appliedIndex();
    node.stop();
    RaftLog log(config, "node-1");
    log.openReadOnly();
    size_t nQueuedDurable = 0;
    for (const auto &entry : log.entriesFrom(1, 100)) {
        if (entry.m_strPayload.find("fault-queued") != std::string::npos) ++nQueuedDurable;
    }
    check(nQueuedDurable == (nFault < 2 ? 0 : kQueued) &&
              log.lastIndex() == u64Applied && log.commitIndex() == u64Applied &&
              log.lastApplied() == u64Applied,
          "批量故障：写前故障不留记录，写后不确定结果可恢复，持久化水位一致");
}

void testRaftElectionDecisionRechecksHeartbeat(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-election-heartbeat-race";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-2";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
    RaftNode node(config, "node-2", nullptr,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  [] { return std::string(); }, [](const std::string &) { return true; });
    node.start();
    bool bHeartbeatAccepted = false;
    node.setTestBeforeElection([&] {
        AppendEntriesArgs args;
        args.m_u64Term = 1;
        args.m_strLeaderId = "node-1";
        const auto optReply = node.handleAppendEntries(args);
        bHeartbeatAccepted = optReply.has_value() && optReply->m_bSuccess;
    });
    // 不依赖调度竞争：固定在 tick 决策释放锁之后送达有效心跳。
    std::this_thread::sleep_until(std::chrono::steady_clock::time_point(
        std::chrono::milliseconds(node.electionDeadlineForTest() + 5)));
    node.tick();
    check(bHeartbeatAccepted, "选举重检：决策后到达的有效心跳已被接受");
    check(node.currentTerm() == 1 && !node.isLeader() && node.leaderId() == "node-1",
          "选举重检：有效心跳续期后不得沿用过期决定抬高任期");
    node.stop();
}

// ---- P4 Stage B1.1：RaftLog::historicalApplyContext 只读历史施加上下文 ----
//
// 纯本地 scratch 库夹具：只在 pathRoot 下建临时 RaftLog，读写既有日志/配置/快照键，
// 不改生产库、不起网络、不接入运行时。用于证明「已提交条目在生效之前的成员配置」解析口径：
// 取保留前缀里**紧邻 i 之前、conf_index 严格等于其物理条目索引**的最近一条完整 raft_conf；
// 无保留前缀时仅采纳 index==committed==0 且未压缩的播种配置；任何缺口/畸形/预算/安装标记
// 均不可用，绝不回退到当前 live 配置。

namespace {

// 构造与 RaftNode::proposeMembership 同形的 raft_conf 条目载荷：
// {"op":"raft_conf","cv":4,"conf":{conf_index,committed_index,voters,learners}}。
std::string raftConfPayload(uint64_t u64ConfIndex, const std::vector<std::string> &vVoters,
                            const std::vector<std::string> &vLearners) {
    sp::Json jsVoters = sp::Json::array();
    for (const std::string &strNode : vVoters) {
        jsVoters.push_back(strNode);
    }
    sp::Json jsLearners = sp::Json::array();
    for (const std::string &strNode : vLearners) {
        jsLearners.push_back(strNode);
    }
    return sp::dumpJson({{"op", "raft_conf"},
                         {"cv", 4},
                         {"conf", sp::Json{{"conf_index", u64ConfIndex},
                                           {"committed_index", 0},
                                           {"voters", jsVoters},
                                           {"learners", jsLearners}}}});
}

bool sameMembers(const sp::engine::RaftConfState &conf,
                 const std::vector<std::string> &vVoters,
                 const std::vector<std::string> &vLearners) {
    return conf.m_vVoters == vVoters && conf.m_vLearners == vLearners;
}

}  // namespace

void testRaftHistoricalApplyContextPrefix(const fs::path &pathRoot) {
    using namespace sp::engine;
    sp::Config config = makeEngineConfig(pathRoot / "raft-hac-prefix");
    fs::remove_all(config.m_pathRoot);
    fs::create_directories(config.m_pathRoot);
    config.m_strNodeId = "node-1";

    // 现场（同一库、一次性写好后多次只读查询）：
    //   seed：voters {node-1}，conf index=committed=0，snapshotIndex=0
    //   index 1：普通条目
    //   index 2：raft_conf，conf_index=2，voters {node-1,node-2}
    //   index 3：普通条目
    //   index 4：raft_conf，conf_index=4，voters {node-1,node-2,node-3}，learners {node-4}
    //   index 5：普通条目（未提交尾部之前的“已提交但日志里更靠后”的前缀）
    // 提交边界停在 5，并再加一条 index 6 未提交条目，用于“提交在目标之前也不泄漏”的反例。
    const std::vector<std::string> vSeed = {"node-1"};
    const std::vector<std::string> vConf2 = {"node-1", "node-2"};
    const std::vector<std::string> vConf4 = {"node-1", "node-2", "node-3"};
    const std::vector<std::string> vLearners4 = {"node-4"};

    uint64_t u64CommitBefore = 0;
    uint64_t u64LastBefore = 0;
    uint64_t u64LastAppliedBefore = 0;
    {
        RaftLog log(config, "node-1");
        log.open();
        check(log.seedConfState(vSeed), "历史上下文：播种配置成功");
        std::vector<LogEntry> vEntries = {
            {1, 1, "cmd-1"},
            {1, 2, raftConfPayload(2, vConf2, {})},
            {1, 3, "cmd-3"},
            {1, 4, raftConfPayload(4, vConf4, vLearners4)},
            {1, 5, "cmd-5"},
        };
        check(log.append(vEntries, 5), "历史上下文：写入 1..5 并把提交边界推到 5");
        // 未提交尾部 index 6：其之后无配置条目，但目标 6 本身不应可查（超过 commit 之前的写入）。
        check(log.append({{2, 6, "uncommitted-6"}}), "历史上下文：追加未提交尾部 6");
        u64CommitBefore = log.commitIndex();
        u64LastBefore = log.lastIndex();
        u64LastAppliedBefore = log.lastApplied();
        log.close();
    }

    {
        RaftLog log(config, "node-1");
        log.open();

        // 1) 已提交的普通条目 index 3：前置配置是 index 2（conf_index==2），不是更新的 index 4。
        const auto optCtx3 = log.historicalApplyContext(3);
        check(optCtx3.has_value(), "历史上下文：已提交普通条目 3 可取上下文");
        if (optCtx3.has_value()) {
            check(optCtx3->m_u64EntryIndex == 3, "历史上下文：条目索引回显 3");
            check(optCtx3->m_u64EntryTerm == 1, "历史上下文：条目 term 取目标条目本身");
            check(optCtx3->m_predecessorConf.m_u64ConfIndex == 2,
                  "历史上下文：3 之前最近配置是 conf_index=2");
            check(optCtx3->m_predecessorConf.m_u64CommittedIndex ==
                      optCtx3->m_predecessorConf.m_u64ConfIndex,
                  "历史上下文：前置配置按已提交口径 index==committed");
            check(sameMembers(optCtx3->m_predecessorConf, vConf2, {}),
                  "历史上下文：3 的前置配置为 {node-1,node-2}");
        }

        // 2) 已提交的后置条目 index 5：前置配置是 index 4（含 learners），而非 index 2。
        const auto optCtx5 = log.historicalApplyContext(5);
        check(optCtx5.has_value(), "历史上下文：已提交普通条目 5 可取上下文");
        if (optCtx5.has_value()) {
            check(optCtx5->m_predecessorConf.m_u64ConfIndex == 4,
                  "历史上下文：5 之前最近配置是 conf_index=4");
            check(sameMembers(optCtx5->m_predecessorConf, vConf4, vLearners4),
                  "历史上下文：5 的前置配置含 learners {node-4}");
        }

        // 3) 目标恰为配置条目 index 4：看到的是**它之前**的配置 index 2（不是它自己 index 4）。
        const auto optCtx4 = log.historicalApplyContext(4);
        check(optCtx4.has_value(), "历史上下文：配置条目 4 可取上下文（其前置）");
        if (optCtx4.has_value()) {
            check(optCtx4->m_predecessorConf.m_u64ConfIndex == 2,
                  "历史上下文：条目 4 取到前驱 config（index=2），不是自身 index=4");
            check(sameMembers(optCtx4->m_predecessorConf, vConf2, {}),
                  "历史上下文：条目 4 的前驱成员集为 {node-1,node-2}");
        }

        // 4) 首条已提交条目 index 1：无更早保留配置，若播种有效（index==committed==0 且未压缩）
        //    则采纳播种配置 {node-1}。
        const auto optCtx1 = log.historicalApplyContext(1);
        check(optCtx1.has_value(), "历史上下文：首条已提交条目 1 可在有效播种下取上下文");
        if (optCtx1.has_value()) {
            check(optCtx1->m_predecessorConf.m_u64ConfIndex == 0,
                  "历史上下文：条目 1 的前置是播种配置 conf_index=0");
            check(sameMembers(optCtx1->m_predecessorConf, vSeed, {}),
                  "历史上下文：条目 1 的前置成员集为播种 {node-1}");
        }

        // 5) 反例：未提交尾部条目 6 超过持久化 commitIndex，不可用。
        check(!log.historicalApplyContext(6).has_value(),
              "历史上下文：未提交条目（> commitIndex）不可用");

        // 6) 反例：index 0 不是保留条目，不可用。
        check(!log.historicalApplyContext(0).has_value(), "历史上下文：index 0 不可用");

        // 7) 反例：未来索引（lastIndex 之后）不可用。
        check(!log.historicalApplyContext(log.lastIndex() + 5).has_value(),
              "历史上下文：未来索引不可用");

        // 8) 无副作用：查询不改变提交边界/日志尾/已应用边界。
        check(log.commitIndex() == u64CommitBefore, "历史上下文：查询后 commitIndex 不变");
        check(log.lastIndex() == u64LastBefore, "历史上下文：查询后日志尾不变");
        check(log.lastApplied() == u64LastAppliedBefore, "历史上下文：查询后 lastApplied 不变");
        log.close();
    }

    // 9) 重开同一批文件：结果与首次一致（持久化前缀被重新解析）。
    {
        RaftLog log(config, "node-1");
        log.open();
        const auto optReopen5 = log.historicalApplyContext(5);
        check(optReopen5.has_value() &&
                  optReopen5->m_predecessorConf.m_u64ConfIndex == 4 &&
                  sameMembers(optReopen5->m_predecessorConf, vConf4, vLearners4),
              "历史上下文：重开后条目 5 的前置配置仍为 index=4");

        // 10) 对照：普通 op 的载荷只是**数据里**出现 raft_conf 字面量（非声明 op=raft_conf），
        //     不得被误判为配置候选；其前置仍是 conf_index=4 的配置。
        check(log.append({{1, 7, "{\"op\":\"cmd\",\"data\":\"raft_conf\"}"}}, 7),
              "历史上下文：追加一条数据含 raft_conf 字面量的普通命令 7");
        const auto optCtx7 = log.historicalApplyContext(7);
        check(optCtx7.has_value() && optCtx7->m_predecessorConf.m_u64ConfIndex == 4,
              "历史上下文：数据内 raft_conf 字面量不参与候选，7 的前置仍是 config 4");
        log.close();
    }

    // 11) 播种被覆盖：以 saveConfState 持久化最新配置（conf_index=committed=4，精确），
    //     之后 i=1 不再能靠“index==committed==0 的播种”回退 -> 不可用；而 i=3 仍以保留的
    //     config 2 为前置（与持久化“当前配置”无关）。
    {
        RaftLog log(config, "node-1");
        log.open();
        RaftConfState confLatest;
        confLatest.m_u64ConfIndex = 4;
        confLatest.m_u64CommittedIndex = 4;
        confLatest.m_bSeeded = true;
        confLatest.m_vVoters = vConf4;
        confLatest.m_vLearners = vLearners4;
        check(log.saveConfState(confLatest), "历史上下文：持久化最新配置 index=4（committed 精确）");
        check(log.confState().m_u64ConfIndex == 4 &&
                  log.confState().m_u64CommittedIndex == 4,
              "历史上下文：持久化配置 index==committed==4");
        const auto optCtx3 = log.historicalApplyContext(3);
        check(optCtx3.has_value() && optCtx3->m_predecessorConf.m_u64ConfIndex == 2 &&
                  sameMembers(optCtx3->m_predecessorConf, vConf2, {}),
              "历史上下文：播种被覆盖后 i=3 仍以保留 config 2 为前置（非当前配置）");
        check(!log.historicalApplyContext(1).has_value(),
              "历史上下文：播种被覆盖后 i=1 无保留前缀配置可回退 -> 不可用");
        log.close();
    }
}

void testRaftHistoricalApplyContextUnavailable(const fs::path &pathRoot) {
    using namespace sp::engine;

    // ---- 用例 A：种子被覆盖且目标早于第一个保留配置 -> 不可用 ----
    {
        sp::Config config = makeEngineConfig(pathRoot / "raft-hac-seed-overwritten");
        fs::remove_all(config.m_pathRoot);
        fs::create_directories(config.m_pathRoot);
        config.m_strNodeId = "node-1";
        RaftLog log(config, "node-1");
        log.open();
        // 无 seedConfState：直接写一条 conf_index=1 的配置与提交，再查 index 2 与 index 1
        // 之前的目标。这里目标 index 1 之前没有任何保留配置可采纳播种（播种状态下 bSeeded
        // 为 false 由不写 seed 体现），因此不可用。
        check(log.append({{1, 1, raftConfPayload(1, {"node-1", "node-2"}, {})}}, 1),
              "历史上下文（种子缺失）：写入 conf_index=1 并提交");
        check(!log.historicalApplyContext(1).has_value(),
              "历史上下文（种子缺失）：目标 1 前无保留配置且无有效播种 -> 不可用");
        log.close();
    }

    // ---- 用例 B：配置条目前存在保留缺口，目标紧邻且其前置配置缺失 -> 不可用 ----
    {
        sp::Config config = makeEngineConfig(pathRoot / "raft-hac-gap");
        fs::remove_all(config.m_pathRoot);
        fs::create_directories(config.m_pathRoot);
        config.m_strNodeId = "node-1";
        RaftLog log(config, "node-1");
        log.open();
        check(log.seedConfState({"node-1"}), "历史上下文（缺口）：播种成功");
        // 写 1..4，其中 index 3 是配置；随后 truncateFrom(4) 丢弃 4，再写 5 造成索引不连续。
        check(log.append({{1, 1, "a"}, {1, 2, "b"}, {1, 3, raftConfPayload(3, {"node-1", "node-2"}, {})},
                          {1, 4, "d"}},
                         4),
              "历史上下文（缺口）：写入 1..4 并提交");
        check(log.truncateFrom(4), "历史上下文（缺口）：截掉 4 制造尾缺口");
        // 直接追加 index 5 跳过 4（append 不做连续性校验，模拟损坏/跳跃场景）。
        check(log.append({{1, 5, "e"}}, 5), "历史上下文（缺口）：写入 5 造成 4 缺失");
        // 目标 5 自 4 起向前走：4 缺失 -> 立即不可用（不能跨缺口往前找到 3）。
        check(!log.historicalApplyContext(5).has_value(),
              "历史上下文（缺口）：反向扫描遇到缺失索引即不可用");
        log.close();
    }

    // ---- 用例 C：完整 raft_conf 的 conf_index 与物理索引不符 -> 畸形，必须不可用 ----
    {
        sp::Config config = makeEngineConfig(pathRoot / "raft-hac-index-mismatch");
        fs::remove_all(config.m_pathRoot);
        fs::create_directories(config.m_pathRoot);
        config.m_strNodeId = "node-1";
        RaftLog log(config, "node-1");
        log.open();
        check(log.seedConfState({"node-1"}), "历史上下文（索引不符）：播种成功");
        // index 2 是完整 raft_conf，但自称 conf_index=9 与物理条目索引 2 不符：这是**畸形**
        // 候选，必须返回 nullopt；不得跳过后回退到播种（否则坏配置被静默忽略）。
        check(log.append({{1, 1, "a"}, {1, 2, raftConfPayload(9, {"node-1", "node-2"}, {})},
                          {1, 3, "c"}},
                         3),
              "历史上下文（索引不符）：写入 conf_index 不符的配置 2 与 3 并提交");
        check(!log.historicalApplyContext(3).has_value(),
              "历史上下文（索引不符）：物理索引不符的完整 raft_conf -> 不可用（不回退播种）");
        log.close();
    }

    // ---- 用例 C2：真正畸形的 raft_conf 候选（无法解析的 conf）-> 不可用 ----
    {
        sp::Config config = makeEngineConfig(pathRoot / "raft-hac-malformed");
        fs::remove_all(config.m_pathRoot);
        fs::create_directories(config.m_pathRoot);
        config.m_strNodeId = "node-1";
        RaftLog log(config, "node-1");
        log.open();
        check(log.seedConfState({"node-1"}), "历史上下文（畸形）：播种成功");
        // index 2 含 raft_conf 字面量但 conf 不是对象：解析失败即不可用（不回退播种）。
        const std::string strMalformed = "{\"op\":\"raft_conf\",\"cv\":4,\"conf\":\"broken\"}";
        check(log.append({{1, 1, "a"}, {1, 2, strMalformed}, {1, 3, "c"}}, 3),
              "历史上下文（畸形）：写入无法解析的 conf 候选 2 与 3 并提交");
        check(!log.historicalApplyContext(3).has_value(),
              "历史上下文（畸形）：反向扫描遇到畸形 raft_conf 即不可用");
        log.close();
    }

    // ---- 用例 C3：声明了 raft_conf 但缺少 conf 字段 -> 不可用（不得当成普通条目跳过） ----
    {
        sp::Config config = makeEngineConfig(pathRoot / "raft-hac-conf-missing");
        fs::remove_all(config.m_pathRoot);
        fs::create_directories(config.m_pathRoot);
        config.m_strNodeId = "node-1";
        RaftLog log(config, "node-1");
        log.open();
        check(log.seedConfState({"node-1"}), "历史上下文（缺 conf）：播种成功");
        // index 2 含 op=raft_conf 但没有 conf 键：是“声明为配置却不可解析”，必须不可用，
        // 不能被当作普通非配置条目跳过、继续向前回退到播种。
        const std::string strMissingConf = "{\"op\":\"raft_conf\",\"cv\":4}";
        check(log.append({{1, 1, "a"}, {1, 2, strMissingConf}, {1, 3, "c"}}, 3),
              "历史上下文（缺 conf）：写入缺 conf 的 raft_conf 声明 2 与 3 并提交");
        check(!log.historicalApplyContext(3).has_value(),
              "历史上下文（缺 conf）：声明 raft_conf 但缺 conf -> 不可用（不跳过）");
        log.close();
    }

    // ---- 用例 C4：raft_conf 的 conf_index 类型错误（字符串）-> 解析失败 -> 不可用 ----
    {
        sp::Config config = makeEngineConfig(pathRoot / "raft-hac-index-type");
        fs::remove_all(config.m_pathRoot);
        fs::create_directories(config.m_pathRoot);
        config.m_strNodeId = "node-1";
        RaftLog log(config, "node-1");
        log.open();
        check(log.seedConfState({"node-1"}), "历史上下文（索引类型）：播种成功");
        // conf 是对象但 conf_index 为字符串：严格解析 conf_state 失败（非 uint64）-> 不可用。
        const std::string strWrongType =
            "{\"op\":\"raft_conf\",\"cv\":4,\"conf\":{\"conf_index\":\"2\","
            "\"committed_index\":0,\"voters\":[\"node-1\",\"node-2\"],\"learners\":[]}}";
        check(log.append({{1, 1, "a"}, {1, 2, strWrongType}, {1, 3, "c"}}, 3),
              "历史上下文（索引类型）：写入 conf_index 类型错误的配置 2 与 3 并提交");
        check(!log.historicalApplyContext(3).has_value(),
              "历史上下文（索引类型）：conf_index 非整数 -> 不可用");
        log.close();
    }

    // ---- 用例 D：压缩到快照边界后，前缀里没有保留配置 -> 不可用；独立重建后再验证 ----
    {
        sp::Config config = makeEngineConfig(pathRoot / "raft-hac-compacted");
        fs::remove_all(config.m_pathRoot);
        fs::create_directories(config.m_pathRoot);
        config.m_strNodeId = "node-1";
        RaftLog log(config, "node-1");
        log.open();
        check(log.seedConfState({"node-1"}), "历史上下文（压缩）：播种成功");
        check(log.append({{1, 1, "a"}, {1, 2, "b"}, {1, 3, "c"}}, 3),
              "历史上下文（压缩）：写入 1..3 并提交");
        // 快照压缩到索引 3，丢弃全部保留日志前缀。
        check(log.saveSnapshot("{}", 3, 1), "历史上下文（压缩）：保存快照压缩到 3");
        check(log.snapshotIndex() == 3, "历史上下文（压缩）：快照边界为 3");
        log.close();
    }
    {
        sp::Config config = makeEngineConfig(pathRoot / "raft-hac-compacted");
        RaftLog log(config, "node-1");
        log.open();
        // 目标 3 不大于 snapshotIndex（要求严格 >），因此不可用；这是“压缩后无锚点”的边界。
        check(!log.historicalApplyContext(3).has_value(),
              "历史上下文（压缩）：目标 <= snapshotIndex 不可用");
        // 压缩后追加并提交 index 4：目标 4 > snapshotIndex(3) 且为保留条目，但其前导
        // 条目已被压缩、前缀里没有保留配置，播种因 snapshotIndex != 0 也不可采纳 -> 不可用。
        check(log.append({{1, 4, "d"}}, 4), "历史上下文（压缩）：压缩后追加并提交目标 4");
        check(!log.historicalApplyContext(4).has_value(),
              "历史上下文（压缩）：无保留前缀配置的保留目标 4 -> 不可用（不靠播种）");
        log.close();
    }

    // ---- 用例 E：存在未完成的安装标记 -> 不可用 ----
    {
        sp::Config config = makeEngineConfig(pathRoot / "raft-hac-install");
        fs::remove_all(config.m_pathRoot);
        fs::create_directories(config.m_pathRoot);
        config.m_strNodeId = "node-1";
        RaftLog log(config, "node-1");
        log.open();
        check(log.seedConfState({"node-1"}), "历史上下文（安装中）：播种成功");
        // 现场：index 3 是完整 raft_conf（conf_index=3），index 4 是普通已提交目标。
        // 这样“查询 4”依赖保留的配置索引 3；安装标记前应成功。
        check(log.append({{1, 1, "a"},
                          {1, 2, "b"},
                          {1, 3, raftConfPayload(3, {"node-1", "node-2"}, {})},
                          {1, 4, "d"}},
                         4),
              "历史上下文（安装中）：写入 1..4（3 为配置）并提交");
        const auto optBefore = log.historicalApplyContext(4);
        check(optBefore.has_value() && optBefore->m_predecessorConf.m_u64ConfIndex == 3,
              "历史上下文（安装中）：标记前查询 4 以保留配置 3 为前置成功");
        // 以索引 2、同任期 1 写未完成安装标记：快照边界到 2，后缀（3、4，同任期）应保留。
        check(log.saveSnapshotForInstall("{}", 2, 1),
              "历史上下文（安装中）：写入未完成的安装标记");
        check(log.pendingSnapshotInstall().has_value(),
              "历史上下文（安装中）：pending install 标记确实存在");
        // 保留性核对：3 与 4 仍在日志里（确保“不可用”只因安装标记，而非条目缺失）。
        check(log.entryAt(3).has_value() && log.entryAt(4).has_value(),
              "历史上下文（安装中）：安装标记保留条目 3 与 4");
        check(!log.historicalApplyContext(4).has_value(),
              "历史上下文（安装中）：存在 pending install 标记 -> 查询 4 不可用");
        log.close();
    }

    // ---- 用例 F：回看预算为 4096 条**前置**读取（目标自身单独计字节） ----
    {
        sp::Config config = makeEngineConfig(pathRoot / "raft-hac-budget");
        fs::remove_all(config.m_pathRoot);
        fs::create_directories(config.m_pathRoot);
        config.m_strNodeId = "node-1";
        RaftLog log(config, "node-1");
        log.open();
        check(log.seedConfState({"node-1"}), "历史上下文（预算）：播种成功（未压缩）");
        // 一次性写入 1..4098 条小条目并全部提交；日志里没有 raft_conf，唯一可采纳的是播种。
        // 前置读取为 i-1  downto 1（**不读 index 0**；index 0 仅由“未压缩播种”兜底判断）：
        // i=4097 恰为 4096 次（命中未压缩播种 -> 成功）；i=4098 需 4097 次，超预算 -> 不可用。
        // 目标自身只单独计入字节预算，不占这 4096 次前置读取。
        std::vector<LogEntry> vMany;
        vMany.reserve(4098);
        for (uint64_t u64Index = 1; u64Index <= 4098; ++u64Index) {
            vMany.push_back({1, u64Index, "x"});
        }
        check(log.append(vMany, 4098), "历史上下文（预算）：写入 1..4098 并提交");
        const auto optAt4097 = log.historicalApplyContext(4097);
        check(optAt4097.has_value() &&
                  optAt4097->m_predecessorConf.m_u64ConfIndex == 0,
              "历史上下文（预算）：i=4097 恰 4096 次前置读取 -> 命中未压缩播种成功");
        check(!log.historicalApplyContext(4098).has_value(),
              "历史上下文（预算）：i=4098 需 4097 次前置读取 -> 超预算不可用");
        log.close();
    }
}

// ---- P4 Stage B1.2：显式本地历史锚点（opt-in、inline 正文、仅本地路径）----
//
// 口径（见 .slim/deepwork/lineage-p2-p5/progress.md 第 39 行）：
// - 仅**本地 inline 正文**快照可携带锚点：不是 wire/format3、不是远端 InstallSnapshot、不是遗留
//   快照里的成员配置，也没有生产 cv13/激活声明。
// - 锚点 = 由压缩边界**已提交且已 applied** 的条目前缀**派生**的已提交成员配置 + 精确快照正文字节
//   sha，与压缩同一批次落盘；不得用可能的 index-0 播种/遗留正文自带的 membership_conf 充当出处。
// - 正常 saveSnapshot / saveSnapshotForInstall 会清除旧锚点；在其之后跨新边界查询不可用。
// - 失败写入不得推进 lastIndex/commit/applied/snapshot。
//
// 断言全部经 RaftLog::historicalApplyContext(i) 观察：i > snapshotIndex 的保留普通条目在
// “配置已在被压缩前缀内”时，应通过锚点拿到派生配置。
namespace {

// 构造一个**可被误读**为配置来源的快照正文：其 membership_conf 故意与真实配置相反，
// 用来证明锚点只来自派生的已提交配置，而不采信正文自带的展示性成员数据。
std::string snapshotBodyWithConflict(const std::vector<std::string> &vPresentationVoters) {
    sp::Json jsVoters = sp::Json::array();
    for (const std::string &strNode : vPresentationVoters) {
        jsVoters.push_back(strNode);
    }
    return sp::dumpJson({{"format", 2},
                         {"membership_conf",
                          sp::Json{{"voters", jsVoters}, {"learners", sp::Json::array()}}},
                         {"opaque", "body-bytes-not-anchored"}});
}

}  // namespace

void testRaftHistoricalAnchorLocalOptIn(const fs::path &pathRoot) {
    using namespace sp::engine;
    sp::Config config = makeEngineConfig(pathRoot / "raft-hac-anchor");
    fs::remove_all(config.m_pathRoot);
    fs::create_directories(config.m_pathRoot);
    config.m_strNodeId = "node-1";

    const std::vector<std::string> vConf2 = {"node-1", "node-2"};
    // 正文展示块故意声明 {node-9}（与真实 conf@2 相反）。
    const std::string strBody = snapshotBodyWithConflict({"node-9"});

    // 现场：seed {node-1}；index 2 全程 raft_conf（conf_index=2）；1..3 已提交且 applied；
    // 再用 opt-in 本地锚点压缩到 N=3，目标 4（普通、已提交）应在压缩后仍见到 conf@2。
    {
        RaftLog log(config, "node-1");
        log.open();
        check(log.seedConfState({"node-1"}), "本地锚点：播种成功");
        check(log.append({{1, 1, "a"}, {1, 2, raftConfPayload(2, vConf2, {})}, {1, 3, "c"}}, 3),
              "本地锚点：写入 1..3（2 为配置）并提交到 3");
        check(log.setLastApplied(3), "本地锚点：lastApplied 推进到 3");
        // opt-in 保存：边界 3、任期 1（与条目一致）、正文含冲突展示块。
        check(log.saveSnapshotWithHistoricalAnchor(strBody, 3, 1),
              "本地锚点：显式本地锚点保存在 N=3 成功");
        check(log.snapshotIndex() == 3, "本地锚点：快照边界推进到 3");
        log.close();
    }
    // 压缩 + 重开：配置 2 已不在保留日志里，必须靠锚点复活。
    {
        RaftLog log(config, "node-1");
        log.open();
        check(log.append({{1, 4, "d"}}, 4), "本地锚点：压缩后追加并提交普通目标 4");
        const auto optCtx4 = log.historicalApplyContext(4);
        check(optCtx4.has_value(), "本地锚点：压缩后目标 4 可取上下文");
        if (optCtx4.has_value()) {
            check(optCtx4->m_predecessorConf.m_u64ConfIndex == 2,
                  "本地锚点：目标 4 通过锚点拿到派生 config index=2");
            check(sameMembers(optCtx4->m_predecessorConf, vConf2, {}),
                  "本地锚点：派生成员集为真实 {node-1,node-2}（不采信正文 {node-9}）");
            check(optCtx4->m_predecessorConf.m_u64CommittedIndex == 2,
                  "本地锚点：派生配置按已提交口径 index==committed");
        }
        log.close();
    }
}

// ---- P4 B3.2：描述符路径**不**携带历史锚点（inline 锚点被同批删除/不可证）----
//
// 证明目标（按强弱分列）：描述符发布/安装完成后，(a) N+1 条目与提交边界仍在，
// (b) 描述符可读回且与发布一致，(c) 完成后无安装标记，(d) `historicalApplyContext(N+1)`
// **不可用**（不采信最新 live 配置，也不采信描述符自带的 conf 元数据）。
//
// 现场（与 B1.2 同构）：seed {node-1}；index 2 为 raft_conf（conf_index=2）；
// 1..3 已提交且 applied；用 opt-in 内联锚点压缩到 N=3（此时 4 的上下文由锚点可证），
// 再追加 4 并提交；然后用**真实导出的 format3 描述符**在**同一边界 N=3/term 1** 上重发布。
// 这样后缀 4 必须保留（不能靠"边界推进"解释结果），而锚点键不能继续提供证据。
void testRaftHistoricalAnchorDroppedByDescriptorPath(const fs::path &pathRoot) {
    using namespace sp::engine;
    auto fnRun = [&](const std::string &strName, bool bMarkInstall) {
        sp::Config config = makeEngineConfig(pathRoot / strName);
        fs::remove_all(config.m_pathRoot);
        fs::create_directories(config.m_pathRoot);
        config.m_strNodeId = "node-1";
        const std::vector<std::string> vConf2 = {"node-1", "node-2"};
        const auto fnCheckAnchorKey = [&](bool bExpected) {
            rocksdb::DB *pDb = nullptr;
            const auto opened = rocksdb::DB::OpenForReadOnly(
                rocksdb::Options{}, (config.m_pathRoot / "raft").string(), &pDb);
            std::unique_ptr<rocksdb::DB> upDb(pDb);
            check(opened.ok() && upDb != nullptr, "描述符路径：独立只读打开已关闭的 Raft 库");
            if (!opened.ok() || upDb == nullptr) return;
            std::string strValue;
            const auto status = upDb->Get(rocksdb::ReadOptions{}, "snapshot_history_anchor_v1", &strValue);
            check(bExpected ? status.ok() && !strValue.empty() : status.IsNotFound(),
                  bExpected ? "描述符路径：原始锚点键存在" : "描述符路径：原始锚点键已删除");
        };

        // (0) 真实 format3 描述符：从一次性 MetaState 导出，边界同为 N=3、term=1。
        SnapshotFileDescriptor desc;
        {
            const fs::path pathSrc = pathRoot / (strName + "-src");
            fs::remove_all(pathSrc);
            MetaState src(makeEngineConfig(pathSrc), "src");
            src.open();
            seedSnapshotSourceContentsForTest(src);
            src.setCommitIndex(3);
            src.setTerm(1);
            check(src.exportSnapshotFile(3, 1, &desc), "描述符路径：真实 format3 描述符导出成功");
            src.close();
        }
        check(desc.m_u64Index == 3 && desc.m_u64Term == 1,
              "描述符路径：描述符边界与夹具 N=3/term1 相同");
        // 附带形状正确的已提交配置（与真实 conf@2 相同的 conf_index/角色集）。
        // 它只是描述符元数据；下面用"上下文不可用"证明它**不**构成历史权威。
        {
            RaftConfState confMeta;
            confMeta.m_u64ConfIndex = 2;
            confMeta.m_u64CommittedIndex = 2;
            confMeta.m_vVoters = vConf2;
            confMeta.m_bSeeded = true;
            desc.m_strConfJson = encodeConfStateJson(confMeta);
        }

        // (1) 先建立"锚点可证 4"的基线，确认测试确实能观察到锚点生效。
        {
            RaftLog log(config, "node-1");
            log.open();
            check(log.seedConfState({"node-1"}), "描述符路径：播种成功");
            check(log.append({{1, 1, "a"}, {1, 2, raftConfPayload(2, vConf2, {})}, {1, 3, "c"}}, 3),
                  "描述符路径：写入 1..3（2 为配置）并提交到 3");
            check(log.setLastApplied(3), "描述符路径：lastApplied 推进到 3");
            check(log.saveSnapshotWithHistoricalAnchor(snapshotBodyWithConflict({"node-9"}), 3, 1),
                  "描述符路径：内联锚点保存 N=3 成功");
            check(log.append({{1, 4, "d"}}, 4), "描述符路径：压缩后追加并提交普通目标 4");
            const auto optBefore = log.historicalApplyContext(4);
            check(optBefore.has_value() && optBefore->m_predecessorConf.m_u64ConfIndex == 2,
                  "描述符路径：基线——内联锚点下 4 的上下文可用（conf@2）");
            log.close();
        }
        fnCheckAnchorKey(true);

        // (2) 用描述符在同一 N=3/term1 上重新发布（可选安装标记），再重开观察。
        {
            RaftLog log(config, "node-1");
            log.open();
            check(log.saveSnapshotFile(desc, bMarkInstall), "描述符路径：描述符发布/安装成功");
            if (bMarkInstall) {
                check(log.pendingSnapshotInstall().has_value(), "描述符安装：安装标记存在");
                check(log.completeSnapshotInstall(3), "描述符安装：安装收尾成功");
            }
            log.close();
        }
        fnCheckAnchorKey(false);

        // (3) 重开：后缀、提交边界、描述符、标记、上下文逐项断言。
        {
            RaftLog log(config, "node-1");
            log.open();
            // (a) 后缀与提交边界保留：边界未推进，不能靠"压缩"解释上下文缺失。
            check(log.snapshotIndex() == 3, "描述符路径：边界仍为 3（未推进）");
            const auto optEntry4 = log.entryAt(4);
            check(optEntry4.has_value() && optEntry4->m_u64Term == 1 && optEntry4->m_strPayload == "d",
                  "描述符路径：N+1 条目仍保留且内容不变");
            check(log.commitIndex() >= 4, "描述符路径：提交边界仍覆盖 N+1");
            // (b) 描述符可读回且一致。
            const auto optDesc = log.loadSnapshotFile();
            check(optDesc.has_value() && optDesc->m_desc.m_strSha256 == desc.m_strSha256 &&
                      optDesc->m_desc.m_u64Index == 3 && optDesc->m_desc.m_u64Term == 1,
                  "描述符路径：描述符可读回且与发布一致");
            // (c) 完成后无安装标记。
            check(!log.pendingSnapshotInstall().has_value(),
                  "描述符路径：完成后无待处理安装标记");
            // (d) 历史上下文不可用：不采信 live 配置，也不采信描述符 conf 元数据。
            check(!log.historicalApplyContext(4).has_value(),
                  "描述符路径：N+1 的历史上下文不可用（锚点未随描述符保留）");
            log.close();
        }
    };
    fnRun("raft-hac-desc-replace", false);
    fnRun("raft-hac-desc-install", true);
}

// ---- P4 B3.4a：RaftLog::historicalApplyEvidence 单次观测（原始条目 + 既有上下文）----
//
// 证明目标：
// 1. 与 `historicalApplyContext` 结果**逐项相同**（含 context 语义）；
// 2. `m_entry` 是精确的原始 term/index/payload 字节（含原始 NUL 与不可解析内容——目标载荷
//    不按业务 JSON 解析），且与 `entryAt` 读到的字节一致；
// 3. 返回值是**自有**副本：调用后 reopen/继续改动不影响已返回的数据；
// 4. 不可用时 `nullopt`：未提交尾部、已压缩目标、安装标记在途、缺口。
// 5. 读取不改变水位/提交/日志（前后 lastIndex/commitIndex 相同）。
void testRaftHistoricalApplyEvidence(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::vector<std::string> vConf2 = {"node-1", "node-2"};
    const std::vector<std::string> vConf4 = {"node-1", "node-2", "node-3"};

    // 1) 正控：已提交普通条目 3 的证据 = conf@2 + 原始字节（含 NUL/非法 JSON）。
    {
        sp::Config config = makeEngineConfig(pathRoot / "raft-hae-basic");
        fs::remove_all(config.m_pathRoot);
        fs::create_directories(config.m_pathRoot);
        config.m_strNodeId = "node-1";
        // 目标载荷不是业务 JSON：含原始 NUL 与二进制字节，证明不做 JSON 假设。
        constexpr char kOpaque[] = "opaque\0" "bytes\xff\xfe-not-json";
        const std::string strOpaque(kOpaque, sizeof(kOpaque) - 1);
        uint64_t u64LastBefore = 0;
        uint64_t u64CommitBefore = 0;
        {
            RaftLog log(config, "node-1");
            log.open();
            check(log.seedConfState({"node-1"}), "证据：播种成功");
            check(log.append({{1, 1, "a"}, {1, 2, raftConfPayload(2, vConf2, {})}, {1, 3, strOpaque}},
                             3),
                  "证据：写入 1..3（2 为配置）并提交到 3");
            u64LastBefore = log.lastIndex();
            u64CommitBefore = log.commitIndex();
            log.close();
        }
        {
            RaftLog log(config, "node-1");
            log.open();
            const auto optEvidence = log.historicalApplyEvidence(3);
            check(optEvidence.has_value(), "证据：已提交条目 3 可取证据");
            if (optEvidence.has_value()) {
                check(optEvidence->m_entry.m_u64Index == 3,
                      "证据：原始条目索引回显 3");
                check(optEvidence->m_entry.m_u64Term == 1, "证据：原始条目 term 取该条目本身");
                check(optEvidence->m_entry.m_strPayload == strOpaque,
                      "证据：原始载荷逐字节相同（含原始 NUL，不经 JSON 解析）");
                check(optEvidence->m_context.m_u64EntryIndex == 3 &&
                          optEvidence->m_context.m_u64EntryTerm == 1,
                      "证据：上下文条目索引/任期与原始条目一致");
                check(optEvidence->m_context.m_predecessorConf.m_u64ConfIndex == 2,
                      "证据：前置配置为 conf@2（不是更晚的 conf@4）");
                check(sameMembers(optEvidence->m_context.m_predecessorConf, vConf2, {}),
                      "证据：前置成员集为 {node-1,node-2}");
                check(optEvidence->m_context.m_predecessorConf.m_u64CommittedIndex == 2,
                      "证据：前置配置按已提交口径 index==committed");
            }
            // 旧接口等价性：同一目标上逐项一致。
            const auto optContextOnly = log.historicalApplyContext(3);
            check(optContextOnly.has_value() && optEvidence.has_value() &&
                      optContextOnly->m_u64EntryIndex == optEvidence->m_context.m_u64EntryIndex &&
                      optContextOnly->m_u64EntryTerm == optEvidence->m_context.m_u64EntryTerm &&
                      optContextOnly->m_predecessorConf.m_u64ConfIndex ==
                          optEvidence->m_context.m_predecessorConf.m_u64ConfIndex &&
                      sameMembers(optContextOnly->m_predecessorConf,
                                  optEvidence->m_context.m_predecessorConf.m_vVoters,
                                  optEvidence->m_context.m_predecessorConf.m_vLearners),
                  "证据：与 historicalApplyContext 结果一致（旧路径语义不变）");
            // entryAt 的字节与证据一致（同一目标）。
            const auto optEntryAt = log.entryAt(3);
            check(optEntryAt.has_value() && optEvidence.has_value() &&
                      optEntryAt->m_strPayload == optEvidence->m_entry.m_strPayload,
                  "证据：与 entryAt 读到的目标载荷逐字节一致");
            // 读取无副作用：日志尾与提交边界不变。
            check(log.lastIndex() == u64LastBefore && log.commitIndex() == u64CommitBefore,
                  "证据：读取不改变日志尾/提交边界");
            // 自有副本：reopen 后继续写也不影响已返回数据。
            if (optEvidence.has_value()) {
                log.close();
                RaftLog log2(config, "node-1");
                log2.open();
                check(log2.append({{1, 4, "later"}}, 4), "证据：重开后追加 4");
                log2.close();
                check(optEvidence->m_entry.m_strPayload == strOpaque &&
                          optEvidence->m_context.m_predecessorConf.m_u64ConfIndex == 2,
                      "证据：返回值是自有副本（重开/后续写入不影响）");
            } else {
                log.close();
            }
        }
    }

    // 2) 反例：未提交尾部 / 已压缩目标 / 安装标记在途 / 缺口 均不可用。
    {
        sp::Config config = makeEngineConfig(pathRoot / "raft-hae-negative");
        fs::remove_all(config.m_pathRoot);
        fs::create_directories(config.m_pathRoot);
        config.m_strNodeId = "node-1";
        {
            RaftLog log(config, "node-1");
            log.open();
            check(log.seedConfState({"node-1"}), "证据反例：播种成功");
            check(log.append({{1, 1, "a"}, {1, 2, raftConfPayload(2, vConf2, {})},
                              {1, 3, "c"}},
                             2),
                  "证据反例：写入 1..3，仅提交到 2");
            check(log.append({{2, 4, "uncommitted-4"}}), "证据反例：追加未提交 4");
            check(!log.historicalApplyEvidence(4).has_value(),
                  "证据反例：超过持久化提交水位的条目不可用");
            check(!log.historicalApplyEvidence(3).has_value(),
                  "证据反例：目标 3 未提交（提交边界 2）不可用");
            log.close();
        }
        // 索引 0 不表示目标条目。
        {
            RaftLog log(config, "node-1");
            log.open();
            check(!log.historicalApplyEvidence(0).has_value(), "证据反例：index 0 不可用");
            log.close();
        }
    }
    // 3) 压缩后目标不可用（目标本身已在快照边界之下）。
    {
        sp::Config config = makeEngineConfig(pathRoot / "raft-hae-compacted");
        fs::remove_all(config.m_pathRoot);
        fs::create_directories(config.m_pathRoot);
        config.m_strNodeId = "node-1";
        {
            RaftLog log(config, "node-1");
            log.open();
            check(log.seedConfState({"node-1"}), "证据压缩：播种成功");
            check(log.append({{1, 1, "a"}, {1, 2, raftConfPayload(2, vConf2, {})}, {1, 3, "c"}},
                             3),
                  "证据压缩：写入 1..3 并提交");
            check(log.setLastApplied(3), "证据压缩：lastApplied 到 3");
            check(log.saveSnapshot("compact-body", 3, 1), "证据压缩：快照压缩到 3");
            check(!log.historicalApplyEvidence(3).has_value(),
                  "证据压缩：目标等于快照边界（已压缩）不可用");
            log.close();
        }
    }
    // 4) 安装标记在途：证据不可用；收尾后恢复可用。
    {
        sp::Config config = makeEngineConfig(pathRoot / "raft-hae-install");
        fs::remove_all(config.m_pathRoot);
        fs::create_directories(config.m_pathRoot);
        config.m_strNodeId = "node-1";
        {
            RaftLog log(config, "node-1");
            log.open();
            check(log.seedConfState({"node-1"}), "证据安装：播种成功");
            check(log.append({{1, 1, "a"}, {1, 2, raftConfPayload(2, vConf2, {})}, {1, 3, "c"}},
                             3),
                  "证据安装：写入 1..3 并提交");
            check(log.saveSnapshotForInstall("install-body", 3, 1), "证据安装：写入安装标记");
            check(log.pendingSnapshotInstall().has_value(), "证据安装：标记存在");
            check(!log.historicalApplyEvidence(3).has_value(),
                  "证据安装：标记在途时证据不可用");
            check(log.completeSnapshotInstall(3), "证据安装：收尾成功");
            check(!log.pendingSnapshotInstall().has_value(), "证据安装：标记已清除");
            log.close();
        }
    }
    // 5) 多个配置在目标之前/之后：证据取**目标之前**最近的一条（conf@4 在目标 5 之后不参与）。
    {
        sp::Config config = makeEngineConfig(pathRoot / "raft-hae-order");
        fs::remove_all(config.m_pathRoot);
        fs::create_directories(config.m_pathRoot);
        config.m_strNodeId = "node-1";
        {
            RaftLog log(config, "node-1");
            log.open();
            check(log.seedConfState({"node-1"}), "证据次序：播种成功");
            check(log.append({{1, 1, "a"},
                              {1, 2, raftConfPayload(2, vConf2, {})},
                              {1, 3, "c"},
                              {1, 4, raftConfPayload(4, vConf4, {})},
                              {1, 5, "e"}},
                             5),
                  "证据次序：写入 1..5（2/4 为配置）并提交");
            const auto optEvidence = log.historicalApplyEvidence(3);
            check(optEvidence.has_value() &&
                      optEvidence->m_context.m_predecessorConf.m_u64ConfIndex == 2,
                  "证据次序：目标 3 取 conf@2（conf@4 在目标之后，不参与）");
            const auto optEvidence5 = log.historicalApplyEvidence(5);
            check(optEvidence5.has_value() &&
                      optEvidence5->m_context.m_predecessorConf.m_u64ConfIndex == 4,
                  "证据次序：目标 5 取 conf@4");
            // 目标本身是配置条目时：证据仍返回其原始字节，前置配置仍是更早的一条。
            const auto optEvidence4 = log.historicalApplyEvidence(4);
            check(optEvidence4.has_value() &&
                      optEvidence4->m_context.m_predecessorConf.m_u64ConfIndex == 2,
                  "证据次序：目标 4（配置条目本身）前置仍是 conf@2");
            log.close();
        }
    }
}



void testRaftHistoricalAnchorPrecedenceAndCarry(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::vector<std::string> vConf2 = {"node-1", "node-2"};
    const std::vector<std::string> vConf3 = {"node-1", "node-2", "node-3"};

    // 1) 更新的**保留**完整 raft_conf 优先于锚点：压缩到 3 后日志里仍有 conf@5，
    //    目标 6 之前最近配置应为保留的 conf@5，而不是锚点的 conf@2。
    {
        sp::Config config = makeEngineConfig(pathRoot / "raft-hac-anchor-precedence");
        fs::remove_all(config.m_pathRoot);
        fs::create_directories(config.m_pathRoot);
        config.m_strNodeId = "node-1";
        RaftLog log(config, "node-1");
        log.open();
        check(log.seedConfState({"node-1"}), "锚点优先：播种成功");
        check(log.append({{1, 1, "a"}, {1, 2, raftConfPayload(2, vConf2, {})}, {1, 3, "c"}}, 3),
              "锚点优先：写入 1..3（2 为配置）并提交");
        check(log.setLastApplied(3), "锚点优先：lastApplied 到 3");
        check(log.saveSnapshotWithHistoricalAnchor(snapshotBodyWithConflict({"node-9"}), 3, 1),
              "锚点优先：压缩到 3 并写锚点（派生 conf@2）");
        // 压缩后追加 conf@5（保留）与普通目标 6。
        check(log.append({{1, 4, "d"}, {1, 5, raftConfPayload(5, vConf3, {})}, {1, 6, "f"}}, 6),
              "锚点优先：压缩后追加 4..6（5 为更新配置）并提交");
        const auto optCtx6 = log.historicalApplyContext(6);
        check(optCtx6.has_value() && optCtx6->m_predecessorConf.m_u64ConfIndex == 5 &&
                  sameMembers(optCtx6->m_predecessorConf, vConf3, {}),
              "锚点优先：保留的更新 conf@5 胜过锚点 conf@2");
        log.close();
    }

    // 2) 连续带锚压缩（carry-forward）：先压缩到 3（锚点 conf@2），随后在**无保留配置**的
    //    前缀上再次带锚压缩到 6（无新 raft_conf），新锚点应承继已核验的 conf@2，目标 7 仍可见。
    {
        sp::Config config = makeEngineConfig(pathRoot / "raft-hac-anchor-carry");
        fs::remove_all(config.m_pathRoot);
        fs::create_directories(config.m_pathRoot);
        config.m_strNodeId = "node-1";
        RaftLog log(config, "node-1");
        log.open();
        check(log.seedConfState({"node-1"}), "锚点承继：播种成功");
        check(log.append({{1, 1, "a"}, {1, 2, raftConfPayload(2, vConf2, {})}, {1, 3, "c"}}, 3),
              "锚点承继：写入 1..3（2 为配置）并提交");
        check(log.setLastApplied(3), "锚点承继：lastApplied 到 3");
        check(log.saveSnapshotWithHistoricalAnchor(snapshotBodyWithConflict({"node-9"}), 3, 1),
              "锚点承继：第一次带锚压缩到 3");
        // 追加 4..6（无 raft_conf），提交并 applied 到 6，再次带锚压缩到 6。
        check(log.append({{1, 4, "d"}, {1, 5, "e"}, {1, 6, "f"}}, 6),
              "锚点承继：追加 4..6（无配置）并提交到 6");
        check(log.setLastApplied(6), "锚点承继：lastApplied 到 6");
        check(log.saveSnapshotWithHistoricalAnchor(snapshotBodyWithConflict({"node-8"}), 6, 1),
              "锚点承继：第二次带锚压缩到 6（无新配置，应承继 conf@2）");
        check(log.append({{1, 7, "g"}}, 7), "锚点承继：压缩后追加并提交目标 7");
        const auto optCtx7 = log.historicalApplyContext(7);
        check(optCtx7.has_value() && optCtx7->m_predecessorConf.m_u64ConfIndex == 2 &&
                  sameMembers(optCtx7->m_predecessorConf, vConf2, {}),
              "锚点承继：目标 7 通过承继的锚点仍见 conf@2");
        log.close();
    }

    // 3) 边界**含 N**（inclusive）：在压缩边界 N=3 处放 conf@3，且更早保留 conf@2 各不相同。
    //    目标 4 的派生配置必须是 conf@3（含 N），而不是 conf@2（N-1）——只有“含 N”才能通过。
    {
        sp::Config config = makeEngineConfig(pathRoot / "raft-hac-anchor-inclusive");
        fs::remove_all(config.m_pathRoot);
        fs::create_directories(config.m_pathRoot);
        config.m_strNodeId = "node-1";
        const std::vector<std::string> vConf3AtBoundary = {"node-1", "node-3"};
        RaftLog log(config, "node-1");
        log.open();
        check(log.seedConfState({"node-1"}), "锚点含 N：播种成功");
        check(log.append({{1, 1, "a"},
                          {1, 2, raftConfPayload(2, vConf2, {})},
                          {1, 3, raftConfPayload(3, vConf3AtBoundary, {})}},
                         3),
              "锚点含 N：写入 conf@2 与边界 conf@3 并提交到 3");
        check(log.setLastApplied(3), "锚点含 N：lastApplied 到 3");
        check(log.saveSnapshotWithHistoricalAnchor(snapshotBodyWithConflict({"node-9"}), 3, 1),
              "锚点含 N：压缩到 N=3 并写锚点");
        check(log.append({{1, 4, "d"}}, 4), "锚点含 N：压缩后追加并提交目标 4");
        const auto optCtx4 = log.historicalApplyContext(4);
        check(optCtx4.has_value() && optCtx4->m_predecessorConf.m_u64ConfIndex == 3 &&
                  sameMembers(optCtx4->m_predecessorConf, vConf3AtBoundary, {}),
              "锚点含 N：目标 4 取到边界 conf@3（含 N），不是 N-1 的 conf@2");
        log.close();
    }

    // 4) 远端安装清除锚点：本地锚点在 N=3，且保留的已提交目标 4 在保存前已存在。
    //    安装前查询 4 成功；用**同一正文/N/任期**走 saveSnapshotForInstall（保留后缀）再
    //    completeSnapshotInstall(N)，此后标记消失、目标 4 仍在且已提交，但锚点被清除，
    //    查询 4 必须不可用（判别点：安装清除锚点，而非边界/后缀替换或正文不匹配）。
    {
        sp::Config config = makeEngineConfig(pathRoot / "raft-hac-anchor-install-clear");
        fs::remove_all(config.m_pathRoot);
        fs::create_directories(config.m_pathRoot);
        config.m_strNodeId = "node-1";
        const std::string strBody = snapshotBodyWithConflict({"node-9"});
        RaftLog log(config, "node-1");
        log.open();
        check(log.seedConfState({"node-1"}), "锚点安装清除：播种成功");
        check(log.append({{1, 1, "a"}, {1, 2, raftConfPayload(2, vConf2, {})}, {1, 3, "c"}}, 3),
              "锚点安装清除：写入 1..3（2 为配置）并提交");
        check(log.setLastApplied(3), "锚点安装清除：lastApplied 到 3");
        check(log.saveSnapshotWithHistoricalAnchor(strBody, 3, 1), "锚点安装清除：写本地锚点 N=3");
        check(log.append({{1, 4, "d"}}, 4), "锚点安装清除：追加并提交保留目标 4");
        const auto optBefore = log.historicalApplyContext(4);
        check(optBefore.has_value() && optBefore->m_predecessorConf.m_u64ConfIndex == 2,
              "锚点安装清除：安装前查询 4 经锚点成功（conf@2）");
        // 同正文/边界/任期走安装路径：保留后缀（条目 4），随后完成安装。
        check(log.saveSnapshotForInstall(strBody, 3, 1), "锚点安装清除：写安装标记（同正文/N/任期）");
        check(log.completeSnapshotInstall(3), "锚点安装清除：完成安装到 N=3");
        check(!log.pendingSnapshotInstall().has_value(), "锚点安装清除：安装标记已消失");
        const auto optEntry4 = log.entryAt(4);
        check(optEntry4.has_value() && optEntry4->m_u64Term == 1 && log.commitIndex() >= 4,
              "锚点安装清除：目标 4 仍在且已提交");
        check(!log.historicalApplyContext(4).has_value(),
              "锚点安装清除：完成安装后锚点被清除 -> 查询 4 不可用");
        log.close();
    }
}

void testRaftHistoricalAnchorNegative(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::vector<std::string> vConf2 = {"node-1", "node-2"};

    // 辅助：建一个 seed + conf@2 + 1..3 已提交 applied 的现场，返回窗口内是否成功由具体负例决定。
    auto setup = [&pathRoot](const std::string &strName) {
        sp::Config config = makeEngineConfig(pathRoot / strName);
        fs::remove_all(config.m_pathRoot);
        fs::create_directories(config.m_pathRoot);
        config.m_strNodeId = "node-1";
        return config;
    };

    // A) 无保留配置、仅有 index-0 播种：显式带锚保存应被拒绝（播种不是出处）。
    {
        sp::Config config = setup("raft-hac-anchor-seed-only");
        RaftLog log(config, "node-1");
        log.open();
        check(log.seedConfState({"node-1"}), "锚点负例 A：播种成功");
        check(log.append({{1, 1, "a"}, {1, 2, "b"}, {1, 3, "c"}}, 3),
              "锚点负例 A：写入 1..3（无 raft_conf）并提交");
        check(log.setLastApplied(3), "锚点负例 A：lastApplied 到 3");
        check(!log.saveSnapshotWithHistoricalAnchor(snapshotBodyWithConflict({"node-9"}), 3, 1),
              "锚点负例 A：无保留配置、仅播种 -> 显式带锚保存被拒");
        log.close();
    }

    // B) 任期不符（边界条目 term 为 1，传入 term 2）-> 拒绝。
    {
        sp::Config config = setup("raft-hac-anchor-bad-term");
        RaftLog log(config, "node-1");
        log.open();
        check(log.seedConfState({"node-1"}), "锚点负例 B：播种成功");
        check(log.append({{1, 1, "a"}, {1, 2, raftConfPayload(2, vConf2, {})}, {1, 3, "c"}}, 3),
              "锚点负例 B：写入 1..3（2 为配置）并提交");
        check(log.setLastApplied(3), "锚点负例 B：lastApplied 到 3");
        check(!log.saveSnapshotWithHistoricalAnchor(snapshotBodyWithConflict({"node-9"}), 3, 2),
              "锚点负例 B：边界任期与条目不符 -> 被拒");
        log.close();
    }

    // C) 未 applied（lastApplied < 边界）-> 拒绝；且失败不推进 lastIndex/commit/applied/snapshot。
    {
        sp::Config config = setup("raft-hac-anchor-not-applied");
        RaftLog log(config, "node-1");
        log.open();
        check(log.seedConfState({"node-1"}), "锚点负例 C：播种成功");
        check(log.append({{1, 1, "a"}, {1, 2, raftConfPayload(2, vConf2, {})}, {1, 3, "c"}}, 3),
              "锚点负例 C：写入 1..3 并提交到 3");
        // 刻意不 setLastApplied(3)：lastApplied 仍 < 3。
        const uint64_t u64LastBefore = log.lastIndex();
        const uint64_t u64CommitBefore = log.commitIndex();
        const uint64_t u64AppliedBefore = log.lastApplied();
        const uint64_t u64SnapBefore = log.snapshotIndex();
        check(!log.saveSnapshotWithHistoricalAnchor(snapshotBodyWithConflict({"node-9"}), 3, 1),
              "锚点负例 C：边界未 applied -> 显式带锚保存被拒");
        check(log.lastIndex() == u64LastBefore && log.commitIndex() == u64CommitBefore &&
                  log.lastApplied() == u64AppliedBefore && log.snapshotIndex() == u64SnapBefore,
              "锚点负例 C：失败保存不改变 lastIndex/commit/applied/snapshot");
        log.close();
    }

    // D) 存在未完成安装标记 -> 拒绝压缩。
    {
        sp::Config config = setup("raft-hac-anchor-pending-install");
        RaftLog log(config, "node-1");
        log.open();
        check(log.seedConfState({"node-1"}), "锚点负例 D：播种成功");
        check(log.append({{1, 1, "a"}, {1, 2, raftConfPayload(2, vConf2, {})}, {1, 3, "c"}}, 3),
              "锚点负例 D：写入 1..3 并提交");
        check(log.setLastApplied(3), "锚点负例 D：lastApplied 到 3");
        check(log.saveSnapshotForInstall("{}", 1, 1), "锚点负例 D：制造未完成安装标记");
        check(!log.saveSnapshotWithHistoricalAnchor(snapshotBodyWithConflict({"node-9"}), 3, 1),
              "锚点负例 D：存在 pending install -> 显式带锚保存被拒");
        log.close();
    }

    // E) 常规 saveSnapshot 清除旧锚点：先用相同正文/边界走普通本地路径，使旧锚点失效；
    //    再追加普通目标 4，跨新边界查询必须不可用（即使存在“看似相同”的正文）。
    {
        sp::Config config = setup("raft-hac-anchor-cleared");
        RaftLog log(config, "node-1");
        log.open();
        check(log.seedConfState({"node-1"}), "锚点清除：播种成功");
        check(log.append({{1, 1, "a"}, {1, 2, raftConfPayload(2, vConf2, {})}, {1, 3, "c"}}, 3),
              "锚点清除：写入 1..3 并提交");
        check(log.setLastApplied(3), "锚点清除：lastApplied 到 3");
        const std::string strBody = snapshotBodyWithConflict({"node-9"});
        check(log.saveSnapshotWithHistoricalAnchor(strBody, 3, 1), "锚点清除：先写入本地锚点");
        // 用**相同正文与边界**走普通 saveSnapshot：应清除锚点（判别点在于键清除，而非正文不匹配）。
        check(log.saveSnapshot(strBody, 3, 1), "锚点清除：相同正文/边界走普通本地保存");
        check(log.append({{1, 4, "d"}}, 4), "锚点清除：追加并提交普通目标 4");
        check(!log.historicalApplyContext(4).has_value(),
              "锚点清除：普通 saveSnapshot 清除旧锚点 -> 目标 4 不可用");
        log.close();
    }

    // F) 正文上限：边界/任期/提交/applied 全部正确、且有有效保留配置，但正文超过 8 MiB 恰好 1 字节
    //    -> 显式带锚保存失败，且 lastIndex/snapshot 边界/commit/applied 均不改变。
    {
        sp::Config config = setup("raft-hac-anchor-oversize");
        RaftLog log(config, "node-1");
        log.open();
        check(log.seedConfState({"node-1"}), "锚点负例 F：播种成功");
        check(log.append({{1, 1, "a"}, {1, 2, raftConfPayload(2, vConf2, {})}, {1, 3, "c"}}, 3),
              "锚点负例 F：写入 1..3（2 为配置）并提交到 3");
        check(log.setLastApplied(3), "锚点负例 F：lastApplied 到 3");
        // 不透明正文即可：在合法前缀上只差“超过 8 MiB 恰 1 字节”这一项。
        const std::string strOversize(8 * 1024 * 1024 + 1, 'x');
        const uint64_t u64LastBefore = log.lastIndex();
        const uint64_t u64SnapBefore = log.snapshotIndex();
        const uint64_t u64CommitBefore = log.commitIndex();
        const uint64_t u64AppliedBefore = log.lastApplied();
        check(!log.saveSnapshotWithHistoricalAnchor(strOversize, 3, 1),
              "锚点负例 F：正文 > 8 MiB（超 1 字节）-> 显式带锚保存被拒");
        check(log.lastIndex() == u64LastBefore && log.snapshotIndex() == u64SnapBefore &&
                  log.commitIndex() == u64CommitBefore &&
                  log.lastApplied() == u64AppliedBefore,
              "锚点负例 F：失败后 lastIndex/snapshot/commit/applied 不变");
        log.close();
    }
}

int runEngineRaftCoreUnitTests(const fs::path &pathRoot) {
    testRaftSlowApplyStageDiagnostics(pathRoot);
    for (int nFault = 0; nFault < 4; ++nFault) testRaftQueuedProposalBatchFaults(pathRoot, nFault);
    testRaftConcurrentProposalsShareDurableAppend(pathRoot);
    // 70 条用例仍由 apply promise 挂起并在释放前采窗口；不额外 sleep，避免把
    // 墙钟暂停与产品 1s 施加预算混在一起。第二次同规模重跑保留原 400ms 用例的
    // 覆盖次数，验证结果不依赖固定暂停时长。
    testRaftConcurrentProposalsShareDurableAppend(pathRoot, 70, 0, 18);
    testRaftConcurrentProposalsShareDurableAppend(pathRoot, 70, 0, 18);
    testRaftConcurrentProposalsShareDurableAppend(pathRoot, 3, 600 * 1024, 3);
    testRaftElectionDecisionRechecksHeartbeat(pathRoot);
    testRaftSnapshotCompactionDoesNotScanLogs(pathRoot);
    testRaftLogBoundsAfterLargeSnapshot(pathRoot);
    testRaftReadIndexBoundarySurvivesCompaction(pathRoot);
    testRaftReadIndexUsesSharedDeadline(pathRoot);
    testRaftAppendCommitBatchDurability(pathRoot);
    testRaftFollowerCombinesAppendAndCommitSync(pathRoot);
    testRaftAppliedPersistenceDoesNotBlockHeartbeat(pathRoot);
    testRaftAppliedPersistenceSerializesLifecycle(pathRoot);
    testRaftReadIndexDoesNotChaseLaterWrites(pathRoot);
    testRaftCommitScanSkipsUnreplicatedTail(pathRoot);
    testRaftAppendDispatchPrecedesNextAppend(pathRoot);
    testRaftApplyPublicationPrecedesNewAppend(pathRoot);
    testRaftLowerTermReplyCannotConfirmReplication(pathRoot);
    testRaftPeerApplyFeedbackAdmission(pathRoot);
    testRaftReplicationAckDoesNotWaitForApply(pathRoot);
    testRaftReplicationQueueRejectsOlderDispatch(pathRoot);
    testRaftReplicationRetriesTransientRpcWithoutTicker(pathRoot);
    testRaftProposeWaitsForSlowReplicationPeer(pathRoot);
    testRaftReplicationCatchupDoesNotRequireTicker(pathRoot);
    testRaftLeaderAppendsNoopOnElection(pathRoot);
    testRaftAppendIdentityRejectsStale(pathRoot);
    testRaftLeaderUnlocksOldTermEntries(pathRoot);
    testRaftStaleCandidateCannotPostponeElection(pathRoot);
    testRaftReadIndexWaitsForApplyBoundary(pathRoot);
    testRaftReadIndexRequiresCurrentTermCommit(pathRoot);
#ifdef SP_HAVE_NODE_RPC
    testRpcHeaderIdentityUsesCommittedMembership(pathRoot);
#endif  // #ifdef
    testRaftReadIndexFailsIfLeadershipChangesMidRead(pathRoot);
    testRaftReadIndexRejectsStalePreReadAck(pathRoot);
    testRaftReadIndexRejectsStaleClusterAck(pathRoot);
    testRaftProposeFailsIfLeadershipChangesMidReplication(pathRoot);
    testRaftProposeAppendDispositionAndReconcile(pathRoot);
    testRaftProposeReconcileRejectsReplacedEntry(pathRoot);
    testRaftProposeThrowAfterDurableKeepsAppended(pathRoot);
    testRaftAdminQueueKeys(pathRoot);
    testRaftAdminQueueNextSeq(pathRoot);
    // 服务端 P1 回归。
    testRpcIdentityChecks();
    // 「Raft 协议增强」：check-quorum、冲突快速回退、提交边界、
    // 字节预算、setTermAndVote。
    // P0-1 步骤 2：并行复制 / 多数派早返回 / 迟到应答。
    testRaftParallelReplicationEarlyQuorum(pathRoot);
    testRaftParallelReplicationSingleNode(pathRoot);
    testRaftParallelReplicationRequiresMajority(pathRoot);
    testRaftParallelReplicationStaleReplyIgnored(pathRoot);
    testRaftCheckQuorumLeaderStepsDown(pathRoot);
    testRaftQuorumNotReducedBySnapshotInFlight(pathRoot);
    testRaftCheckQuorumSlowSnapshotKeepsQuorum(pathRoot);
    testRaftCheckQuorumSingleNodeNeverStepsDown(pathRoot);
    testRaftConflictBackoffConvergesInOneRound(pathRoot);
    testRaftAppendEntriesCommitBoundary(pathRoot);
    testRaftIdenticalReplayDoesNotPersistAgain(pathRoot);
    testRaftAppendEntriesByteBudget(pathRoot);
    testRaftSetTermAndVotePersistsTogether(pathRoot);
    testRaftRpcConflictFieldsRoundTrip(pathRoot);
    // P4 Stage B1.1：只读历史施加上下文（保留前缀解析 / 不可用负例）。
    testRaftHistoricalApplyContextPrefix(pathRoot);
    testRaftHistoricalApplyContextUnavailable(pathRoot);
    // P4 Stage B1.2：显式本地历史锚点（opt-in、inline 正文、仅本地路径）。
    testRaftHistoricalAnchorLocalOptIn(pathRoot);
    testRaftHistoricalAnchorDroppedByDescriptorPath(pathRoot);
    testRaftHistoricalApplyEvidence(pathRoot);
    testRaftHistoricalAnchorPrecedenceAndCarry(pathRoot);
    testRaftHistoricalAnchorNegative(pathRoot);
#ifdef SP_HAVE_NODE_RPC
    testRpcControlConnectionIsolatedFromBulk();
#endif
    testRepairServiceRpcRoundTrip(pathRoot);
    testEngineMembershipChangeReporting(pathRoot);
    std::cout << (g_nEngineFailures == 0 ? "引擎全部通过" : "引擎存在失败") << ": "
              << g_nEngineChecks << " 项检查，失败 " << g_nEngineFailures << " 项\n";
    return g_nEngineFailures;
}

int main() {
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
    return runEngineRaftCoreUnitTests(pathRoot) == 0 ? 0 : 1;
}
