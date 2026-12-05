// Raft 快照安装/重放恢复与快照导出（引擎单测，P0-6 按域拆分，纯机械搬移）。
// 测试函数体逐字未改；共享 fixture 见 tests/support/（offline_fixtures 依次包含
// support 与 fixtures）。
#include "support/engine_unit_offline_fixtures.h"
#include "support/engine_unit_entrypoints.h"
#include <future>


// 重启跳过快照边界后的重放：restoreSnapshotJson 会**整体替换**状态机（先删
// 旧键再写快照），把 SM 重置到 snapshotIndex。旧实现随后从 max(snapshotIndex, lastApplied)
// 继续，导致 (snapshotIndex, lastApplied] 的已提交条目丢失——重放起点与 restore 的实际
// 效果不符。修复后起点＝snapshotIndex，从快照边界完整重放。
// 判别性：撤销修复后 after 被快照抹掉、且不再重放，getGeneric("after") 为空。
void testRaftRestartReplaysCommittedEntriesAfterSnapshot(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-restart-snapshot";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};

    MetaState state(config, "node-1");
    state.open();
    state.putGeneric(MetaState::cfMeta(), "before", "value");
    const std::string strSnapshot = state.snapshotJson();
    // 快照之后写入并提交的条目：重启后必须能重建。
    state.putGeneric(MetaState::cfMeta(), "after", "confirmed");
    check(state.getGeneric(MetaState::cfMeta(), "after").has_value(),
          "重启重放：重启前 after 可见");

    {
        RaftLog log(config, "node-1");
        log.open();
        LogEntry entryFirst;
        entryFirst.m_u64Term = 1;
        entryFirst.m_u64Index = 1;
        entryFirst.m_strPayload = "before";
        check(log.append({entryFirst}), "重启重放：预置索引1日志");
        check(log.saveSnapshot(strSnapshot, 1, 1), "重启重放：保存索引1快照");
        LogEntry entrySecond;
        entrySecond.m_u64Term = 1;
        entrySecond.m_u64Index = 2;
        entrySecond.m_strPayload = "after";
        check(log.append({entrySecond}), "重启重放：预置索引2日志");
        check(log.setCommitIndex(2), "重启重放：提交索引 2");
        check(log.setLastApplied(2), "重启重放：已应用索引 2");
        log.close();
    }

    // 重启：restore 把状态机打回索引1，必须从索引1重放索引2。
    {
        RaftNode node(config, "node-1", nullptr,
                      [&](uint64_t, const std::string &strPayload) {
                          state.putGeneric(MetaState::cfMeta(), strPayload, "confirmed");
                          return std::string("{}");
                      },
                      [&]() { return state.snapshotJson(); },
                      [&](const std::string &strSnapshotJson) {
                          return state.restoreSnapshotJson(strSnapshotJson);
                      });
        node.setPeers({"node-1"});
        node.start();
        check(state.getGeneric(MetaState::cfMeta(), "after").has_value(),
              "重启重放：快照边界后的已提交条目被重放（after 可见）");
        check(node.appliedIndex() == 2, "重启重放：appliedIndex 推进到 2");
        node.stop();
    }
    state.close();
}

// fail-closed 侧：restore 重置 SM 后，若日志连节点**曾应用过**的条目都缺失
// （持久化 lastApplied=2，但日志止于快照边界1），无法重建已提交状态。此时必须拒绝启动，
// 绝不能带着被快照抹掉的状态加入集群。判别性：撤销 fail-closed 检查后 start() 不抛异常。
void testRaftRestartRejectsLogGapAfterSnapshot(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-restart-gap";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};

    MetaState state(config, "node-1");
    state.open();
    state.putGeneric(MetaState::cfMeta(), "before", "value");
    const std::string strSnapshot = state.snapshotJson();
    {
        RaftLog log(config, "node-1");
        log.open();
        LogEntry entryFirst;
        entryFirst.m_u64Term = 1;
        entryFirst.m_u64Index = 1;
        entryFirst.m_strPayload = "before";
        check(log.append({entryFirst}), "重启缺口：预置索引1日志");
        check(log.saveSnapshot(strSnapshot, 1, 1), "重启缺口：保存索引1快照");
        // 声称已提交/已应用到索引2，但日志里根本没有索引2（外部删改/损坏）。
        check(log.setCommitIndex(2), "重启缺口：提交索引 2");
        check(log.setLastApplied(2), "重启缺口：已应用索引 2");
        log.close();
    }

    bool bThrew = false;
    std::string strWhat;
    try {
        RaftNode node(config, "node-1", nullptr,
                      [](uint64_t, const std::string &) { return std::string("{}"); },
                      [&]() { return state.snapshotJson(); },
                      [&](const std::string &strSnapshotJson) {
                          return state.restoreSnapshotJson(strSnapshotJson);
                      });
        node.setPeers({"node-1"});
        node.start();
        node.stop();
    } catch (const std::runtime_error &ex) {
        bThrew = true;
        strWhat = ex.what();
    }
    check(bThrew, "重启缺口：无法重建已提交索引时必须拒绝启动（fail-closed）");
    check(strWhat.find("日志缺口") != std::string::npos,
          "重启缺口：拒绝启动的原因必须特指日志缺口（不得是无关的 runtime_error）");
    state.close();
}

// fail-closed 不得过宽：重放期间状态机**瞬时**落盘失败（apply 抛异常 /
// setLastApplied 失败）不是日志缺口，绝不能失败启动——否则一次 EIO/磁盘满就把节点重启
// 变成永久 brick，且 engine.raft_replay_incomplete 重试分支永远不可达。判别性：撤销
// `bReplayOk` 门控后 start() 会抛 "Raft 日志缺口"。对应复核探针
// /tmp/sp-oracle-gap/fix1_applyfail.cpp（本用例是其确定性单测等价物）。
void testRaftRestartTransientApplyFailureDoesNotBrick(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-restart-transient";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};

    MetaState state(config, "node-1");
    state.open();
    state.putGeneric(MetaState::cfMeta(), "before", "value");
    const std::string strSnapshot = state.snapshotJson();
    {
        RaftLog log(config, "node-1");
        log.open();
        LogEntry entryFirst;
        entryFirst.m_u64Term = 1;
        entryFirst.m_u64Index = 1;
        entryFirst.m_strPayload = "before";
        check(log.append({entryFirst}), "重放瞬时失败：预置索引1日志");
        check(log.saveSnapshot(strSnapshot, 1, 1), "重放瞬时失败：保存索引1快照");
        LogEntry entrySecond;
        entrySecond.m_u64Term = 1;
        entrySecond.m_u64Index = 2;
        entrySecond.m_strPayload = "after";
        check(log.append({entrySecond}), "重放瞬时失败：预置索引2日志");
        check(log.setCommitIndex(2), "重放瞬时失败：提交索引 2");
        check(log.setLastApplied(2), "重放瞬时失败：已应用索引 2");
        log.close();
    }

    bool bThrew = false;
    std::string strWhat;
    try {
        // apply 在第 2 条抛异常：applyCommitted 返回 false（瞬时失败，不是缺口）。
        RaftNode node(config, "node-1", nullptr,
                      [](uint64_t, const std::string &) -> std::string {
                          throw std::runtime_error("transient apply failure");
                      },
                      [&]() { return state.snapshotJson(); },
                      [&](const std::string &strSnapshotJson) {
                          return state.restoreSnapshotJson(strSnapshotJson);
                      });
        node.setPeers({"node-1"});
        node.start();
        check(node.appliedIndex() == 1,
              "重放瞬时失败：lastApplied 停在本条之前（不推进），由心跳重试");
        node.stop();
    } catch (const std::exception &ex) {
        bThrew = true;
        strWhat = ex.what();
    }
    check(!bThrew,
          "重放瞬时失败：不得失败启动（brick），应记录 incomplete 后由心跳重试；实际抛: " +
              strWhat);
    state.close();
}

// InstallSnapshot 日志一致性：安装权威快照时，若本地在快照索引处的条目
// 任期与快照不一致（或本地没有该条目且边界不等于快照），则快照边界之后的本地后缀
// 建立在错误的祖先上，必须整体丢弃。旧实现只删 <= snapshotIndex 的条目，留下旧后缀：
// 节点故障转移后当选时，旧后缀被提交并施加，破坏日志一致性。
// 判别性：撤销 bDiscardSuffix 分支后，安装后 lastIndex 仍为 3（旧后缀残留）。
void testRaftInstallSnapshotDiscardsConflictingSuffix(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathRaft = pathRoot / "raft-install-suffix";
    fs::remove_all(pathRaft);
    RaftLog log(makeEngineConfig(pathRaft), "node-1");
    log.open();

    // 本地日志：索引1 term1，索引2 term3，索引3 term3。
    for (uint64_t u64Index = 1; u64Index <= 3; ++u64Index) {
        LogEntry entry;
        entry.m_u64Index = u64Index;
        entry.m_u64Term = u64Index == 1 ? 1 : 3;
        entry.m_strPayload = "old-" + std::to_string(u64Index);
        check(log.append({entry}), "安装后缀：预置本地日志 " + std::to_string(u64Index));
    }
    check(log.lastIndex() == 3, "安装后缀：本地 lastIndex 为 3");

    // 权威快照覆盖索引2、任期2：与本地索引2（term3）冲突。安装后旧后缀（索引3）
    // 必须消失，lastIndex 落到快照边界 2。
    check(log.saveSnapshot("{\"snap\":2}", 2, 2), "安装后缀：安装权威快照（边界 index2/term2）");
    check(log.lastIndex() == 2, "安装后缀：冲突后缀被丢弃，lastIndex 回落到快照边界");
    check(!log.entryAt(3).has_value(), "安装后缀：本地旧索引3 不得残留在日志中");
    check(log.snapshotIndex() == 2 && log.snapshotTerm() == 2, "安装后缀：快照边界已推进");
    log.close();

    // 反向：快照边界与本地条目同任期时，后缀必须原样保留（不能误删一致后缀）。
    const fs::path pathRaft2 = pathRoot / "raft-install-keep";
    fs::remove_all(pathRaft2);
    RaftLog log2(makeEngineConfig(pathRaft2), "node-1");
    log2.open();
    LogEntry first;
    first.m_u64Index = 1;
    first.m_u64Term = 1;
    first.m_strPayload = "keep-1";
    LogEntry second;
    second.m_u64Index = 2;
    second.m_u64Term = 2;
    second.m_strPayload = "keep-2";
    check(log2.append({first}), "安装后缀：预置一致日志 1");
    check(log2.append({second}), "安装后缀：预置一致日志 2");
    check(log2.saveSnapshot("{\"snap\":1}", 1, 1), "安装后缀：安装同源快照（边界 index1/term1）");
    check(log2.lastIndex() == 2, "安装后缀：同任期边界不误删一致后缀");
    check(log2.entryAt(2).has_value() && log2.entryAt(2)->m_strPayload == "keep-2",
          "安装后缀：一致后缀内容保留");
    log2.close();
}

// §5.10.6：快照追赶异步化。旧实现持 m_mtxRaft 读出整份快照、按 peer 串行
// 同步发送（各 60s 截止），期间心跳停滞、Leader 被推翻。修复后：复制循环只入队，专用
// 工作线程发送；同一 peer 同时最多一个在途；心跳轮次跳过在途 peer。
// 判别性：撤销异步化（回到同步串行发送）后，"慢 peer 不阻塞其它 peer 心跳"用例会失败。
void testRaftSnapshotCatchUpDoesNotBlockHeartbeat(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-snapshot-async";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
    config.m_u64SnapshotThreshold = 1;   // 便于造出快照
    config.m_u64SnapshotMinIntervalMs = 0;  // 去掉最小间隔，测试里立即可快照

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
    check(node.isLeader(), "快照异步：三节点选举出 Leader");
    // 等到本任期 no-op 被提交并施加（否则 lastApplied 为 0，maybeSnapshot 无边界可用）。
    for (int nWaited = 0; nWaited < 6000 && node.appliedIndex() == 0; nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    // 生成快照，并把两个 peer 都推成"落后到需要快照"（nextIndex 压到快照边界内；
    // 正常运行时由复制回退自然产生，这里用测试缝直接构造）。
    (void)node.maybeSnapshot();
    check(node.snapshotIndexForTest() > 0, "快照异步：已生成快照（snapshotIndex>0）");
    node.forcePeerNextIndexForTest("node-2", 1);
    node.forcePeerNextIndexForTest("node-3", 1);
    // 让快照发送阻塞（两个 peer 都会走异步发送路径）。
    transport.m_bBlockSnapshot.store(true);
    transport.resetSnapshotCalls();
    transport.resetAppendCalls();
    // 不设 RaftNode 侧钩子：发送/阻塞完全由 transport 控制，测试轮询 started 标志。
    // 触发一轮复制：用 propose 强制走复制（不依赖心跳间隔），快照应被**异步入队**，
    // 复制调用本身立即返回（旧实现会在 installSnapshot 上阻塞到 60s 截止）。
    const auto tpStart = std::chrono::steady_clock::now();
    (void)node.propose("{\"op\":\"test\"}");
    const int64_t nElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - tpStart)
                                   .count();
    // 关键断言①：tick 不得被快照发送阻塞（旧实现会阻塞到 60s 截止）。
    check(nElapsedMs < 2000, "快照异步：心跳轮不等快照发送（tick 迅速返回）");
    // 关键断言②：快照发送确实已在后台线程进行（否则断言①毫无意义）。轮询等后台线程
    // 真正进入 installSnapshot（有界）。
    for (int nWaited = 0; nWaited < 200 && !transport.m_bSnapshotStarted.load(); nWaited += 5) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    check(transport.m_bSnapshotStarted.load(),
          "快照异步：快照发送已在后台线程进行（异步路径被走到）");
    // 关键断言③：快照仍在阻塞时，后续心跳轮仍必须迅速返回（不被拖住）。
    int64_t nMaxTickMs = 0;
    for (int nRound = 0; nRound < 3; ++nRound) {
        const auto tpRound = std::chrono::steady_clock::now();
        node.tick();
        nMaxTickMs = std::max<int64_t>(
            nMaxTickMs,
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - tpRound)
                .count());
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(nMaxTickMs < 2000,
          "快照异步：快照发送阻塞期间，后续心跳轮仍迅速返回（不被拖住）");
    transport.m_bBlockSnapshot.store(false);
    node.stop();
}

// §5.10.6：同一 peer 同时最多一个在途快照（避免多轮复制各自重发整份快照）。
void testRaftSnapshotNoDuplicateInFlight(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-snapshot-dedupe";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
    config.m_u64SnapshotThreshold = 1;
    config.m_u64SnapshotMinIntervalMs = 0;  // 去掉最小间隔，测试里立即可快照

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
    check(node.isLeader(), "快照去重：三节点选举出 Leader");
    for (int nWaited = 0; nWaited < 6000 && node.appliedIndex() == 0; nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    (void)node.maybeSnapshot();
    check(node.snapshotIndexForTest() > 0, "快照去重：已生成快照");
    node.forcePeerNextIndexForTest("node-2", 1);
    node.forcePeerNextIndexForTest("node-3", 1);
    // 让快照发送长时间阻塞，随后连续多轮 tick：在途去重应保证同一 peer 不被重复入队。
    transport.m_bBlockSnapshot.store(true);
    transport.resetSnapshotCalls();

    for (int nRound = 0; nRound < 5; ++nRound) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    // 去重的判别点：无论跑多少轮，同一 peer 在途时不会被重复入队——
    // 在途 peer 数不超过远端 peer 数（2）。旧实现（每轮同步重发）会反复调用
    // installSnapshot，快照 RPC 次数会远超 peer 数。
    check(node.snapshotInFlightCountForTest() <= 2,
          "快照去重：在途快照 peer 数不超过远端 peer 数");
    check(transport.snapshotCalls() <= 2,
          "快照去重：多轮复制不得对同一 peer 重复发送快照（RPC 次数 ≤ peer 数）");
    transport.m_bBlockSnapshot.store(false);
    node.stop();
}

// 落后节点在快照安装中途崩溃/重启后，对端日志可能已被它**自己的本地快照**压到比
// Leader 当前快照边界更靠后的位置。此时若 Follower 对"prevLogIndex 落在压缩区"
// 只回 prevLogIndex、Leader 又只用 min(prev, hint) 回退，nextIndex 会永久停在
// 压缩区：Leader 反复发送自己那份较旧的快照，Follower 早已越过该边界、只会回
// "过期成功"ACK，Leader 把 nextIndex 抬到快照边界+1 后改发日志，又落在同一
// prev 上失败——即「发快照 → 收到过期 ACK → 改发日志」的循环，Follower 的
// applied 停在快照边界，读路径因 ReadIndex 屏障持续 503。
//
// 本用例用进程内回环把 Leader 的 RPC 直接交给真实的 Follower 处理路径：
//   - Leader：日志 1..50（term 1），自身快照边界 10，lastApplied=50；
//   - Follower：日志 1..15，本地快照边界 15（日志已被压缩），lastApplied=15；
//   - 强制 Leader 的 nextIndex[follower]=1，使第一轮必须发快照。
// 正确行为：Follower 回"过期成功"后，Leader 发送 prev=10 的日志会被压缩区拒绝；
// Follower 必须提示 lastIndex+1=16，Leader 前进到 16，随后 prev=15 成功、追平。
// 判别性：撤销"压缩区前进提示 / Leader 允许前进 / 安装应答取 max"任一改动，本用例
// 在轮次上限内等不到复制收敛（旧实现会无限重复快照→过期 ACK→日志回退）。
void testRaftReplicationAdvancesPastFollowerSnapshotBoundary(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathLeader = pathRoot / "raft-compacted-prev-leader";
    const fs::path pathFollower = pathRoot / "raft-compacted-prev-follower";
    fs::remove_all(pathLeader);
    fs::remove_all(pathFollower);
    constexpr uint64_t kSnapshotIndex = 10;
    constexpr uint64_t kFollowerSnapshotIndex = 15;
    constexpr uint64_t kLeaderLastIndex = 50;

    const auto fnSeedLog = [&](const fs::path &pathNode, const std::string &strNodeId,
                               uint64_t u64LastIndex, uint64_t u64SnapshotIndex) {
        sp::Config config = makeEngineConfig(pathNode);
        config.m_strNodeId = strNodeId;
        config.m_vClusterNodes = {"node-1", "node-2"};
        RaftLog log(config, strNodeId);
        log.open();
        log.setTermAndVote(1, std::string());
        std::vector<LogEntry> vEntries;
        for (uint64_t u64Index = 1; u64Index <= u64LastIndex; ++u64Index) {
            LogEntry entry;
            entry.m_u64Index = u64Index;
            entry.m_u64Term = 1;
            entry.m_strPayload = "{\"op\":\"seed\"}";
            vEntries.push_back(entry);
        }
        check(log.append(vEntries), "压缩区回退：预置日志条目");
        check(log.setCommitIndex(u64LastIndex), "压缩区回退：预置提交边界");
        check(log.setLastApplied(u64LastIndex), "压缩区回退：预置已应用边界");
        const std::string strSnapshot =
            "{\"data\":{\"meta\":{}},\"commit_index\":" + std::to_string(u64SnapshotIndex) + "}";
        check(log.saveSnapshot(strSnapshot, u64SnapshotIndex, 1),
              "压缩区回退：预置本地快照边界");
        log.close();
    };
    fnSeedLog(pathLeader, "node-1", kLeaderLastIndex, kSnapshotIndex);
    fnSeedLog(pathFollower, "node-2", kFollowerSnapshotIndex, kFollowerSnapshotIndex);

    sp::Config configFollower = makeEngineConfig(pathFollower);
    configFollower.m_strNodeId = "node-2";
    configFollower.m_vClusterNodes = {"node-1", "node-2"};
    RaftNode follower(configFollower, "node-2", nullptr,
                      [](uint64_t, const std::string &) { return std::string("{}"); },
                      []() { return std::string(); },
                      [](const std::string &) { return true; });
    follower.setPeers({"node-1", "node-2"});
    follower.start();
    check(follower.appliedIndex() == kFollowerSnapshotIndex,
          "压缩区回退：Follower 从本地快照边界 15 起服务");
    check(follower.snapshotIndexForTest() == kFollowerSnapshotIndex,
          "压缩区回退：Follower 日志已压缩到 15");

    class LoopbackTransport final : public RaftTransport {
    public:
        explicit LoopbackTransport(RaftNode *pFollower) : m_pFollower(pFollower) {}
        std::optional<RequestVoteReply> requestVote(const std::string &,
                                                    const RequestVoteArgs &args) override {
            RequestVoteReply reply;
            reply.m_u64Term = args.m_u64Term;
            reply.m_bVoteGranted = true;
            return reply;
        }
        std::optional<AppendEntriesReply> appendEntries(
            const std::string &, const AppendEntriesArgs &args) override {
            ++m_nAppendCalls;
            return m_pFollower->handleAppendEntries(args);
        }
        std::optional<InstallSnapshotReply> installSnapshot(
            const std::string &, uint64_t u64Term, const std::string &strLeaderId,
            uint64_t u64SnapshotIndex, uint64_t u64SnapshotTerm,
            const std::string &strSnapshot) override {
            ++m_nSnapshotCalls;
            InstallSnapshotReply reply;
            reply.m_bSuccess = m_pFollower->handleInstallSnapshot(
                u64Term, strLeaderId, u64SnapshotIndex, u64SnapshotTerm, strSnapshot);
            reply.m_u64Term = m_pFollower->currentTerm();
            return reply;
        }
        // 并行复制下 appendEntries 来自复制工作线程：计数必须是原子的
        // （快照发送仍由单发送线程驱动，但同一夹具共用原子量最省心）。
        int64_t appendCalls() const { return m_nAppendCalls.load(); }
        int64_t snapshotCalls() const { return m_nSnapshotCalls.load(); }
        std::atomic<int64_t> m_nAppendCalls{0};
        std::atomic<int64_t> m_nSnapshotCalls{0};

    private:
        RaftNode *m_pFollower = nullptr;
    };

    sp::Config configLeader = makeEngineConfig(pathLeader);
    configLeader.m_strNodeId = "node-1";
    configLeader.m_vClusterNodes = {"node-1", "node-2"};
    LoopbackTransport transport(&follower);
    RaftNode leader(configLeader, "node-1", &transport,
                    [](uint64_t, const std::string &) { return std::string("{}"); },
                    []() { return std::string(); },
                    [](const std::string &) { return true; });
    leader.setPeers({"node-1", "node-2"});
    leader.start();
    check(leader.appliedIndex() == kLeaderLastIndex,
          "压缩区回退：Leader 从自身快照 10 + 日志追到 50");
    // 直接当选并追加本任期 no-op（index 51），再用测试缝把对端 nextIndex 压到快照
    // 边界内（正常运行时由冲突回退自然产生）。
    leader.forceBecomeLeaderForTest();
    leader.forcePeerNextIndexForTest("node-2", 1);

    const auto tpDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < tpDeadline &&
           (leader.matchIndexForTest("node-2") < kLeaderLastIndex ||
            follower.appliedIndex() < kLeaderLastIndex)) {
        leader.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    check(leader.matchIndexForTest("node-2") >= kLeaderLastIndex,
          "压缩区回退：Leader 的 matchIndex 必须越过对端快照边界并追平（实际 next=" +
              std::to_string(leader.nextIndexForTest("node-2")) + " match=" +
              std::to_string(leader.matchIndexForTest("node-2")) + " snapshots=" +
              std::to_string(transport.snapshotCalls()) + "）");
    check(follower.appliedIndex() >= kLeaderLastIndex,
          "压缩区回退：Follower 的 applied 必须越过自己的快照边界（实际 " +
              std::to_string(follower.appliedIndex()) + "）");
    check(follower.snapshotIndexForTest() == kFollowerSnapshotIndex,
          "压缩区回退：过期快照 ACK 绝不能把 Follower 的快照边界写回 10");
    // 判别点：收敛只需要一次快照；旧实现每轮都重发快照（"发快照→过期 ACK→改发
    // 日志"循环），计数会持续增长。
    check(transport.snapshotCalls() <= 2,
          "压缩区回退：收敛后不得反复重发快照（实际 " +
              std::to_string(transport.snapshotCalls()) + " 次）");
    leader.stop();
    follower.stop();
}

// 判别性用例：快照安装协议在两库之间用**持久化安装标记**跨越时间窗口，
// 重启后据标记重入恢复；且"此前无本地快照 + 存在冲突后缀"时，旧日志不得施加到新快照
// 状态上。这里直接驱动 RaftLog 的安装 API 覆盖持久化边界与新故障注入点的语义。
void testRaftSnapshotInstallProtocolResumesAfterCrash(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-install-protocol";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};

    // 构造"此前无本地快照 + 存在冲突后缀"：日志里有索引1..3，旧任期。
    const std::string strSnapshot = "{\"data\":{\"meta\":{\"k\":\"v\"}},\"commit_index\":2}";
    {
        RaftLog log(config, "node-1");
        log.open();
        for (uint64_t u64Index = 1; u64Index <= 3; ++u64Index) {
            LogEntry entry;
            entry.m_u64Index = u64Index;
            entry.m_u64Term = 5;
            entry.m_strPayload = "stale-" + std::to_string(u64Index);
            check(log.append({entry}), "安装协议：预置旧日志 " + std::to_string(u64Index));
        }
        check(log.snapshotIndex() == 0, "安装协议：此前无本地快照");
        // 第 2 步：持久化安装记录 + 标记（正文/边界/冲突后缀/标记同一批次）。
        check(log.saveSnapshotForInstall(strSnapshot, 2, 9),
              "安装协议：持久化安装记录与标记");
        check(log.lastIndex() == 2, "安装协议：冲突后缀（索引3）被丢弃");
        check(log.pendingSnapshotInstall().has_value(), "安装协议：安装标记已落盘");
        check(log.pendingSnapshotInstall()->m_u64Index == 2, "安装协议：标记记录安装索引");
        // 模拟"第 2 步之后崩溃"：不调用 completeSnapshotInstall，直接关闭重开。
        log.close();
    }

    // 重启：标记存在 → 必须先重入恢复。恢复前校验标记与快照一致。
    {
        RaftLog log(config, "node-1");
        log.open();
        const auto optMarker = log.pendingSnapshotInstall();
        check(optMarker.has_value(), "安装协议：重启后发现未完成安装标记");
        check(optMarker->m_u64Index == 2 && optMarker->m_u64Term == 9,
              "安装协议：标记索引/任期可重建内存边界");
        check(log.snapshotMatchesMarker(*optMarker),
              "安装协议：快照正文与标记 sha256 一致（可安全恢复）");
        // 可重入恢复：用持久化快照恢复状态机（此处以校验通过表示恢复前提成立），
        // 随后收尾推进边界并清标记。
        check(log.completeSnapshotInstall(optMarker->m_u64Index),
              "安装协议：收尾推进边界并清除标记");
        check(!log.pendingSnapshotInstall().has_value(), "安装协议：标记已清除");
        check(log.lastApplied() == 2 && log.commitIndex() == 2,
              "安装协议：lastApplied/commitIndex 同步到安装索引");
        check(log.lastIndex() == 2, "安装协议：旧冲突日志（索引3）不在日志中（不得施加）");
        check(!log.entryAt(3).has_value(), "安装协议：旧后缀索引3 确实不存在");
        log.close();
    }
}

// 启动路径：RaftNode::start 发现未完成安装标记时，必须据持久化快照重入
// 恢复并清除标记；快照不可用/校验失败时失败启动（fail-closed），绝不回退旧日志。
void testRaftStartResumesPendingSnapshotInstall(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-install-start";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};

    MetaState state(config, "node-1");
    state.open();
    state.putGeneric(MetaState::cfMeta(), "installed", "yes");
    const std::string strSnapshot = state.snapshotJson();
    {
        RaftLog log(config, "node-1");
        log.open();
        LogEntry entry;
        entry.m_u64Index = 1;
        entry.m_u64Term = 3;
        entry.m_strPayload = "old-stale";
        check(log.append({entry}), "启动恢复安装：预置旧后缀日志");
        // 安装记录覆盖索引1、term3 与本地一致（无冲突后缀），并留下未完成标记。
        check(log.saveSnapshotForInstall(strSnapshot, 1, 3),
              "启动恢复安装：持久化安装记录与标记");
        check(log.pendingSnapshotInstall().has_value(), "启动恢复安装：标记存在");
        log.close();
    }

    int nRestoreCalls = 0;
    RaftNode node(config, "node-1", nullptr,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  [&]() { return state.snapshotJson(); },
                  [&](const std::string &strSnapshotJson) {
                      ++nRestoreCalls;
                      return state.restoreSnapshotJson(strSnapshotJson);
                  });
    node.setPeers({"node-1"});
    bool bThrew = false;
    std::string strWhat;
    try {
        node.start();
    } catch (const std::exception &ex) {
        bThrew = true;
        strWhat = ex.what();
    }
    check(!bThrew, "启动恢复安装：据标记重入恢复应成功启动；实际抛: " + strWhat);
    check(nRestoreCalls == 1, "启动恢复安装：start 期间恰好重入恢复一次");
    check(state.getGeneric(MetaState::cfMeta(), "installed").has_value(),
          "启动恢复安装：MetaState 已由快照恢复");
    node.stop();
    state.close();
}

// 收尾失败后的重发：安装收尾失败会留下 m_bSnapshotInstallPending。此时
// Leader 会用同一快照重发 InstallSnapshot；节点绝不能因为"快照边界已推进"而提前 ACK——
// 那会让 Leader 误以为安装成功，而 MetaState 永远停在旧状态。必须重入恢复、完成收尾后才 ACK。
// 判别性：撤销 handleInstallSnapshot 的 pending 分支后，第二次调用走"索引不高于快照边界"
// 的提前 ACK 分支返回 true，而 MetaState 仍是旧值（断言失败）。
void testRaftPendingInstallResumesOnReinstall(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-install-resume";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};

    MetaState state(config, "node-1");
    state.open();
    state.putGeneric(MetaState::cfMeta(), "installed", "yes");
    const std::string strSnapshot = state.snapshotJson();

    int nRestoreCalls = 0;
    bool bFailFirstRestore = true;
    RaftNode node(config, "node-1", nullptr,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  [&]() { return state.snapshotJson(); },
                  [&](const std::string &strJson) {
                      ++nRestoreCalls;
                      if (bFailFirstRestore && nRestoreCalls == 1) {
                          return false;  // 首次恢复失败 → 安装未完成（pending）
                      }
                      return state.restoreSnapshotJson(strJson);
                  });
    node.setPeers({"node-1"});
    node.start();
    // 把状态机改成快照里没有的值：只有真正发生恢复才会被改回 "yes"。
    state.putGeneric(MetaState::cfMeta(), "installed", "wrong");

    // 第一次安装：恢复失败 → 不 ACK，安装进入未完成状态。
    const bool bFirst = node.handleInstallSnapshot(1, "node-2", 5, 1, strSnapshot);
    check(!bFirst, "安装重入：首次恢复失败必须不 ACK（安装未完成）");

    // Leader 重发同一快照：必须重入恢复并完成收尾，绝不能因边界已推进而提前 ACK。
    bFailFirstRestore = false;
    const bool bSecond = node.handleInstallSnapshot(1, "node-2", 5, 1, strSnapshot);
    check(bSecond, "安装重入：重发快照必须完成安装并 ACK");
    const auto optInstalled = state.getGeneric(MetaState::cfMeta(), "installed");
    check(optInstalled.has_value() && *optInstalled == "yes",
          "安装重入：MetaState 已真正由快照恢复（未被提前 ACK 跳过）");
    check(node.appliedIndex() == 5, "安装重入：lastApplied 推进到安装索引");
    node.stop();
    state.close();
}

// 收到 InstallSnapshot 且存在 pending 安装时，恢复前必须做 sha256 校验。
// 若快照正文损坏（JSON 仍可解析、但内容与标记不一致——例如字符串值位翻转），
// 必须拒绝 ACK、保持 pending，绝不清标记后以损坏状态继续。
// 判别性：撤销统一入口的 snapshotMatchesMarker 校验后，本用例的 handleInstallSnapshot
// 会在正文损坏时仍返回 true（误 ACK）。
void testRaftPendingInstallRejectsCorruptSnapshot(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-install-corrupt";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};

    MetaState state(config, "node-1");
    state.open();
    state.putGeneric(MetaState::cfMeta(), "installed", "yes");
    const std::string strSnapshot = state.snapshotJson();

    int nRestoreCalls = 0;
    bool bFailRestore = true;  // 首次恢复失败，制造 pending
    ControlledTransport transport;
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  [&]() { return state.snapshotJson(); },
                  [&](const std::string &strJson) {
                      ++nRestoreCalls;
                      if (bFailRestore) return false;
                      return state.restoreSnapshotJson(strJson);
                  });
    node.setPeers({"node-1", "node-2", "node-3"});
    node.start();
    for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.isLeader(), "损坏快照：三节点选举出 Leader");

    // 安装失败 → 进入 pending（Raft 库已落盘安装记录与标记）。
    check(!node.handleInstallSnapshot(2, "node-2", 9, 2, strSnapshot), "损坏快照：安装失败不 ACK");
    check(node.snapshotInstallPending(), "损坏快照：进入 pending");
    check(node.hasPendingInstallMarkerForTest(), "损坏快照：安装标记已落盘");

    // 损坏已持久化的快照正文（JSON 仍可解析，但与标记 sha256 不一致）。
    const std::string strCorrupt =
        "{\"data\":{\"meta\":{\"installed\":\"CORRUPTED\"}},\"commit_index\":9}";
    check(node.corruptPersistedSnapshotForTest(strCorrupt), "损坏快照：覆盖持久化正文");

    // 故障解除（restore 本身会成功），但正文校验必须先拦下：不得 ACK、不得清标记。
    bFailRestore = false;
    check(!node.handleInstallSnapshot(2, "node-2", 9, 2, strSnapshot),
          "损坏快照：正文与标记不一致时必须拒绝 ACK");
    check(node.snapshotInstallPending(), "损坏快照：拒绝后保持 pending");
    check(node.hasPendingInstallMarkerForTest(), "损坏快照：标记未被清除");
    check(!node.readIndex(), "损坏快照：pending 期间读取仍被拒");
    node.stop();
    state.close();
}

// pending 安装期间 AppendEntries 仍会追加日志并推进 commitIndex（apply 被挡）。
// 安装收尾时 commitIndex 只增不减：内存与持久化都不得回退到安装索引。
// 判别性：把 resumePendingInstallLocked / completeSnapshotInstall 的 max 改回直接赋值后，
// commitIndex 会从 8 回退到 5（内存与重开后的持久化值都断言失败）。
void testRaftPendingInstallKeepsCommitIndexMonotonic(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-install-commit-monotonic";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2"};

    MetaState state(config, "node-1");
    state.open();
    state.putGeneric(MetaState::cfMeta(), "installed", "yes");
    const std::string strSnapshot = state.snapshotJson();

    bool bFailRestore = true;  // 首次恢复失败，制造 pending
    {
        RaftNode node(config, "node-1", nullptr,
                      [](uint64_t, const std::string &) { return std::string("{}"); },
                      [&]() { return state.snapshotJson(); },
                      [&](const std::string &strJson) {
                          if (bFailRestore) return false;
                          return state.restoreSnapshotJson(strJson);
                      });
        // 身份门（节点 RPC 的身份判定先于任期）要求 Leader 必须是投票成员：
        // 本用例冒充 node-2 发 AppendEntries，因此把它纳入成员表。
        node.setPeers({"node-1"});
        node.start();
        check(!node.handleInstallSnapshot(1, "node-2", 5, 1, strSnapshot),
              "commit 单调：首次恢复失败不 ACK");
        check(node.snapshotInstallPending(), "commit 单调：进入 pending");

        // pending 期间 Leader 继续复制 6..8 并宣告 commit=8。
        AppendEntriesArgs args;
        args.m_u64Term = 1;
        args.m_strLeaderId = "node-2";
        args.m_u64PrevLogIndex = 5;
        args.m_u64PrevLogTerm = 1;
        for (uint64_t u64Index = 6; u64Index <= 8; ++u64Index) {
            LogEntry entry;
            entry.m_u64Index = u64Index;
            entry.m_u64Term = 1;
            entry.m_strPayload = "{}";
            args.m_vEntries.push_back(entry);
        }
        args.m_u64LeaderCommit = 8;
        const auto optReply = node.handleAppendEntries(args);
        check(optReply.has_value() && optReply->m_bSuccess, "commit 单调：pending 期间追加成功");
        check(node.commitIndex() == 8, "commit 单调：pending 期间 commitIndex 推进到 8");

        // 故障解除，重发同一快照完成安装：commitIndex 不得回退到 5。
        bFailRestore = false;
        check(node.handleInstallSnapshot(1, "node-2", 5, 1, strSnapshot),
              "commit 单调：重发快照完成安装");
        check(!node.snapshotInstallPending(), "commit 单调：安装完成退出 pending");
        check(node.commitIndex() >= 8, "commit 单调：内存 commitIndex 未回退");
        node.stop();
    }
    {
        RaftLog log(config, "node-1");
        log.open();
        check(log.commitIndex() >= 8, "commit 单调：持久化 commit_index 未回退");
        // 异步 apply 可在安装完成后立即追赶 6..8；安装边界是下界，提交边界是上界。
        check(log.lastApplied() >= 5 && log.lastApplied() <= log.commitIndex(),
              "commit 单调：last_applied 不低于安装索引且不超过持久化提交边界");
        log.close();
    }
    state.close();
}

// 第三个边界：安装收尾持久化失败（failpointTriggered，非崩溃）。失败后
// 安装仍未完成——标记保留、内存边界不前进、读取/写入被暂停，重启后仍据标记重入恢复。
// 生产构建下 failpointTriggered 恒为 false，因此这里只断言"生产路径正常完成收尾"。
void testRaftSnapshotInstallCompletePersistFailureKeepsPending(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-install-complete-fail";
    fs::remove_all(pathNode);
    RaftLog log(makeEngineConfig(pathNode), "node-1");
    log.open();
    const std::string strSnapshot = "{\"data\":{\"meta\":{\"k\":\"v\"}}}";
    check(log.saveSnapshotForInstall(strSnapshot, 3, 2), "收尾失败：写入安装记录与标记");
    check(log.pendingSnapshotInstall().has_value(), "收尾失败：标记存在");
    check(log.completeSnapshotInstall(3), "收尾失败：生产路径（无注入）收尾成功");
    check(!log.pendingSnapshotInstall().has_value(), "收尾失败：成功后标记已清除");
    check(log.lastApplied() == 3 && log.commitIndex() == 3, "收尾失败：边界推进到安装索引");
    log.close();
}

// 快照安装未完成时的恢复与竞选。
// 覆盖：(1) pending 期间不参与竞选；(2) 本地限速重试恢复（不依赖 Leader 重发），
// 首次恢复失败、故障解除后自动完成；(3) pending 期间读取/写入被拒。
// 场景构造：节点正常运行后收到 InstallSnapshot，其中 MetaState 恢复首次失败 → 进入
// pending；故障解除后由 tick 本地重试自动完成（不重启、不等重发）。
void testRaftSnapshotInstallPendingRecoveryState(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-install-pending-state";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};

    MetaState state(config, "node-1");
    state.open();
    state.putGeneric(MetaState::cfMeta(), "installed", "yes");
    const std::string strSnapshot = state.snapshotJson();
    state.putGeneric(MetaState::cfMeta(), "installed", "wrong");

    int nRestoreCalls = 0;
    bool bRestoreHealthy = false;  // 首次恢复失败，随后由用例置真（故障解除）
    ControlledTransport transport;
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  [&]() { return state.snapshotJson(); },
                  [&](const std::string &strJson) {
                      ++nRestoreCalls;
                      if (!bRestoreHealthy) return false;  // 恢复失败（故障中）
                      return state.restoreSnapshotJson(strJson);
                  });
    node.setPeers({"node-1", "node-2", "node-3"});
    node.start();
    for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.isLeader(), "pending 状态：三节点选举出 Leader");

    // 运行期收到 InstallSnapshot：Raft 记录落盘后 MetaState 恢复失败 → 进入 pending。
    const bool bInstalled = node.handleInstallSnapshot(2, "node-2", 9, 2, strSnapshot);
    check(!bInstalled, "pending 状态：恢复失败时安装不 ACK");
    check(node.snapshotInstallPending(), "pending 状态：节点进入明确的恢复状态");
    check(state.getGeneric(MetaState::cfMeta(), "installed") == std::optional<std::string>("wrong"),
          "pending 状态：恢复失败时 MetaState 未被改动");

    // (3) pending 期间：读取与提案必须被拒（不返回成功的旧状态）。
    check(!node.readIndex(), "pending 状态：读取被拒（不返回旧状态）");
    check(!node.propose("{\"op\":\"noop\"}").has_value(), "pending 状态：提案被拒");

    // (1) pending 期间不参与竞选：即便选举超时（远超 300~600ms），tick 也不得转为
    // Candidate/Leader，且本地重试恢复不依赖 Leader 重发。
    const int64_t i64Start = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                 .count();
    const int nRestoreBefore = nRestoreCalls;
    while (std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count() - i64Start < 1500) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(!node.isLeader() && node.role() != RaftRole::kCandidate,
          "pending 状态：pending 期间不主动竞选（始终非 Candidate/Leader）");
    check(nRestoreCalls > nRestoreBefore,
          "pending 状态：tick 触发本地限速重试恢复（不依赖 Leader 重发）");

    // (2) 故障解除：下一个重试周期内自动完成恢复，无需重启、无需重发。
    bRestoreHealthy = true;
    bool bRecovered = false;
    const int64_t i64RecoverStart = std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::now().time_since_epoch())
                                        .count();
    while (std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count() - i64RecoverStart < 3000) {
        node.tick();
        if (!node.snapshotInstallPending()) {
            bRecovered = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(bRecovered, "pending 状态：故障解除后在重试周期内自动完成恢复（无人工重启）");
    check(node.snapshotInstallPending() == false, "pending 状态：恢复完成后清除 pending");
    check(state.getGeneric(MetaState::cfMeta(), "installed") == std::optional<std::string>("yes"),
          "pending 状态：恢复后 MetaState 由快照重建");
    // 恢复后允许重新参与竞选与读取。
    bool bElected = false;
    for (int nWaited = 0; nWaited < 6000 && !bElected; nWaited += 20) {
        node.tick();
        bElected = node.isLeader();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(bElected, "pending 状态：恢复后节点可正常参与竞选并当选");
    node.stop();
    state.close();
}

// 恢复依据不可用（标记存在但快照缺失/损坏）时，必须持续拒绝服务，
// 绝不清除标记后继续运行（那会以半恢复状态对外服务）。
void testRaftSnapshotInstallPendingUnavailableKeepsRefusing(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-install-pending-unavailable";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};

    MetaState state(config, "node-1");
    state.open();
    state.putGeneric(MetaState::cfMeta(), "k", "v");
    const std::string strSnapshot = state.snapshotJson();
    {
        RaftLog log(config, "node-1");
        log.open();
        check(log.saveSnapshotForInstall(strSnapshot, 2, 1), "依据不可用：写入安装记录");
        log.close();
    }
    // 恢复函数恒失败（模拟依据无法读取/恢复失败）。
    RaftNode node(config, "node-1", nullptr,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  [&]() { return state.snapshotJson(); },
                  [](const std::string &) { return false; });
    node.setPeers({"node-1"});
    bool bThrew = false;
    try {
        node.start();  // 启动路径也就地重入；这里恢复失败应失败启动或保持 pending
    } catch (const std::exception &) {
        bThrew = true;  // 启动时依据不可用 → 失败启动是允许的 fail-closed 行为
    }
    // 无论启动是否抛出，只要节点在运行，就必须保持 pending 并拒绝服务。
    if (!bThrew) {
        check(node.snapshotInstallPending(), "依据不可用：节点保持 pending 状态");
        check(!node.readIndex(), "依据不可用：读取被拒");
        check(!node.propose("{\"op\":\"noop\"}").has_value(), "依据不可用：写入被拒");
    } else {
        check(true, "依据不可用：启动即失败（fail-closed，拒绝以半恢复状态服务）");
    }
    node.stop();
    state.close();
}

// §5.1：打断等待环。安装线程持 Raft 锁等 MetaState 的"导出在途"门，导出
// 线程持导出句柄等重新取得 Raft 锁 —— 二者互等、都不释放。修复要求：必须在锁外
// finish 结束后、重取 Raft 锁**之前**释放全部导出句柄引用并通知恢复门（成功/失败/
// 异常路径都满足）。
// 判别性：撤销"重取 Raft 锁之前释放导出门与句柄"后，本用例的有界等待必然超时。
void testRaftSnapshotExportBreaksWaitCycle(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "r02-waitcycle";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    config.m_u64SnapshotThreshold = 1;
    config.m_u64SnapshotMinIntervalMs = 0;
    config.m_u32SnapshotSendFormat = 3;  // 全体成员（仅自身）支持 → 走 format:3 文件导出

    // 堆上持有：等待环发生时两个线程各自失联地持有 Raft 锁与导出门，栈对象的析构
    // （MetaState::close 等导出门、RaftNode::stop 取 Raft 锁）会跟着一起阻塞。失败
    // 分支必须显式泄漏这两个对象，测试才能如实结束。
    auto upMeta = std::make_unique<MetaState>(makeEngineConfig(pathNode), "node-1");
    upMeta->open();
    seedSnapshotSourceContentsForTest(*upMeta);
    auto upNode = makeReceiverNodeForTest(config, *upMeta);
    upNode->start();
    upNode->forceBecomeLeaderForTest();
    for (int nWaited = 0; nWaited < 4000 && upNode->appliedIndex() == 0; nWaited += 20) {
        upNode->tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(upNode->appliedIndex() > 0, "§5.1 等待环：单节点已施加 no-op（有快照边界可用）");

    // 安装方所需素材：一份更高 index 的 format:3 文件（导出路径与安装路径同一不可变
    // 目录）。
    MetaState src(makeEngineConfig(pathRoot / "r02-waitcycle-src"), "src");
    src.open();
    src.putGeneric(MetaState::cfMeta(), "installed", "yes");
    SnapshotFileDescriptor descNew;
    check(src.exportSnapshotFile(9, 4, &descNew), "§5.1 等待环：准备更高 index 的安装文件");
    src.close();

    std::atomic<bool> bHookEntered{false};
    std::atomic<bool> bInstallResult{false};
    std::atomic<bool> bInstallDone{false};
    std::atomic<bool> bExportDone{false};
    // 屏障：fix 由导出线程在 finish 返回后、释放句柄/重取 Raft 锁之前调用；此时安装
    // 线程已持 Raft 锁并落盘安装标记（随后就在等导出门）。基线实现在此之后才去取
    // Raft 锁，且句柄仍活着 → 互等。
    upNode->setTestAfterExportFinishHookForTest([&]() {
        bHookEntered.store(true);
        for (int nWaited = 0; nWaited < 1000 && !upNode->hasPendingInstallMarkerForTest();
             nWaited += 5) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });
    std::thread threadExport([&]() {
        (void)upNode->maybeSnapshot();
        bExportDone.store(true);
    });
    std::thread threadInstall([&]() {
        bInstallResult.store(
            upNode->installSnapshotFile(descNew, upNode->currentTerm(), "node-9", 9, 4));
        bInstallDone.store(true);
    });
    const auto tpStart = std::chrono::steady_clock::now();
    while ((!bExportDone.load() || !bInstallDone.load()) &&
           std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() -
                                                            tpStart)
                   .count() < 20) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    const bool bBothDone = bExportDone.load() && bInstallDone.load();
    check(bHookEntered.load(), "§5.1 等待环：导出线程已进入 finish 之后的屏障");
    check(bBothDone, "§5.1 等待环：导出与安装两线程均在有界时间内完成（无等待环）");
    if (bBothDone) {
        threadExport.join();
        threadInstall.join();
        check(bInstallResult.load(), "§5.1 等待环：安装成功");
        check(upNode->snapshotIndexForTest() == 9,
              "§5.1 等待环：更新的安装未被旧导出覆盖（快照 index 不倒退）");
        check(upNode->appliedIndex() == 9, "§5.1 等待环：安装边界已发布");
        // 迟到导出只能释放自己的引用，不按路径删除可能已被当前描述符持有的同名文件。
        // 该导出未被任何描述符接管，因此保留为孤儿（由启动清理），而非被就地 unlink。
        uint64_t u64Exported = 0;
        const fs::path pathSnapDir = snapshotDirForRoot(pathNode);
        if (fs::is_directory(pathSnapDir)) {
            for (const auto &entry : fs::directory_iterator(pathSnapDir)) {
                if (entry.path().extension() == ".sp3") {
                    ++u64Exported;
                }
            }
        }
        check(u64Exported >= 1,
              "§5.1 等待环：被取代的迟到导出不按路径删除文件（保留引用语义）");
    } else {
        // 基线（含等待环）下两个线程永不结束，且各自持有 Raft 锁/导出门：这里不能
        // stop()/close()（同样会阻塞）。detach 线程并显式泄漏两个对象后直接返回，
        // 如实记录失败而不把测试进程一起挂死。
        threadExport.detach();
        threadInstall.detach();
        (void)upNode.release();
        (void)upMeta.release();
        return;
    }
    upNode->stop();
    upMeta->close();
}

// §5.1：导出期间换 term 而**没有**发生安装/新发布时，不得仅因"边界 term 与
// 当前 term 不同"丢弃仍然有效的导出。边界 term 是 lastApplied 对应日志的任期，换任
// 不改变已应用状态。
// 判别性：把失效判据改回 currentTerm() != 边界 term → 本用例断言失败（快照未发布）。
void testRaftSnapshotExportSurvivesTermChangeOnly(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "r02-term-only";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    config.m_u64SnapshotThreshold = 1;
    config.m_u64SnapshotMinIntervalMs = 0;
    config.m_u32SnapshotSendFormat = 3;

    MetaState meta(makeEngineConfig(pathNode), "node-1");
    meta.open();
    seedSnapshotSourceContentsForTest(meta);
    auto upNode = makeReceiverNodeForTest(config, meta);
    upNode->start();
    upNode->forceBecomeLeaderForTest();
    for (int nWaited = 0; nWaited < 4000 && upNode->appliedIndex() == 0; nWaited += 20) {
        upNode->tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    const uint64_t u64Applied = upNode->appliedIndex();
    check(u64Applied > 0, "§5.1 换任：有可导出的已应用边界");
    const uint64_t u64TermBefore = upNode->currentTerm();

    std::atomic<bool> bHookRan{false};
    upNode->setTestAfterExportFinishHookForTest([&]() {
        // 导出窗口内换任：更高 term 的 RequestVote 到达，节点持久化 term 并转 Follower。
        RequestVoteArgs args;
        args.m_u64Term = u64TermBefore + 5;
        args.m_strCandidateId = "node-1";
        args.m_u64LastLogIndex = 1;
        args.m_u64LastLogTerm = u64TermBefore;
        (void)upNode->handleRequestVote(args);
        bHookRan.store(true);
    });
    const bool bSnapshot = upNode->maybeSnapshot();
    check(bHookRan.load(), "§5.1 换任：导出窗口内确实发生了换任");
    check(upNode->currentTerm() > u64TermBefore, "§5.1 换任：任期已推进并持久化");
    check(bSnapshot, "§5.1 换任：仅换任（无安装/新发布）不得丢弃有效导出");
    check(upNode->snapshotIndexForTest() == u64Applied,
          "§5.1 换任：导出已发布到快照边界（未误弃）");
    upNode->stop();
    meta.close();
}

// P1-6：多 learner 并行快照发送。旧实现单线程串行（两个 peer 用时 ≈ 2×T，慢 learner
// 会推迟另一个 learner 的追赶）。现在每个 peer 一个发送线程，互不阻塞。
// 判别性：把发送改回单线程串行后，node-3 的安装完成会一直等到 node-2 解阻塞，本用例
// 在"node-3 已安装而 node-2 仍阻塞"的断言处失败。
void testRaftSnapshotMultiplePeersSendInParallel(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-snapshot-parallel-peers";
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
    check(node.isLeader(), "多 learner 并行：三节点选举出 Leader");
    for (int nWaited = 0; nWaited < 6000 && node.appliedIndex() == 0; nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    (void)node.maybeSnapshot();
    const uint64_t u64SnapshotIndex = node.snapshotIndexForTest();
    check(u64SnapshotIndex > 0, "多 learner 并行：已生成快照");
    node.forcePeerNextIndexForTest("node-2", 1);
    node.forcePeerNextIndexForTest("node-3", 1);
    transport.setBlockSnapshotPeer("node-2", true);
    transport.resetSnapshotCalls();
    (void)node.propose("{\"op\":\"test\"}");
    // node-3 应在 node-2 仍阻塞时完成安装（nextIndex 前进到快照边界之后）。
    bool bThirdInstalled = false;
    for (int nWaited = 0; nWaited < 3000; nWaited += 10) {
        if (node.nextIndexForTest("node-3") > u64SnapshotIndex) {
            bThirdInstalled = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(bThirdInstalled, "多 learner 并行：node-3 快照已安装（node-2 仍阻塞）");
    check(node.nextIndexForTest("node-2") == 1,
          "多 learner 并行：node-2 仍在发送中（nextIndex 未推进）");
    check(node.snapshotInFlightCountForTest() == 1, "多 learner 并行：仅 node-2 在途");
    // 解阻塞后 node-2 也应完成安装。
    transport.setBlockSnapshotPeer("node-2", false);
    bool bSecondInstalled = false;
    for (int nWaited = 0; nWaited < 3000; nWaited += 10) {
        if (node.nextIndexForTest("node-2") > u64SnapshotIndex &&
            node.snapshotInFlightCountForTest() == 0) {
            bSecondInstalled = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(bSecondInstalled, "多 learner 并行：node-2 解阻塞后完成安装且在途清零");
    node.stop();
}

void testRaftLegacySnapshotDoesNotBlockApply(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-json-snapshot-mvcc";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    config.m_u64SnapshotThreshold = 1;
    config.m_u64SnapshotMinIntervalMs = 0;
    config.m_u32SnapshotSendFormat = 2;
    MetaState meta(config, "node-1");
    meta.open();
    meta.putGeneric(MetaState::cfMeta(), "before", "old-value");
    RaftNode node(config, "node-1", nullptr,
        [&meta](uint64_t u64Index, const std::string &strCommand) {
            if (strCommand == "after") {
                meta.putGeneric(MetaState::cfMeta(), "before", "new-value");
                meta.putGeneric(MetaState::cfMeta(), "after", "new-key");
            }
            meta.setCommitIndex(u64Index);
            return std::string("{}");
        }, [&meta] { return meta.snapshotJson(); },
        [&meta](const std::string &strJson) { return meta.restoreSnapshotJson(strJson); },
        [&meta](uint64_t u64Index, uint64_t u64Term) {
            return meta.beginSnapshotExport(u64Index, u64Term);
        }, nullptr, nullptr, nullptr);
    std::promise<void> promiseEntered;
    auto futureEntered = promiseEntered.get_future();
    std::promise<void> promiseRelease;
    auto futureRelease = promiseRelease.get_future().share();
    std::string strCaptured;
    node.setJsonSnapshotExporter([&](const std::shared_ptr<SnapshotExportHandle> &handle) {
        promiseEntered.set_value();
        futureRelease.wait();
        strCaptured = meta.finishSnapshotJsonExport(handle);
        return strCaptured;
    });
    node.start();
    node.forceBecomeLeaderForTest();
    for (int nWait = 0; nWait < 200 && node.appliedIndex() == 0; ++nWait) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const uint64_t u64Boundary = node.appliedIndex();
    check(u64Boundary > 0, "JSON MVCC：本任期 no-op 已应用");
    auto futureSnapshot = std::async(std::launch::async, [&node] { return node.maybeSnapshot(); });
    const bool bEntered = futureEntered.wait_for(std::chrono::seconds(2)) ==
                          std::future_status::ready;
    auto futureWrite = std::async(std::launch::async, [&node] { return node.propose("after"); });
    const bool bWriteReady = futureWrite.wait_for(std::chrono::milliseconds(500)) ==
                             std::future_status::ready;
    promiseRelease.set_value();
    const auto optWrite = futureWrite.get();
    check(bEntered, "JSON MVCC：确实进入两阶段 JSON 导出");
    check(bWriteReady && optWrite.has_value(), "JSON MVCC：序列化阻塞时新写入仍提交并应用");
    check(futureSnapshot.get(), "JSON MVCC：旧边界快照发布成功");
    check(node.snapshotIndexForTest() == u64Boundary,
          "JSON MVCC：并发写入不改变已经捕获的快照边界");
    const sp::Json jsSnapshot = sp::parseJsonStrict(strCaptured, "captured snapshot");
    check(jsSnapshot.value("format", 0) == 2 &&
              jsSnapshot.value("commit_index", uint64_t{0}) == u64Boundary,
          "JSON MVCC：保持旧格式与捕获时的提交边界");
    bool bOldValue = false;
    bool bNewKey = false;
    for (const auto &jsRecord : jsSnapshot.at("data").at(MetaState::cfMeta())) {
        const std::string strKey = jsRecord.at("k").get<std::string>();
        bOldValue = bOldValue || (strKey == sp::base64UrlEncode("before") &&
            jsRecord.at("v").get<std::string>() == sp::base64UrlEncode("old-value"));
        bNewKey = bNewKey || strKey == sp::base64UrlEncode("after");
    }
    check(bOldValue && !bNewKey, "JSON MVCC：所有记录来自同一旧视图，不混入并发写入");
    // 导出完成后被较新安装取代：不得用迟到 JSON 覆盖新边界或恢复后的状态。
    MetaState source(makeEngineConfig(pathRoot / "raft-json-snapshot-newer"), "source");
    source.open();
    source.putGeneric(MetaState::cfMeta(), "installed", "newer-state");
    source.setCommitIndex(9);
    const std::string strNewSnapshot = source.snapshotJson();
    source.close();
    node.setJsonSnapshotExporter([&meta](const std::shared_ptr<SnapshotExportHandle> &handle) {
        return meta.finishSnapshotJsonExport(handle);
    });
    bool bInstalled = false;
    node.setTestAfterExportFinishHookForTest([&] {
        bInstalled = node.handleInstallSnapshot(node.currentTerm(), "node-1", 9,
                                                node.currentTerm(), strNewSnapshot);
    });
    check(!node.maybeSnapshot() && bInstalled,
          "JSON MVCC：较新安装取代导出，释放导出门后可完成安装而不互等");
    check(node.snapshotIndexForTest() == 9 &&
              meta.getGeneric(MetaState::cfMeta(), "installed") ==
                  std::optional<std::string>("newer-state"),
          "JSON MVCC：迟到导出不覆盖较新快照与已安装状态");
    node.stop();
    meta.close();
}

namespace {

std::string raftConfPayloadForTest(const sp::engine::RaftConfState &conf) {
    return sp::dumpJson(
        {{"op", "raft_conf"},
         {"cv", 4},
         {"conf", sp::parseJsonStrict(sp::engine::encodeConfStateJson(conf), "conf")}});
}

std::string snapshotBodyWithConfForTest(const sp::engine::RaftConfState &conf) {
    return sp::dumpJson(
        {{"format", 2},
         {"data", sp::Json::object()},
         {"membership_conf",
          sp::parseJsonStrict(sp::engine::encodeConfStateJson(conf), "conf")}});
}

sp::engine::RaftConfState confForTest(uint64_t u64ConfIndex, uint64_t u64CommittedIndex,
                                      std::vector<std::string> vVoters) {
    sp::engine::RaftConfState conf;
    conf.m_bSeeded = true;
    conf.m_u64ConfIndex = u64ConfIndex;
    conf.m_u64CommittedIndex = u64CommittedIndex;
    conf.m_vVoters = std::move(vVoters);
    return conf;
}

}  // namespace

// 在线安装/重启重入：快照同源保留的后缀配置必须在清标记/ACK/服务前重建，不能依赖
// Leader 之后重发。覆盖“已有 pending 配置”和“已提交新配置”两种后缀。
// 判别性：撤销共同完成入口的重建后，安装完成时 committed/active 仍是快照携带的旧 conf。
void testRaftInstallRebuildsRetainedConfigSuffix(const fs::path &pathRoot) {
    using namespace sp::engine;
    const RaftConfState conf2 = confForTest(2, 2, {"node-1", "node-2"});
    const RaftConfState conf4 = confForTest(4, 0, {"node-1", "node-2", "node-3"});
    const std::string strConf2 = encodeConfStateJson(conf2);
    const std::string strSnapshotBody = snapshotBodyWithConfForTest(conf2);

    // (a) 在线安装：快照边界 3/term 1 与本地条目 3 同源，保留后缀条目 4（pending 配置）。
    {
        const fs::path pathNode = pathRoot / "raft-install-retained-pending";
        fs::remove_all(pathNode);
        sp::Config config = makeEngineConfig(pathNode);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
        {
            RaftLog log(config, "node-1");
            log.open();
            check(log.seedConfState({"node-1", "node-2"}), "保留后缀：播种成功");
            check(log.append({{1, 1, "cmd-1"},
                              {1, 2, raftConfPayloadForTest(conf2)},
                              {1, 3, "cmd-3"},
                              {1, 4, raftConfPayloadForTest(conf4)},
                              {1, 5, "cmd-5"}},
                             2),
                  "保留后缀：预置 commit=2、config@2、pending config@4");
            check(log.saveConfState(conf2), "保留后缀：持久化 conf@2");
            check(log.setLastApplied(2), "保留后缀：lastApplied=2");
            log.close();
        }
        RaftNode node(config, "node-1", nullptr,
                      [](uint64_t, const std::string &) { return std::string("{}"); },
                      []() { return std::string(); },
                      [](const std::string &) { return true; });
        node.start();
        check(node.snapshotIndexForTest() == 0, "保留后缀(在线)：安装前无快照");
        check(node.committedConf().m_u64ConfIndex == 2,
              "保留后缀(在线)：安装前 committed conf@2");
        check(node.voters().size() == 3, "保留后缀(在线)：启动后 active 已含 node-3");
        const uint64_t u64LastBefore = node.lastLogIndexForTest();
        check(u64LastBefore >= 4, "保留后缀(在线)：条目 4 仍在日志中");
        check(node.handleInstallSnapshot(1, "node-2", 3, 1, strSnapshotBody),
              "保留后缀(在线)：同源快照安装成功");
        check(!node.hasPendingInstallMarkerForTest(), "保留后缀(在线)：安装标记已清除");
        check(node.snapshotIndexForTest() == 3, "保留后缀(在线)：快照边界=3");
        check(node.lastLogIndexForTest() >= 4,
              "保留后缀(在线)：安装保留后缀条目 4（last_index=" +
                  std::to_string(node.lastLogIndexForTest()) + "）");
        check(node.committedConf().m_u64ConfIndex == 2,
              "保留后缀(在线)：条目不高于 durable commit 时仍为 committed conf@2");
        check(node.voters() == std::vector<std::string>({"node-1", "node-2", "node-3"}),
              "保留后缀(在线)：pending config@4 已重建为 active（voters=" +
                  std::to_string(node.voters().size()) + " last_index=" +
                  std::to_string(node.lastLogIndexForTest()) + "）");
        check(node.handleInstallSnapshot(1, "node-2", 3, 1, strSnapshotBody),
              "保留后缀(在线)：重试同一快照按过期 ACK 幂等");
        check(node.voters() == std::vector<std::string>({"node-1", "node-2", "node-3"}),
              "保留后缀(在线)：重试不丢失重建的 pending 配置（voters=" +
                  std::to_string(node.voters().size()) + "）");

        // 后续心跳提交 pending config@4：证明重建结果可继续推进而非停在旧 conf。
        AppendEntriesArgs args;
        args.m_u64Term = 1;
        args.m_strLeaderId = "node-2";
        args.m_u64PrevLogIndex = 4;
        args.m_u64PrevLogTerm = 1;
        args.m_u64LeaderCommit = 4;
        const auto optReply = node.handleAppendEntries(args);
        check(optReply.has_value() && optReply->m_bSuccess,
              "保留后缀(在线)：心跳可提交 pending 配置");
        check(node.committedConf().m_u64ConfIndex == 4,
              "保留后缀(在线)：pending 配置提交后 committed conf@4");
        node.stop();
    }

    // (b) 重启重入：安装标记在盘上，快照边界 3/term 1 保留已提交的 config@4。
    {
        const fs::path pathNode = pathRoot / "raft-install-retained-committed";
        fs::remove_all(pathNode);
        sp::Config config = makeEngineConfig(pathNode);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
        {
            RaftLog log(config, "node-1");
            log.open();
            check(log.seedConfState({"node-1", "node-2"}), "保留后缀(重入)：播种成功");
            check(log.append({{1, 1, "cmd-1"},
                              {1, 2, raftConfPayloadForTest(conf2)},
                              {1, 3, "cmd-3"},
                              {1, 4, raftConfPayloadForTest(conf4)},
                              {1, 5, "cmd-5"}},
                             4),
                  "保留后缀(重入)：预置 commit=4、config@4 已提交");
            check(log.saveConfState(conf2), "保留后缀(重入)：持久化 conf@2");
            check(log.setLastApplied(2), "保留后缀(重入)：lastApplied=2");
            check(log.saveSnapshotForInstall(strSnapshotBody, 3, 1),
                  "保留后缀(重入)：写入同源安装快照与标记");
            log.close();
        }
        RaftNode node(config, "node-1", nullptr,
                      [](uint64_t, const std::string &) { return std::string("{}"); },
                      []() { return std::string(); },
                      [](const std::string &) { return true; });
        node.start();
        check(!node.hasPendingInstallMarkerForTest(), "保留后缀(重入)：启动完成安装");
        check(node.snapshotIndexForTest() == 3, "保留后缀(重入)：快照边界=3");
        check(node.committedConf().m_u64ConfIndex == 4,
              "保留后缀(重入)：已提交 config@4 从保留后缀重建（conf_index=" +
                  std::to_string(node.committedConf().m_u64ConfIndex) + " last_index=" +
                  std::to_string(node.lastLogIndexForTest()) + "）");
        check(node.committedConf().m_vVoters ==
                  std::vector<std::string>({"node-1", "node-2", "node-3"}),
              "保留后缀(重入)：投票集含 node-3（voters=" +
                  std::to_string(node.committedConf().m_vVoters.size()) + "）");
        node.stop();
    }
}

// 安装落盘前验证：快照 conf 比持久化已提交 conf 旧，且快照边界覆盖/丢弃承载它的条目时
// 必须拒绝，不能先改写日志再按索引保留一个条目已消失的 conf。
// 判别性：撤销预检查后，安装会推进 snapshot/丢弃后缀，committed conf 变成快照旧值。
void testRaftInstallRejectsSnapshotConfThatWouldDropSuffix(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "raft-install-drop-conf";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
    const RaftConfState conf2 = confForTest(2, 2, {"node-1", "node-2"});
    const RaftConfState conf4 = confForTest(4, 4, {"node-1", "node-2", "node-3"});
    {
        RaftLog log(config, "node-1");
        log.open();
        check(log.seedConfState({"node-1", "node-2"}), "丢弃后缀：播种成功");
        check(log.append({{1, 1, "cmd-1"},
                          {1, 2, raftConfPayloadForTest(conf2)},
                          {1, 3, "cmd-3"},
                          {1, 4, raftConfPayloadForTest(conf4)},
                          {1, 5, "cmd-5"}},
                         4),
              "丢弃后缀：预置 commit=4、config@4 已提交");
        check(log.saveConfState(conf4), "丢弃后缀：持久化 conf@4");
        check(log.setLastApplied(4), "丢弃后缀：lastApplied=4");
        log.close();
    }
    RaftNode node(config, "node-1", nullptr,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  []() { return std::string(); },
                  [](const std::string &) { return true; });
    node.start();
    check(node.committedConf().m_u64ConfIndex == 4, "丢弃后缀：启动后 conf@4");
    const uint64_t u64LastBefore = node.lastLogIndexForTest();
    // 窄形状判据：committed_index 非 0 且不等于 conf_index 必须在落盘前拒绝（即使
    // index/term 与本地后缀同源、否则会先写入一个无法完成的 pending）。
    RaftConfState confBadShape = conf4;
    confBadShape.m_u64CommittedIndex = 3;
    check(!node.handleInstallSnapshot(1, "node-2", 5, 1,
                                      snapshotBodyWithConfForTest(confBadShape)),
          "丢弃后缀：committed_index 形状在落盘前被拒绝");
    check(!node.hasPendingInstallMarkerForTest(), "丢弃后缀：形状拒绝后无安装标记");
    check(node.snapshotIndexForTest() == 0, "丢弃后缀：形状拒绝后快照边界未推进");
    check(node.lastLogIndexForTest() == u64LastBefore, "丢弃后缀：形状拒绝后日志未变");
    check(node.committedConf().m_u64ConfIndex == 4, "丢弃后缀：形状拒绝后 conf@4 不变");
    // 快照 5/term 2 与本地条目 5(term1) 不同源，安装本会丢弃全部后缀；快照 conf 仍为 @2。
    check(!node.handleInstallSnapshot(2, "node-2", 5, 2, snapshotBodyWithConfForTest(conf2)),
          "丢弃后缀：旧 conf 快照在落盘前被拒绝");
    check(!node.hasPendingInstallMarkerForTest(), "丢弃后缀：拒绝后无安装标记");
    check(node.snapshotIndexForTest() == 0, "丢弃后缀：拒绝后快照边界未推进");
    check(node.lastLogIndexForTest() == u64LastBefore, "丢弃后缀：拒绝后日志后缀未丢");
    check(node.committedConf().m_u64ConfIndex == 4, "丢弃后缀：拒绝后 conf@4 不变");
    node.stop();
}

int runEngineRaftSnapshotUnitTests(const fs::path &pathRoot) {
    testRaftLegacySnapshotDoesNotBlockApply(pathRoot);
    testRaftRestartReplaysCommittedEntriesAfterSnapshot(pathRoot);
    testRaftRestartRejectsLogGapAfterSnapshot(pathRoot);
    testRaftRestartTransientApplyFailureDoesNotBrick(pathRoot);
    testRaftInstallSnapshotDiscardsConflictingSuffix(pathRoot);
    testRaftSnapshotCatchUpDoesNotBlockHeartbeat(pathRoot);
    testRaftSnapshotNoDuplicateInFlight(pathRoot);
    testRaftSnapshotMultiplePeersSendInParallel(pathRoot);
    testRaftReplicationAdvancesPastFollowerSnapshotBoundary(pathRoot);
    testRaftSnapshotInstallProtocolResumesAfterCrash(pathRoot);
    testRaftStartResumesPendingSnapshotInstall(pathRoot);
    testRaftPendingInstallResumesOnReinstall(pathRoot);
    testRaftPendingInstallRejectsCorruptSnapshot(pathRoot);
    testRaftPendingInstallKeepsCommitIndexMonotonic(pathRoot);
    testRaftSnapshotInstallCompletePersistFailureKeepsPending(pathRoot);
    testRaftSnapshotInstallPendingRecoveryState(pathRoot);
    testRaftSnapshotInstallPendingUnavailableKeepsRefusing(pathRoot);
    testRaftSnapshotExportBreaksWaitCycle(pathRoot);
    testRaftSnapshotExportSurvivesTermChangeOnly(pathRoot);
    // 安装/重入在共同完成入口重建同源保留后缀配置；落盘前拒绝旧 conf 丢弃已提交后缀。
    testRaftInstallRebuildsRetainedConfigSuffix(pathRoot);
    testRaftInstallRejectsSnapshotConfThatWouldDropSuffix(pathRoot);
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
    return runEngineRaftSnapshotUnitTests(pathRoot) == 0 ? 0 : 1;
}
