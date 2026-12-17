// 引导命令、成员降级判据与在线信封（引擎单测，P0-6 按域拆分，纯机械搬移）。
// 测试函数体逐字未改；共享 fixture 见 tests/support/（offline_fixtures 依次包含
// support 与 fixtures）。
#include "support/engine_unit_offline_fixtures.h"
#include "support/engine_unit_entrypoints.h"


// 最终形态：改状态的引导命令**不再直写本地 MetaState**，
// 而是把完整管理命令写入本节点队列（admin_queue/<seq>，与 Raft 日志同库、独立键空间、
// 不进快照）。启动后由消费器按序经 Raft 提交，命令随 Raft 复制，不会被快照恢复撤销。
// 本用例锁定：
//   1) 有快照的节点上，改状态引导命令**入队成功**（不再被过渡门禁拒绝），且
//      MetaState 全量内容逐字节未变（引导写路径已不直写状态机）；
//   2) 命令确实落在 admin_queue/ 且是带离线信封的 cv=2 管理命令；
//   3) 只读命令（list-*）仍读本地 MetaState。
// 判别性：把入队改回"有快照即拒绝"，则"入队成功"断言失败；把入队改回直写 MetaState，
// 则"MetaState 逐字节未变"断言失败。
void testBootstrapWriteGateRejectsOnSnapshot(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathGate = pathRoot / "bootstrap-gate-snapshot";
    fs::remove_all(pathGate);
    std::string strStateError;

    // 空库（无快照、无日志）：引导入队成功并返回"经 Raft 生效"提示。
    std::string strProjectId;
    std::string strWarning = "sentinel";
    check(bootstrapCreateProject(pathGate.string(), "gate-proj", strProjectId, strStateError,
                                 std::string(), &strWarning) == 0,
          "引导门禁：空库建项目入队成功");
    check(strStateError.empty(), "引导门禁：空库成功路径无错误");
    std::string strToken;
    check(bootstrapIssueToken(pathGate.string(), strProjectId, true, strToken, strStateError,
                              std::string(), &strWarning) == 0,
          "引导门禁：空库签发令牌入队成功");
    const std::string strDigest = sp::tokenDigest(strToken);

    // 模拟"服务已运行并生成过快照"：同一根目录上写日志并保存快照（快照边界非 0）。
    {
        RaftLog raftLog(makeEngineConfig(pathGate), "node-1");
        raftLog.open();
        LogEntry entry;
        entry.m_u64Term = 3;
        entry.m_u64Index = 1;
        entry.m_strPayload = "{\"op\":\"noop\"}";
        check(raftLog.append({entry}), "引导门禁：模拟运行期日志追加");
        check(raftLog.saveSnapshot("{\"data\":{}}", 1, 3), "引导门禁：模拟运行期快照落盘");
        check(raftLog.snapshotIndex() == 1, "引导门禁：现场 snapshot_index != 0");
        raftLog.close();
    }

    // 操作前快照 MetaState 全量内容（用于断言引导不直写状态机）。
    auto fnStateText = [&pathGate]() {
        MetaState state(makeEngineConfig(pathGate), "unit-bootstrap-gate");
        state.open();
        const std::string strText = state.snapshotJson();
        state.close();
        return strText;
    };
    const std::string strStateBefore = fnStateText();

    // 有快照的节点上，所有改状态入口都必须入队成功（命令经 Raft 提交，不受快照恢复影响）。
    const std::string strFakeUserId(32, 'a');
    std::string strError;
    std::string strOut;
    check(bootstrapCreateProject(pathGate.string(), "gate-proj-2", strProjectId, strError) == 0,
          "引导门禁：有快照时建项目仍入队成功（不再被过渡门禁拒绝）");
    std::string strTokenIgnored;
    check(bootstrapIssueToken(pathGate.string(), strProjectId, true, strTokenIgnored, strError) ==
              0,
          "引导门禁：有快照时签发令牌入队成功");
    check(bootstrapRevokeToken(pathGate.string(), strDigest, strError) == 0,
          "引导门禁：有快照时吊销令牌入队成功");
    check(bootstrapRevokeAllTokens(pathGate.string(), strProjectId, strOut, strError) == 0,
          "引导门禁：有快照时批量吊销入队成功");
    std::string strUserId;
    if (sp::argon2Available()) {
        check(bootstrapCreateUser(pathGate.string(), "gateuser", "gate-password-123", "gate",
                                  {{strProjectId, true}}, strUserId, strError) == 0,
              "引导门禁：有快照时建用户入队成功");
    } else {
        std::cout << "SKIP: 未编译 libargon2，跳过「有快照时建用户入队」1 项\n";
    }
    check(bootstrapGrantUserProject(pathGate.string(), strFakeUserId, strProjectId, true,
                                    strError) == 0,
          "引导门禁：有快照时授权入队成功");
    check(bootstrapRevokeUserProject(pathGate.string(), strFakeUserId, strProjectId, strError) == 0,
          "引导门禁：有快照时撤销授权入队成功");
    check(bootstrapSetUserDisabled(pathGate.string(), strFakeUserId, true, strError) == 0,
          "引导门禁：有快照时禁用用户入队成功");
    check(bootstrapSetUserDisabled(pathGate.string(), strFakeUserId, false, strError) == 0,
          "引导门禁：有快照时启用用户入队成功");
    check(bootstrapRevokeUserSessions(pathGate.string(), strFakeUserId, strOut, strError) == 0,
          "引导门禁：有快照时撤销会话入队成功");

    // 判别性核心：引导写路径不得直写 MetaState（全量内容逐字节未变）。
    check(strStateBefore == fnStateText(),
          "引导门禁：入队后 MetaState 全量内容逐字节未变（未直写状态机）");

    // 命令确实落在 admin_queue/，且是离线来源、cv=2 的管理命令。
    {
        RaftLog raftLog(makeEngineConfig(pathGate), "node-1");
        raftLog.open();
        const auto vEntries = raftLog.listAdminQueueEntries(32);
        bool bSawCreateProject = false;
        bool bAllOfflineCv2 = true;
        for (const auto &[u64Seq, strPayload] : vEntries) {
            (void)u64Seq;
            const sp::Json js = sp::parseJsonStrict(strPayload, "admin queue cmd");
            if (js.value("source", "") != cmd::kAdminSourceOfflineQueue) {
                bAllOfflineCv2 = false;
            }
            if (js.value("cv", 0ULL) != 2ULL) {
                bAllOfflineCv2 = false;
            }
            if (js.value("op", "") == cmd::kCreateProject) {
                bSawCreateProject = true;
            }
            // 令牌明文绝不进队列：任意队列项都不应包含明文令牌串。
            check(strPayload.find(strToken) == std::string::npos,
                  "引导门禁：队列项不含令牌明文");
        }
        check(!vEntries.empty(), "引导门禁：改状态命令已入队");
        check(bSawCreateProject, "引导门禁：create_project 命令已入队");
        check(bAllOfflineCv2, "引导门禁：全部队列项为 offline_queue 来源且 cv=2");
        raftLog.close();
    }

    // 只读命令不受限制：仍读本地 MetaState（在落后节点上可能读到旧数据）。
    std::string strOutList;
    check(bootstrapListProjects(pathGate.string(), strOutList, strError) == 0,
          "引导门禁：list-projects 不受限");
    check(bootstrapListTokensInfo(pathGate.string(), strProjectId, strOutList, strError) == 0,
          "引导门禁：list-tokens 不受限");
    check(bootstrapListTokens(pathGate.string(), strProjectId, strOutList, strError) == 0,
          "引导门禁：list-tokens（旧接口）不受限");
    check(bootstrapListUsers(pathGate.string(), strOutList, strError) == 0,
          "引导门禁：list-users 不受限");
}

// 无快照但 Raft 日志非空时，改状态的引导命令同样入队、并在
// 单机启动消费后经 Raft 生效。本用例锁定"入队成功 + 队列就绪门控"两件事，并驱动
// 消费器把命令提交、确认消费后队列清空。
// 判别性：若入队路径被拒绝，则"入队成功"断言失败；若消费器不删队列项，则"队列已清空"
// 断言失败。
void testBootstrapWriteGateWarnsWhenLogNonEmpty(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathGate = pathRoot / "bootstrap-gate-lognonempty";
    fs::remove_all(pathGate);
    std::string strProjectId;
    std::string strError;
    std::string strWarning;
    check(bootstrapCreateProject(pathGate.string(), "warn-proj", strProjectId, strError,
                                 std::string(), &strWarning) == 0,
          "引导门禁：空库建项目入队成功（队列用例）");

    // 模拟"服务已运行但尚未生成快照"：snapshot_index == 0、lastIndex() > 0。
    {
        RaftLog raftLog(makeEngineConfig(pathGate), "node-1");
        raftLog.open();
        for (uint64_t u64Index = 1; u64Index <= 3; ++u64Index) {
            LogEntry entry;
            entry.m_u64Term = 2;
            entry.m_u64Index = u64Index;
            entry.m_strPayload = "{\"op\":\"noop\"}";
            check(raftLog.append({entry}), "引导门禁：模拟运行期日志追加");
        }
        check(raftLog.snapshotIndex() == 0 && raftLog.lastIndex() == 3,
              "引导门禁：现场无快照但日志非空");
        raftLog.close();
    }

    std::string strToken;
    check(bootstrapIssueToken(pathGate.string(), strProjectId, false, strToken, strError,
                              std::string(), &strWarning) == 0,
          "引导门禁：无快照有日志时签发令牌入队成功");
    check(strError.empty(), "引导门禁：入队路径不报错");

    // 启动单节点引擎：就绪前队列应非空（就绪门控），消费后队列清空、命令经 Raft 生效。
    sp::Config config = makeEngineConfig(pathGate);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "引导队列：引擎启动");
    waitEngineLeader(engine, "引导队列");
    // 启动时 ticker 已尝试消费；驱动一次以确保确定性完成。
    const bool bPending = drainAdminQueueForTest(engine);
    check(!bPending, "引导队列：消费后队列清空");
    // 命令经 Raft 生效：令牌记录已在状态机里（摘要存在），且为 SHADOW 语义下的普通令牌。
    check(tokenForTest(engine, sp::tokenDigest(strToken)).has_value(),
          "引导队列：签发令牌命令经 Raft 生效（摘要已登记）");
    // 项目记录同样生效。
    check(metaStateForTest(engine)->getProjectRecord(strProjectId).has_value(),
          "引导队列：建项目命令经 Raft 生效");
    check(!adminQueuePendingForTest(engine), "引导队列：队列已清空（ready 门控解除）");
    engine.stop();
}

// 引导入口的项目键空间（写入路径 project/、双读回退、grant-project 存在性）。
// 判别性：
//   - bootstrapCreateProject 仍写 package/<pid>/meta → "项目记录落在新键"断言失败（旧键存在）；
//   - bootstrapGrantUserProject 去掉存在性校验 → "授权不存在的项目被拒"断言失败；
//   - 读取路径不回退旧键 → "只有旧键时 issue-token 仍成功"断言失败。
void testBootstrapProjectKeyspace(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathKeyspace = pathRoot / "bootstrap-keyspace";
    fs::remove_all(pathKeyspace);

    // ① 新建项目：命令入队；启动单机引擎消费后，记录必须落在 project/<pid>（新键空间）。
    std::string strProjectId;
    std::string strError;
    check(bootstrapCreateProject(pathKeyspace.string(), "引导项目", strProjectId, strError) == 0,
          "引导键空间：建项目入队成功");
    {
        // 入队后、消费前：本地 MetaState 里**没有**项目记录（引导不直写状态机）。
        MetaState state(makeEngineConfig(pathKeyspace), "unit");
        state.open();
        check(!state.getProject(strProjectId).has_value(),
              "引导键空间：入队后本地状态机尚无项目记录（不直写）");
        state.close();
    }
    sp::Config config = makeEngineConfig(pathKeyspace);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "引导键空间：引擎启动");
    waitEngineLeader(engine, "引导键空间");
    (void)drainAdminQueueForTest(engine);
    {
        MetaState *pState = metaStateForTest(engine);
        const auto optNew = pState->getProject(strProjectId);
        check(optNew.has_value() && optNew->find("引导项目") != std::string::npos,
              "引导键空间：项目记录落在新键 project/<pid>");
        check(!pState->getPackageMeta(strProjectId).has_value(),
              "引导键空间：旧键 package/<pid>/meta 不存在（不再同键空间）");
        check(pState->listPackageMetaOnly().empty(), "引导键空间：package/ 键族无项目记录");
    }
    engine.stop();

    // ② list-projects 走新键（消费后本地状态机已有记录）。
    std::string strOut;
    check(bootstrapListProjects(pathKeyspace.string(), strOut, strError) == 0 &&
              strOut.find(strProjectId) != std::string::npos,
          "引导键空间：list-projects 列出新键项目");
    // ③ issue-token 入队成功（存在性由 apply 复核）。
    std::string strToken;
    check(bootstrapIssueToken(pathKeyspace.string(), strProjectId, true, strToken, strError) == 0,
          "引导键空间：issue-token 入队成功");

    // ④ grant-project 不存在的项目在 apply 被拒（§5.1 未决问题 5）：直接投喂管理命令，
    //    经状态机复核用户/项目存在性后再决定是否落盘。
    const std::string strFakeUser(32, 'b');
    const std::string strFakeProject(32, 'c');
    sp::Config config2 = makeEngineConfig(pathRoot / "bootstrap-keyspace-grant");
    config2.m_strNodeId = "node-1";
    config2.m_vClusterNodes = {"node-1"};
    DistributedEngine engine2(config2);
    check(engine2.start(), "引导键空间：授权校验引擎启动");
    waitEngineLeader(engine2, "引导键空间授权");
    cmd::AdminEnvelope envOffline;
    envOffline.m_strAdminOpId = "ks-grant-offline";
    envOffline.m_strOperatorUserId = "offline-queue";
    envOffline.m_strSource = cmd::kAdminSourceOfflineQueue;
    envOffline.m_i64NowMs = 1000;
    const std::string strGrantFake = applyCommandForTest(
        engine2, cmd::encodeSetWebUserProjectAdmin(strFakeUser, strFakeProject, true, envOffline));
    check(sp::parseJsonStrict(strGrantFake, "grant").value("ok", true) == false,
          "引导键空间：授权不存在的项目在 apply 被拒");
    engine2.stop();

    // ⑤ 过渡期旧键回退：只有旧键时，list-projects 仍可用（只读路径）。
    const fs::path pathLegacy = pathRoot / "bootstrap-keyspace-legacy";
    fs::remove_all(pathLegacy);
    const std::string strLegacyId = "deadbeefdeadbeefdeadbeefdeadbeef";
    const std::string strLegacyJson =
        sp::dumpJson({{"project_id", strLegacyId}, {"project_name", "旧键项目"}});
    {
        MetaState state(makeEngineConfig(pathLegacy), "unit");
        state.open();
        state.putGeneric(MetaState::cfMeta(), keyPackageMeta(strLegacyId), strLegacyJson);
        state.close();
    }
    // 只有旧键时 issue-token 仍入队成功（apply 侧双读回退会确认项目存在）。
    std::string strLegacyToken;
    check(bootstrapIssueToken(pathLegacy.string(), strLegacyId, true, strLegacyToken, strError) == 0,
          "引导键空间：只有旧键时 issue-token 入队成功（双读回退在 apply）");
    std::string strLegacyOut;
    check(bootstrapListProjects(pathLegacy.string(), strLegacyOut, strError) == 0 &&
              strLegacyOut.find(strLegacyId) != std::string::npos,
          "引导键空间：只有旧键时 list-projects 仍列出（过渡期并入旧键）");
}

// P3-3：修复任务的领取/回报全部在 apply 内判定。覆盖租约互斥、到期接管、
// 迟到回报 fencing、重复 DONE 幂等与重试上限；判别性：把租约/持有者判定移出 apply
// 后，并发领取与迟到回报的断言立即失败。
void testRepairTaskApply(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "repair-task-apply");
    sp::Config config = makeEngineConfig(pathRoot / "repair-task-apply");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "修复任务：引擎启动");
    waitEngineLeader(engine, "修复任务");

    const std::string strChunk = std::string(64, 'a');
    const std::string strTask = "repair/" + strChunk + "/7";
    const auto claim = [&](const std::string &strNode, int64_t i64Now) {
        return sp::parseJsonStrict(
            applyCommandForTest(
                engine, sp::dumpJson(cmd::withCommandVersion(
                            {{"op", cmd::kClaimRepairTask},
                             {"task_id", strTask},
                             {"pg_id", 3},
                             {"chunk_id", strChunk},
                             {"generation", 7},
                             {"source_node", "node-2"},
                             {"node_id", strNode},
                             {"now_ms", i64Now},
                             {"lease_ms", 60000}}))),
            "claim_repair_task")
            .value("response", sp::Json::object());
    };
    const auto report = [&](const std::string &strNode, bool bSuccess, int64_t i64Now) {
        return sp::parseJsonStrict(
            applyCommandForTest(
                engine, sp::dumpJson(cmd::withCommandVersion(
                            {{"op", cmd::kReportRepairTask},
                             {"task_id", strTask},
                             {"node_id", strNode},
                             {"success", bSuccess},
                             {"detail", bSuccess ? "" : "digest_mismatch"},
                             {"now_ms", i64Now}}))),
            "report_repair_task")
            .value("response", sp::Json::object());
    };

    const sp::Json jsFirst = claim("node-1", 1'000'000);
    check(jsFirst.value("accepted", false), "修复任务：首个领取者取得租约");
    check(jsFirst.value("task_id", std::string()) == strTask, "修复任务：任务 ID 由块与代际确定");

    const sp::Json jsBusy = claim("node-3", 1'001'000);
    check(!jsBusy.value("accepted", true), "修复任务：租约未到期时其它节点领取被拒");
    check(jsBusy.value("detail", std::string()) == "repair_task_leased",
          "修复任务：拒绝原因是租约被持有");

    const sp::Json jsTakeover = claim("node-3", 1'120'000);
    check(jsTakeover.value("accepted", false), "修复任务：租约到期后其它节点可接管");

    const sp::Json jsStale = report("node-1", true, 1'121'000);
    check(!jsStale.value("recorded", true), "修复任务：被接管后的迟到回报被拒绝（fencing）");
    check(jsStale.value("detail", std::string()) == "repair_task_not_owner",
          "修复任务：迟到回报的拒绝原因");

    const sp::Json jsDone = report("node-3", true, 1'122'000);
    check(jsDone.value("recorded", false), "修复任务：当前持有者可回报 DONE");
    check(jsDone.value("state", std::string()) == "SUCCEEDED", "修复任务：DONE 后任务成功");

    const sp::Json jsDuplicate = report("node-3", true, 1'123'000);
    check(jsDuplicate.value("recorded", false) && jsDuplicate.value("duplicate", false),
          "修复任务：重复 DONE 幂等（不重复计数）");
    const sp::Json jsDoneClaim = claim("node-3", 1'124'000);
    check(!jsDoneClaim.value("accepted", true) &&
              jsDoneClaim.value("detail", std::string()) == "repair_task_done",
          "修复任务：已完成任务不再发放");

    // 失败重试：每次失败释放租约；第三次失败达到上限转 FAILED，且保留重试计数。
    const std::string strTask2 = "repair/" + strChunk + "/8";
    const auto claim2 = [&](int64_t i64Now) {
        return sp::parseJsonStrict(
            applyCommandForTest(
                engine, sp::dumpJson(cmd::withCommandVersion(
                            {{"op", cmd::kClaimRepairTask},
                             {"task_id", strTask2},
                             {"pg_id", 3},
                             {"chunk_id", strChunk},
                             {"generation", 8},
                             {"source_node", "node-2"},
                             {"node_id", "node-1"},
                             {"now_ms", i64Now},
                             {"lease_ms", 60000}}))),
            "claim_repair_task 2")
            .value("response", sp::Json::object());
    };
    const auto failOnce = [&](int64_t i64Now) {
        return sp::parseJsonStrict(
            applyCommandForTest(
                engine, sp::dumpJson(cmd::withCommandVersion(
                            {{"op", cmd::kReportRepairTask},
                             {"task_id", strTask2},
                             {"node_id", "node-1"},
                             {"success", false},
                             {"detail", "digest_mismatch"},
                             {"now_ms", i64Now}}))),
            "report_repair_task 2")
            .value("response", sp::Json::object());
    };
    for (int nAttempt = 1; nAttempt <= 3; ++nAttempt) {
        check(claim2(2'000'000 + nAttempt * 1000).value("accepted", false),
              "修复任务：失败后任务可重新领取");
        const sp::Json jsFail = failOnce(2'000'000 + nAttempt * 1000 + 1);
        check(jsFail.value("recorded", false), "修复任务：失败回报被记录");
        const std::string strExpect = nAttempt < 3 ? "PENDING" : "FAILED";
        check(jsFail.value("state", std::string()) == strExpect,
              "修复任务：重试上限前后状态正确");
    }
    const auto optTask = metaStateForTest(engine)->getTask(strTask2);
    check(optTask.has_value() && optTask->m_nAttempts == 3 &&
              optTask->m_eState == TaskState::kFailed,
          "修复任务：超过上限只标记失败并保留重试计数");
    check(optTask.has_value() && optTask->m_strLastError == "digest_mismatch",
          "修复任务：失败原因有界落盘");

    engine.stop();
}

// P3-1 W1/W3（A16）：降级阻断判据。存在配置条目（conf_index>0）时 inspect-state 的
// membership 分项必须给出 downgrade_blocked=true 与原因；从未发生过成员变更时为 false
// 且不输出原因（旧二进制可原地降级）。判别性：把判据改回恒 false 或删掉 reason 字段，
// 对应断言失败。
void testInspectMembershipDowngradeBlocked(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "inspect-membership-downgrade";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};

    // 现场 1：从未发生成员变更（conf_index=0）→ 可原地降级。
    {
        DistributedEngine engine(config);
        check(engine.start(), "降级阻断：引擎启动");
        waitEngineLeader(engine, "降级阻断");
        engine.stop();
    }
    {
        const OfflineInspection inspection = inspectOfflineState(config);
        check(inspection.m_bComplete, "降级阻断：未变更现场检测完成");
        const sp::Json &jsMembership = inspection.m_jsSections["membership"];
        check(jsMembership.value("conf_index", 1ULL) == 0,
              "降级阻断：未变更现场 conf_index=0");
        check(jsMembership.value("downgrade_blocked", true) == false,
              "降级阻断：未发生成员变更时 downgrade_blocked=false");
        check(!jsMembership.contains("reason"),
              "降级阻断：未阻断时不输出阻断原因");
        check(inspection.m_jsSections["overall"].value("status", std::string()) == "healthy",
              "降级阻断：未变更现场 overall 健康");
    }

    // 现场 2：提交一次成员变更（加入 learner）→ conf_index>0，必须阻断并给出原因。
    {
        DistributedEngine engine(config);
        check(engine.start(), "降级阻断：变更现场引擎启动");
        waitEngineLeader(engine, "降级阻断：变更");
        std::string strError;
        check(engine.changeMembership({"node-1"}, {"node-2"}, strError).has_value(),
              "降级阻断：加入 learner 成功");
        engine.stop();
    }
    {
        const OfflineInspection inspection = inspectOfflineState(config);
        check(inspection.m_bComplete, "降级阻断：变更现场检测完成");
        check(inspection.m_nExitCode == 0,
              "降级阻断：变更现场 overall 仍健康（CLUSTER_NODES 无漂移）");
        const sp::Json &jsMembership = inspection.m_jsSections["membership"];
        const uint64_t u64ConfIndex = jsMembership.value("conf_index", 0ULL);
        check(u64ConfIndex > 0 &&
                  jsMembership.value("committed_conf_index", 0ULL) == u64ConfIndex,
              "降级阻断：conf_index>0 且与 committed_conf_index 相符");
        check(jsMembership.value("downgrade_blocked", false) == true,
              "降级阻断：存在配置条目时 downgrade_blocked=true");
        check(jsMembership.value("reason", std::string()).find("成员变更") !=
                  std::string::npos,
              "降级阻断：阻断时输出原因（降级判据）");
        const sp::Json jsLearners = jsMembership.value("learners", sp::Json::array());
        check(jsLearners.size() == 1 && jsLearners[0] == "node-2",
              "降级阻断：汇报 learner 集（node-2）");
    }
}

// P3-1 W1/W3（A16）性能债：降级阻断判据的成本必须与日志长度无关。
// 判据：日志区间 (snapshot_index, last_index] 里存在配置条目 ⇔
// RaftLog::maxConfEntryIndex() > snapshot_index。诊断读取的日志条目数不随日志长度增长：
// 索引由写路径在同一 sync 批次里维护，诊断只比较最高索引与快照边界。
// 判别性：①把判据改回逐条扫描 → "读取条目数不随日志长度增长"断言失败（本例 4001 条
// 日志会读 4001 条）；②把比较改成 ">=" 或 "!=0" → 截断/压缩后的 blocked=false 断言失败；
// ③漏掉截断清理或跳过水位之后的补扫 → "别的版本追加的配置条目"仍会被漏判，blocked=true
// 断言失败；④去掉打开时的水位任期校验 → 现场 7 里水位之内被改写的配置条目会漏判，
// blocked=true 断言失败。
void testInspectDowngradeCriterionCostIsO1(const fs::path &pathRoot) {
    using namespace sp::engine;
    const auto makeConfPayload = [](uint64_t u64EntryIndex) {
        return sp::dumpJson(
            {{"op", "raft_conf"},
             {"cv", 4},
             {"conf",
              {{"conf_index", u64EntryIndex},
               {"committed_index", 0},
               {"voters", sp::Json::array({"node-1"})},
               {"learners", sp::Json::array()}}}});
    };
    // 直接改 raft/ 库的单个键：模拟"别的版本（不维护配置条目索引）在本库上追加了日志"，
    // 以及"本版本之前写入、没有索引键的旧数据目录"。生产路径不会这样写。
    const auto putRaftKeyDirect = [](const fs::path &pathNode, const std::string &strKey,
                                     const std::string &strValue) {
        rocksdb::Options options;
        options.create_if_missing = false;
        rocksdb::DB *pDb = nullptr;
        if (!rocksdb::DB::Open(options, (pathNode / "raft").string(), &pDb).ok() ||
            pDb == nullptr) {
            return false;
        }
        const bool bOk = pDb->Put(rocksdb::WriteOptions(), strKey, strValue).ok();
        delete pDb;
        return bOk;
    };
    const auto deleteRaftKeyDirect = [](const fs::path &pathNode, const std::string &strKey) {
        rocksdb::Options options;
        options.create_if_missing = false;
        rocksdb::DB *pDb = nullptr;
        if (!rocksdb::DB::Open(options, (pathNode / "raft").string(), &pDb).ok() ||
            pDb == nullptr) {
            return false;
        }
        const bool bOk = pDb->Delete(rocksdb::WriteOptions(), strKey).ok();
        delete pDb;
        return bOk;
    };
    const auto readCounterNow = []() { return RaftLog::entryReadCounterForTest(); };

    const fs::path pathNode = pathRoot / "inspect-downgrade-o1";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    // MetaState 空库：让 inspect-state 各分项都能跑完（否则 meta_state 报"未完成"，
    // overall=incomplete 会掩盖本用例要断言的 membership 分项）。
    {
        MetaState state(config, "node-1");
        state.open();
        state.close();
    }
    constexpr uint64_t kBigLogEntries = 4000;

    // 现场 1：4000 条业务条目 + 末尾一条"已追加、未提交"的配置条目。
    {
        RaftLog log(config, "node-1");
        log.open();
        check(log.seedConfState({"node-1"}), "降级判据成本：播种成员配置");
        std::vector<LogEntry> vEntries;
        for (uint64_t u64Entry = 1; u64Entry <= kBigLogEntries; ++u64Entry) {
            LogEntry entry;
            entry.m_u64Index = u64Entry;
            entry.m_u64Term = 1;
            entry.m_strPayload = sp::dumpJson({{"op", "put_chunk"}, {"seq", u64Entry}});
            vEntries.push_back(entry);
        }
        check(log.append(vEntries), "降级判据成本：一个批次写入 4000 条日志");
        check(log.maxConfEntryIndex() == 0,
              "降级判据成本：无配置条目时最高索引为 0");
        LogEntry confEntry;
        confEntry.m_u64Index = kBigLogEntries + 1;
        confEntry.m_u64Term = 1;
        confEntry.m_strPayload = makeConfPayload(kBigLogEntries + 1);
        check(log.append({confEntry}), "降级判据成本：追加未提交的配置条目");
        check(log.maxConfEntryIndex() == kBigLogEntries + 1,
              "降级判据成本：最高配置索引 = 追加索引（写路径记录的 O(1) 事实）");
        check(log.setCommitIndex(kBigLogEntries) && log.setLastApplied(kBigLogEntries),
              "降级判据成本：提交/应用边界停在配置条目之前");
    }
    // 重启：索引从 raft/ 元数据读回，只点读水位条目校验任期（O(1)，不扫日志）。
    // 判别性：把 open() 的元数据读取改回扫描 → 下面的读取条目数随日志长度增长。
    {
        RaftLog::resetEntryReadCounterForTest();
        RaftLog log(config, "node-1");
        log.open();
        const uint64_t u64Reads = readCounterNow();
        check(log.maxConfEntryIndex() == kBigLogEntries + 1,
              "降级判据成本：重启后从元数据读回最高配置索引");
        check(u64Reads == 1, "降级判据成本：重启只做一次水位任期点读（读取条目数=" +
                                 std::to_string(u64Reads) + "）");
    }
    {
        RaftLog::resetEntryReadCounterForTest();
        const OfflineInspection inspection = inspectOfflineState(config);
        const uint64_t u64Reads = readCounterNow();
        const sp::Json &jsMembership = inspection.m_jsSections["membership"];
        check(inspection.m_bComplete, "降级判据成本：大日志现场检测完成");
        check(jsMembership.value("downgrade_blocked", false),
              "降级判据成本：大日志 + 未提交配置条目 → blocked=true");
        check(u64Reads == 1, "降级判据成本：诊断只做一次水位任期点读（4001 条日志读取 " +
                                 std::to_string(u64Reads) + " 条；旧实现读 4001 条）");
    }

    // 现场 2：追加冲突（更高任期的同索引条目）截断该配置条目 → 判据必须回到 false。
    // 判别性：截断时忘记从集合里移除索引 → 这里会仍然 blocked=true。
    {
        RaftLog log(config, "node-1");
        log.open();
        LogEntry replacing;
        replacing.m_u64Index = kBigLogEntries + 1;
        replacing.m_u64Term = 2;  // 与既有条目任期不同 → 整段后缀被截断后重写
        replacing.m_strPayload = sp::dumpJson({{"op", "put_chunk"}, {"seq", 1}});
        check(log.append({replacing}), "降级判据成本：追加冲突条目（覆盖未提交配置）");
        check(log.maxConfEntryIndex() == 0,
              "降级判据成本：被截断的配置条目从索引集合移除");
        check(log.setCommitIndex(kBigLogEntries) && log.setLastApplied(kBigLogEntries),
              "降级判据成本：冲突覆盖后边界不变");
    }
    {
        RaftLog::resetEntryReadCounterForTest();
        const OfflineInspection inspection = inspectOfflineState(config);
        const uint64_t u64Reads = readCounterNow();
        check(!inspection.m_jsSections["membership"].value("downgrade_blocked", true),
              "降级判据成本：配置条目被截断后 blocked=false");
        check(u64Reads == 1, "降级判据成本：截断后诊断只做一次水位任期点读（读取 " +
                                 std::to_string(u64Reads) + " 条）");
    }

    // 现场 3：快照压缩越过配置条目 → 索引 <= 快照边界不再阻断（比较的是快照边界，
    // 不是"曾经出现过配置条目"）。
    {
        RaftLog log(config, "node-1");
        log.open();
        LogEntry confEntry;
        confEntry.m_u64Index = kBigLogEntries + 1;
        confEntry.m_u64Term = 2;
        confEntry.m_strPayload = makeConfPayload(kBigLogEntries + 1);
        check(log.append({confEntry}), "降级判据成本：再次追加配置条目");
        check(log.maxConfEntryIndex() == kBigLogEntries + 1,
              "降级判据成本：配置索引回到 4001");
        check(log.saveSnapshot(sp::dumpJson({{"format", 2}, {"data", sp::Json::object()}}),
                               kBigLogEntries + 1, 2),
              "降级判据成本：快照压缩到配置条目索引");
        check(log.snapshotIndex() == kBigLogEntries + 1, "降级判据成本：快照边界已推进");
        check(log.maxConfEntryIndex() == 0,
              "降级判据成本：压缩后配置索引集合被清空");
        check(log.setCommitIndex(kBigLogEntries + 1) &&
                  log.setLastApplied(kBigLogEntries + 1),
              "降级判据成本：安装边界推进到快照");
    }
    {
        RaftLog::resetEntryReadCounterForTest();
        const OfflineInspection inspection = inspectOfflineState(config);
        const uint64_t u64Reads = readCounterNow();
        check(!inspection.m_jsSections["membership"].value("downgrade_blocked", true),
              "降级判据成本：配置条目已被压缩进快照 → blocked=false");
        check(u64Reads == 0, "降级判据成本：水位即快照边界，任期直接取快照任期（读取 " +
                                 std::to_string(u64Reads) + " 条）");
    }

    // 现场 4：别的版本（不维护索引）直接在本库追加了一条配置条目 → 覆盖水位落后于
    // 末条索引，诊断必须只补扫水位之后的那一段就发现它（判别性：跳过补扫 → blocked=false；
    // 用整段扫描 → 读取条目数远大于 1）。
    {
        check(putRaftKeyDirect(pathNode, "log/" + encodeUint64(kBigLogEntries + 2),
                               "1\n" + makeConfPayload(kBigLogEntries + 2)),
              "降级判据成本：模拟别的版本直接追加日志条目");
    }
    {
        RaftLog::resetEntryReadCounterForTest();
        const OfflineInspection inspection = inspectOfflineState(config);
        const uint64_t u64Reads = readCounterNow();
        check(inspection.m_jsSections["membership"].value("downgrade_blocked", false),
              "降级判据成本：未纳入索引的配置条目仍被判定为阻断（不漏判）");
        check(u64Reads == 1, "降级判据成本：任期校验免点读（水位即快照边界），补扫只读"
                                 "水位之后的 1 条（读取 " +
                                 std::to_string(u64Reads) + " 条，不是整段日志）");
    }

    // 现场 5：旧数据目录（没有索引键）——只读诊断在内存里扫描一次，结论仍必须正确。
    // 这是本机制唯一保留的 O(未压缩日志) 路径，由 open() 在写模式启动时一次性补齐。
    {
        check(deleteRaftKeyDirect(pathNode, "conf_entry_indexes"),
              "降级判据成本：模拟本版本之前写入、没有索引键的旧数据目录");
        RaftLog::resetEntryReadCounterForTest();
        const OfflineInspection inspection = inspectOfflineState(config);
        const uint64_t u64Reads = readCounterNow();
        check(inspection.m_jsSections["membership"].value("downgrade_blocked", false),
              "降级判据成本：旧数据目录不漏判（内存补扫后 blocked=true）");
        check(u64Reads == 1, "降级判据成本：旧数据目录补扫未压缩日志（读取 " +
                                 std::to_string(u64Reads) + " 条）");
    }

    // 现场 6：写模式重启补齐索引键后，截断该配置条目即恢复"可降级"，且重新回到 O(1)。
    {
        RaftLog log(config, "node-1");
        log.open();
        check(log.maxConfEntryIndex() == kBigLogEntries + 2,
              "降级判据成本：写模式启动补扫后最高索引正确");
        check(log.truncateFrom(kBigLogEntries + 2),
              "降级判据成本：截断别的版本追加的配置条目");
        check(log.maxConfEntryIndex() == 0,
              "降级判据成本：截断后索引集合为空");
    }
    {
        RaftLog::resetEntryReadCounterForTest();
        const OfflineInspection inspection = inspectOfflineState(config);
        const uint64_t u64Reads = readCounterNow();
        check(!inspection.m_jsSections["membership"].value("downgrade_blocked", true),
              "降级判据成本：截断后恢复可降级（blocked=false）");
        check(u64Reads == 0, "降级判据成本：索引键已补齐且水位即快照边界，诊断回到 O(1)"
                                 "（读取 " +
                                 std::to_string(u64Reads) + " 条）");
    }

    // 现场 7：别的版本在关闭期间从水位之内截断并改写日志，末条索引恰好仍等于水位——
    // 只看"末条是否超过水位"发现不了。打开时的水位任期校验必须让索引作废、退回全量
    // 补扫；判别性：去掉任期校验 → 过期索引被直接信任，4005 的配置条目漏判，
    // blocked=true 断言失败。
    {
        RaftLog log(config, "node-1");
        log.open();
        std::vector<LogEntry> vEntries;
        for (uint64_t u64Entry = kBigLogEntries + 2; u64Entry <= kBigLogEntries + 10;
             ++u64Entry) {
            LogEntry entry;
            entry.m_u64Index = u64Entry;
            entry.m_u64Term = 2;
            entry.m_strPayload = sp::dumpJson({{"op", "put_chunk"}, {"seq", u64Entry}});
            vEntries.push_back(entry);
        }
        check(log.append(vEntries), "降级判据成本：压缩后追加 9 条业务日志");
        check(log.maxConfEntryIndex() == 0, "降级判据成本：新日志不含配置条目");
    }
    {
        // 从 4005 起以新任期改写：末条 4010 保持不变（= 水位），任期由 2 变 3。
        for (uint64_t u64Entry = kBigLogEntries + 5; u64Entry <= kBigLogEntries + 10;
             ++u64Entry) {
            const std::string strPayload =
                u64Entry == kBigLogEntries + 5
                    ? makeConfPayload(u64Entry)
                    : sp::dumpJson({{"op", "put_chunk"}, {"seq", u64Entry}});
            check(putRaftKeyDirect(pathNode, "log/" + encodeUint64(u64Entry),
                                   "3\n" + strPayload),
                  "降级判据成本：模拟别的版本改写水位之内的日志条目");
        }
    }
    {
        RaftLog::resetEntryReadCounterForTest();
        const OfflineInspection inspection = inspectOfflineState(config);
        const uint64_t u64Reads = readCounterNow();
        check(inspection.m_jsSections["membership"].value("downgrade_blocked", false),
              "降级判据成本：水位内被改写的配置条目仍被判定为阻断（任期校验退回全量补扫）");
        check(u64Reads == 10, "降级判据成本：任期不符触发全量补扫（1 次任期点读 + 9 条"
                              "日志，读取 " + std::to_string(u64Reads) + " 条）");
    }
}

// §5.9.3 /：bootstrap-user --admin 生成的管理命令携带 admin 标志，消费后用户为管理员。
void testBootstrapAdminFlagCommand(const fs::path &pathRoot) {
    using namespace sp::engine;
    if (!sp::argon2Available()) {
        std::cout << "SKIP: 未编译 libargon2，跳过 bootstrap --admin 用例\n";
        return;
    }
    const fs::path pathAdmin = pathRoot / "admin-bootstrap-flag";
    fs::remove_all(pathAdmin);
    std::string strProjectId;
    std::string strError;
    check(bootstrapCreateProject(pathAdmin.string(), "首管项目", strProjectId, strError) == 0,
          "bootstrap --admin：建项目入队");
    std::string strUserId;
    std::string strWarning;
    check(bootstrapCreateUser(pathAdmin.string(), "firstadmin", "firstadmin-pass-123",
                              "First Admin", {{strProjectId, true}}, strUserId, strError,
                              std::string(), &strWarning, /*bAdmin=*/true) == 0,
          "bootstrap --admin：建管理员入队");

    sp::Config config = makeEngineConfig(pathAdmin);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "bootstrap --admin：引擎启动");
    waitEngineLeader(engine, "bootstrap --admin");
    (void)drainAdminQueueForTest(engine);
    const auto optUser = metaStateForTest(engine)->getGeneric(MetaState::cfMeta(),
                                                              keyUser(strUserId));
    bool bAdmin = false;
    if (optUser.has_value()) {
        const auto optDecoded = decodeWebUser(*optUser);
        bAdmin = optDecoded.has_value() && optDecoded->m_bAdmin;
    }
    check(bAdmin, "bootstrap --admin：消费后用户为管理员（admin 标志生效）");
    check(metaStateForTest(engine)->getProjectRecord(strProjectId).has_value(),
          "bootstrap --admin：项目已建");
    engine.stop();
}

// 在线信封来源固定为 online——构造侧无法产生 offline_queue（HTTP 不得提交该来源）。
// 判别性：把 makeOnlineAdminEnvelope 的 source 改成可传入的 offline_queue → 断言失败。
void testOnlineEnvelopeSourceFixed() {
    using namespace sp::engine::cmd;
    const AdminEnvelope env = makeOnlineAdminEnvelope("op-1", "user-1", "sess-1", 12345);
    check(env.m_strSource == kAdminSourceOnline,
          "在线信封：source 固定为 online（HTTP 不能提交 offline_queue）");
    check(env.m_strSource != kAdminSourceOfflineQueue,
          "在线信封：来源不是 offline_queue");
    check(env.m_strOperatorUserId == "user-1" && env.m_strSessionDigest == "sess-1",
          "在线信封：操作者与会话摘要来自受信入口入参");
    check(env.m_i64NowMs == 12345, "在线信封：时间戳由受信入口填入");
}

// §10.2：带 pending 依赖的机器可读查询（bootstrap-list-projects/users --json
// --include-pending）。同一停机窗口内，队列里"更早的创建目标"必须可枚举且可被依赖引用，
// 同时**不得**混进"当前有效项目/用户"的默认列表；损坏队列、重复目标、更早的 blocked 条目
// 必须明确失败而不是任意挑一个目标。
// 判别性：把 pending 一并塞进默认列表、或对损坏/重复/blocked 条目"挑一个目标"，下列断言失败。
void testBootstrapListJsonPendingDependencies(const fs::path &pathRoot) {
    using namespace sp::engine;
    // 离线管理信封（与 bootstrap-* 入队时同构）：pending 目标只来自队列里的创建命令。
    auto offlineEnv = [](const std::string &strOpId) {
        cmd::AdminEnvelope env;
        env.m_strAdminOpId = strOpId;
        env.m_strOperatorUserId = "offline-queue";
        env.m_strSource = cmd::kAdminSourceOfflineQueue;
        env.m_i64NowMs = 1000;
        return env;
    };
    // 每个场景：先在一个引擎上施加"已应用"命令（随后停引擎、释放实例锁），再把队列条目
    // 直接写进同一根目录的 Raft 库——不启动引擎就不会被队列消费器提交掉，pending 状态稳定。
    auto seedCase = [&pathRoot](const std::string &strName,
                                const std::vector<std::string> &vApplied,
                                const std::vector<std::string> &vQueued) -> fs::path {
        const fs::path pathCase = pathRoot / strName;
        fs::remove_all(pathCase);
        sp::Config config = makeEngineConfig(pathCase);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1"};
        {
            DistributedEngine engine(config);
            check(engine.start(), "pending 依赖：" + strName + " 引擎启动");
            waitEngineLeader(engine, "pending 依赖 " + strName);
            for (const std::string &strCommand : vApplied) {
                (void)applyCommandForTest(engine, strCommand);
            }
            engine.stop();
        }
        {
            RaftLog log(config, "bootstrap");
            log.open();
            uint64_t u64Seq = 1;
            for (const std::string &strPayload : vQueued) {
                check(log.putAdminQueueEntry(u64Seq++, strPayload),
                      "pending 依赖：写入队列条目");
            }
            log.close();
        }
        return pathCase;
    };

    const std::string strAppliedProject = "applied-project-b7";
    const std::string strPendingProject = "pending-project-b7";
    const std::string strAppliedUser = std::string(32, 'a');
    const std::string strPendingUser = std::string(32, 'b');

    // ① 已应用项目 + 队列中更早的待创建项目：--include-pending 两者都输出且状态区分。
    const fs::path pathOk = seedCase(
        "b7-pending-ok",
        {cmd::encodeCreateProject(strAppliedProject, "已应用项目", offlineEnv("op-a1"))},
        {cmd::encodeCreateProject(strPendingProject, "待建项目", offlineEnv("op-q1"))});
    std::string strOut;
    std::string strError;
    check(bootstrapListProjectsJson(pathOk.string(), /*bIncludePending=*/true, strOut, strError) == 0,
          "pending 依赖：--include-pending 查询成功（" + strError + "）");
    {
        const sp::Json jsProjects =
            sp::parseJsonStrict(strOut, "projects json").value("projects", sp::Json::array());
        bool bSawApplied = false;
        bool bSawPending = false;
        for (const sp::Json &jsEntry : jsProjects) {
            if (jsEntry.value("project_id", std::string()) == strAppliedProject) {
                // 已应用目标显式带 queue_seq=null（不是缺字段）：用 null 判定，避免
                // 把"没有序号"与"序号 0"混为一谈。
                bSawApplied = jsEntry.value("state", std::string()) == "applied" &&
                              jsEntry.contains("queue_seq") && jsEntry["queue_seq"].is_null();
            }
            if (jsEntry.value("project_id", std::string()) == strPendingProject) {
                bSawPending = jsEntry.value("state", std::string()) == "pending" &&
                              jsEntry.value("name", std::string()) == "待建项目" &&
                              jsEntry.value("queue_seq", 0) == 1;
            }
        }
        check(bSawApplied, "pending 依赖：已应用项目以 state=applied 输出且无队列序号");
        check(bSawPending, "pending 依赖：队列中的待创建项目以 state=pending + queue_seq 输出");
        // 不暴露命令载荷：输出里不得出现操作者/去重键/口令哈希等命令字段。
        check(strOut.find("offline-queue") == std::string::npos &&
                  strOut.find("op-q1") == std::string::npos &&
                  strOut.find("password_hash") == std::string::npos,
              "pending 依赖：查询输出不暴露命令载荷与凭据");
    }
    // ② 默认查询（不带 --include-pending）不得混入 pending。
    check(bootstrapListProjectsJson(pathOk.string(), /*bIncludePending=*/false, strOut, strError) == 0,
          "pending 依赖：默认查询成功");
    check(strOut.find(strPendingProject) == std::string::npos,
          "pending 依赖：默认查询不混入待创建项目");
    check(bootstrapListProjects(pathOk.string(), strOut, strError) == 0 &&
              strOut.find(strPendingProject) == std::string::npos,
          "pending 依赖：人类可读默认列表同样不含 pending");

    // ③ 待创建用户：与已应用用户一起按序输出。
    const fs::path pathUsers = seedCase(
        "b7-pending-users",
        {cmd::encodeCreateWebUser(strAppliedUser, "applied-user", "applied-user", "hash-a",
                                  "Applied", 1000)},
        {cmd::encodeCreateWebUserAdmin(strPendingUser, "pending-user", "pending-user", "hash-b",
                                       "Pending", false, 1000, offlineEnv("op-q2"))});
    check(bootstrapListUsersJson(pathUsers.string(), true, strOut, strError) == 0,
          "pending 依赖：用户查询（--include-pending）成功（" + strError + "）");
    {
        const sp::Json jsUsers =
            sp::parseJsonStrict(strOut, "users json").value("users", sp::Json::array());
        bool bSawApplied = false;
        bool bSawPending = false;
        for (const sp::Json &jsEntry : jsUsers) {
            if (jsEntry.value("user_id", std::string()) == strAppliedUser) {
                bSawApplied = jsEntry.value("state", std::string()) == "applied" &&
                              jsEntry.contains("queue_seq") && jsEntry["queue_seq"].is_null();
            }
            if (jsEntry.value("user_id", std::string()) == strPendingUser) {
                bSawPending = jsEntry.value("state", std::string()) == "pending" &&
                              jsEntry.value("name_normalized", std::string()) == "pending-user" &&
                              jsEntry.value("queue_seq", 0) == 1;
            }
        }
        check(bSawApplied && bSawPending,
              "pending 依赖：用户查询按序输出已应用与待创建（state 区分、规范化名可见）");
        check(strOut.find("hash-b") == std::string::npos,
              "pending 依赖：用户查询不暴露口令哈希");
    }

    // ④ 损坏队列条目 → 明确失败，不推断目标。
    const fs::path pathCorrupt = seedCase("b7-pending-corrupt", {}, {"not-a-json-at-all"});
    check(bootstrapListProjectsJson(pathCorrupt.string(), true, strOut, strError) != 0 &&
              strError.find("损坏") != std::string::npos,
          "pending 依赖：损坏队列条目 → 明确失败（" + strError + "）");

    // ⑤ 重复的待创建目标 → 明确失败（依赖目标不唯一）。
    const fs::path pathDup = seedCase(
        "b7-pending-dup", {},
        {cmd::encodeCreateProject("dup-project-b7", "重复甲", offlineEnv("op-d1")),
         cmd::encodeCreateProject("dup-project-b7", "重复乙", offlineEnv("op-d2"))});
    check(bootstrapListProjectsJson(pathDup.string(), true, strOut, strError) != 0 &&
              strError.find("重复") != std::string::npos,
          "pending 依赖：重复待创建项目 → 明确失败（" + strError + "）");

    // ⑥ 更早的 blocked 条目 → 明确失败（后续依赖命令不会生效，必须先处置）。
    const fs::path pathBlocked = seedCase(
        "b7-pending-blocked", {},
        {R"({"op":"create_project","project_id":"blocked-b7","project_name":"x","blocked":true})"});
    check(bootstrapListProjectsJson(pathBlocked.string(), true, strOut, strError) != 0 &&
              strError.find("blocked") != std::string::npos,
          "pending 依赖：更早的 blocked 条目 → 明确失败（" + strError + "）");

    // ⑦ 待创建用户与已应用用户同名 → 明确失败（该创建命令必然被 apply 判 username_exists）。
    const fs::path pathSameName = seedCase(
        "b7-pending-samename",
        {cmd::encodeCreateWebUser(strAppliedUser, "same-name", "same-name", "hash-a", "Same",
                                  1000)},
        {cmd::encodeCreateWebUserAdmin(strPendingUser, "same-name", "same-name", "hash-b", "Same",
                                       false, 1000, offlineEnv("op-q3"))});
    check(bootstrapListUsersJson(pathSameName.string(), true, strOut, strError) != 0 &&
              strError.find("同名") != std::string::npos,
          "pending 依赖：待创建用户与已应用用户同名 → 明确失败（" + strError + "）");
}

void testTopologyAndResumableRepair(const fs::path &pathRoot) {
    using namespace sp::engine;
    const auto pathScene = pathRoot / "topology-repair-v2";
    fs::remove_all(pathScene);
    auto config = makeEngineConfig(pathScene);
    // 新语义要求引擎知道自己是谁：ready() 用投票身份门控（isVoter）、placement 迁移的
    // 逐节点退休授权用 rest 里的 remaining 与本节点比对。makeEngineConfig 只设了根目录，
    // 节点 ID 默认空串会让这两处判定永远为假（表现为"选举后不就绪"与"退休授权恒拒绝"）。
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    int nFactories = 0;
    EngineComponents components = manualMetricsComponentsForTest();
    components.m_fnPlacement = [&] { ++nFactories; return std::make_unique<Placement>(); };
    DistributedEngine engine(config, std::move(components));
    check(engine.start(), "拓扑：注入协作对象的引擎启动");
    waitEngineLeader(engine, "拓扑");
    check(nFactories == 1, "拓扑：构造注入的工厂被实际调用");
    auto *pMeta = metaStateForTest(engine);
    ChunkRecord chunk;
    const std::string strChunkData(1024, 'r');
    chunk.m_strChunkId = sp::sha256Hex(strChunkData);
    chunk.m_strSha256 = chunk.m_strChunkId;
    chunk.m_u64Length = 1024;
    chunk.m_u64Generation = 7;
    chunk.m_vReplicaNodes = {"node-1", "node-2", "node-3"};
    check(pMeta->putChunk(chunk), "修复：预置三副本记录");
    check(chunkStoreForTest(engine)->overwriteChunk(chunk.m_strChunkId, chunk.m_strChunkId,
        strChunkData.data(), strChunkData.size(), 7).m_bOk, "迁移：预置旧节点文件");
    const auto apply = [&](sp::Json js, uint64_t u64Index = 0) {
        const auto strCommand = sp::dumpJson(cmd::withCommandVersion(std::move(js)));
        return sp::parseJsonStrict(u64Index == 0 ? applyCommandForTest(engine, strCommand)
                                               : applyCommandForTest(engine, strCommand, u64Index));
    };
    const std::string strTask = "repair/" + chunk.m_strChunkId + "/7/node-1";
    const sp::Json jsClaim = {{"op", "claim_repair_task_v2"}, {"task_id", strTask},
        {"node_id", "node-1"}, {"source_node", "node-2"}, {"chunk_id", chunk.m_strChunkId},
        {"generation", 7}, {"pg_id", 0}, {"now_ms", 1000000}};
    const auto first = apply(jsClaim, 100001).at("response");
    const auto replay = apply(jsClaim, 100001).at("response");
    check(first.at("lease_epoch") == replay.at("lease_epoch"), "修复：相同日志重放不递增代次");
    std::string strMembershipError;
    check(!engine.changeMembership({"node-1"}, {"old-learner"}, strMembershipError).has_value() &&
        strMembershipError == "cluster_version_too_old", "拓扑：应用新协议后拒绝未上报版本的learner准入");
    auto jsProgress = sp::Json{{"op", "report_repair_task_v2"}, {"task_id", strTask},
        {"node_id", "node-1"}, {"lease_epoch", first.at("lease_epoch")},
        {"completed_bytes", 512}, {"progress_only", true}, {"now_ms", 1000001}};
    check(apply(jsProgress).at("response").value("recorded", false), "修复：分段持久检查点被接纳");
    const auto next = apply(jsClaim).at("response");
    check(next.value("completed_bytes", 0ULL) == 512, "修复：重领保留已确认检查点");
    check(!apply(jsProgress).at("response").value("recorded", true), "修复：同节点旧进程回报被代次隔离");
    auto jsOther = jsClaim;
    jsOther["task_id"] = "repair/" + chunk.m_strChunkId + "/7/node-3";
    jsOther["node_id"] = "node-3";
    const auto other = apply(jsOther).at("response");
    check(other.value("accepted", false), "修复：同块第二个坏副本拥有独立任务");
    const sp::Json jsComplete = {{"op", "report_repair_task_v2"}, {"task_id", jsOther.at("task_id")},
        {"node_id", "node-3"}, {"lease_epoch", other.at("lease_epoch")},
        {"completed_bytes", 1024}, {"success", true}, {"now_ms", 1000002}};
    check(apply(jsComplete).at("response").value("recorded", false), "修复：整块完成可持久回报");
    check(apply(jsComplete).at("response").value("recorded", false), "修复：完成响应丢失后重复回报幂等");
    cmd::AdminEnvelope env;
    env.m_strAdminOpId = "topology-cancel";
    env.m_strSource = cmd::kAdminSourceOfflineQueue;
    env.m_i64NowMs = 2000000;
    auto jsCancel = cmd::withAdminEnvelopeVersion({{"op", "repair_control"}, {"task_id", strTask},
        {"action", "cancel"}, {"expected_state", "RUNNING"}}, env, 5);
    check(apply(jsCancel).value("ok", false), "修复：过期 RUNNING 可由运维取消");
    check(!apply(jsClaim).at("response").value("accepted", true), "修复：取消任务不再自动领取");
    env.m_strAdminOpId = "topology-retry";
    check(apply(cmd::withAdminEnvelopeVersion({{"op", "repair_control"}, {"task_id", strTask},
        {"action", "retry"}, {"expected_state", "CANCELLED"}}, env, 5)).value("ok", false),
        "修复：人工重试恢复待领取");
    env.m_strAdminOpId = "placement-first";
    const auto jsBegin = cmd::withAdminEnvelopeVersion({{"op", "placement_begin"}, {"expected_epoch", 0},
        {"nodes", {"node-1", "node-2", "node-3"}},
        {"target_nodes", {"node-2", "node-3", "node-4"}}}, env, 5);
    check(apply(jsBegin).at("response").value("epoch", 0ULL) == 1, "迁移：代次单调推进");
    check(apply(jsBegin).at("response").value("epoch", 0ULL) == 1, "迁移：管理重放命中相同结果");
    auto jsConflict = jsBegin;
    jsConflict["target_nodes"] = {"node-1", "node-2", "node-4"};
    check(apply(jsConflict).value("code", "") == "idempotency_conflict", "迁移：同操作 ID 异载荷拒绝");
    check(apply({{"op", "placement_advance"}, {"epoch", 1}, {"expected_cursor", ""},
        {"cursor", ""}, {"updates", sp::Json::array()}, {"done", true}}).value("code", "") == "placement_conflict",
        "迁移：未扫描既有块不得声明完成");
    const auto rejected = sp::parseJsonStrict(applyCommandForTest(engine, cmd::encodePutChunk(chunk)));
    check(rejected.value("code", "") == "reservation_stale", "迁移：在途旧代次写入被 fencing");
    NodeRpcBackend &backend = engine;
    check(backend.onRetirePlacementReplica(chunk.m_strChunkId, 7, 1) != ReplicaDeleteStatus::kDeleted,
          "迁移：复制切换前没有退休授权");
    const std::string strKey = keyChunk(chunk.m_strChunkId);
    const auto strBefore = pMeta->getGeneric("chunks", strKey).value();
    auto jsAfter = sp::parseJsonStrict(strBefore);
    Placement target;
    target.setNodes({"node-2", "node-3", "node-4"});
    jsAfter["replica_nodes"] = target.groupForPg(0).m_vReplicaNodes;
    jsAfter["placement_epoch"] = 1;
    check(apply({{"op", "placement_advance"}, {"epoch", 1}, {"expected_cursor", ""},
        {"cursor", strKey}, {"updates", {{{"key", strKey}, {"before", strBefore},
        {"after", sp::dumpJson(jsAfter)}}}}, {"done", true}}).at("response").value("state", "") == "RETIRING",
        "迁移：权威三副本切换后进入退休阶段");
    check(!apply({{"op", "placement_retire_complete"}, {"epoch", 1}}).value("ok", true),
          "迁移：旧副本未确认不能完成");
    check(backend.onRetirePlacementReplica(chunk.m_strChunkId, 7, 2) != ReplicaDeleteStatus::kDeleted &&
        chunkStoreForTest(engine)->hasChunk(chunk.m_strChunkId), "迁移：迟到或错误代次不能删除文件");
    auto jsCurrent = jsAfter;
    jsCurrent["replica_nodes"] = {"node-1", "node-2", "node-3"};
    check(pMeta->applyBatch({{"chunks", strKey, sp::dumpJson(jsCurrent), false}}),
          "迁移：构造授权仍存在而本节点重新成为当前副本的现场");
    check(backend.onRetirePlacementReplica(chunk.m_strChunkId, 7, 1) != ReplicaDeleteStatus::kDeleted &&
        chunkStoreForTest(engine)->hasChunk(chunk.m_strChunkId), "迁移：退休授权不能删除当前权威副本");
    check(pMeta->applyBatch({{"chunks", strKey, sp::dumpJson(jsAfter), false}}),
          "迁移：恢复已切换的权威副本集合");
    const fs::path pathChunk = chunkStoreForTest(engine)->chunkPath(chunk.m_strChunkId);
    const fs::path pathTag = pathChunk.string() + ".gen";
    check(fs::remove(pathTag),
          "迁移：构造文件仍在而代际标记缺失的现场");
    check(backend.onRetirePlacementReplica(chunk.m_strChunkId, 7, 1) != ReplicaDeleteStatus::kDeleted &&
        chunkStoreForTest(engine)->hasChunk(chunk.m_strChunkId), "迁移：无代际标记的文件不能删除或确认");
    // 这些文件现场模拟崩溃或迟到旧进程，不能经写入口构造：当前非副本节点已被写闸门拒绝。
    sp::durableWriteFile(pathTag, "7");
    auto jsNewRecord = jsAfter;
    jsNewRecord["generation"] = 8;
    check(pMeta->applyBatch({{"chunks", strKey, sp::dumpJson(jsNewRecord), false}}),
          "迁移：构造 committed 记录已更新而文件标记仍旧的现场");
    check(backend.onRetirePlacementReplica(chunk.m_strChunkId, 7, 1) != ReplicaDeleteStatus::kDeleted &&
        chunkStoreForTest(engine)->hasChunk(chunk.m_strChunkId), "迁移：记录与旧文件代际冲突须重试");
    check(pMeta->applyBatch({{"chunks", strKey, sp::dumpJson(jsAfter), false}}),
          "迁移：恢复旧代际 committed 记录");
    check(backend.onRetirePlacementReplica(chunk.m_strChunkId, 7, 1) == ReplicaDeleteStatus::kDeleted &&
        !chunkStoreForTest(engine)->hasChunk(chunk.m_strChunkId), "迁移：授权旧副本移入 trash");
    check(backend.onRetirePlacementReplica(chunk.m_strChunkId, 7, 1) == ReplicaDeleteStatus::kDeleted &&
        !chunkStoreForTest(engine)->hasChunk(chunk.m_strChunkId), "迁移：重复退休可确认旧在线文件已不存在");
    sp::durableWriteFile(pathChunk, strChunkData);
    sp::durableWriteFile(pathTag, "8");
    check(backend.onRetirePlacementReplica(chunk.m_strChunkId, 7, 1) == ReplicaDeleteStatus::kDeleted &&
        chunkStoreForTest(engine)->hasChunk(chunk.m_strChunkId), "迁移：保留新代际文件并确认旧副本已退休");
    const std::string strRetireKey = "retire/1/" + chunk.m_strChunkId;
    check(apply({{"op", "placement_retire_ack"}, {"epoch", 1}, {"key", strRetireKey},
        {"before", pMeta->getGeneric("placement", strRetireKey).value()}, {"nodes", {"node-1"}}}).value("ok", false),
        "迁移：持久确认退休并清理空任务");
    check(apply({{"op", "placement_retire_complete"}, {"epoch", 1}}).at("response").value("state", "") == "COMPLETE",
          "迁移：所有退休授权确认后才完成");
    check(backend.onRetirePlacementReplica(chunk.m_strChunkId, 7, 1) != ReplicaDeleteStatus::kDeleted,
          "迁移：完成后旧退休授权不再有效");
    const auto strSnapshot = pMeta->snapshotJson();
    engine.stop();
    MetaState restored(makeEngineConfig(pathRoot / "topology-restored"), "node-1");
    restored.open();
    check(restored.restoreSnapshotJson(strSnapshot), "拓扑：快照可恢复");
    check(restored.getGeneric("placement", "state/placement_v1").has_value(), "拓扑：快照包含迁移进度");
    check(restored.maxCommandVersion() >= 5,
          "拓扑：快照保留后续成员准入所需的协议下界");
    check(restored.getGeneric("tasks", keyTask(strTask)).has_value(), "拓扑：快照包含检查点任务");
    restored.close();
}

void testAutoPlacementApply(const fs::path &pathRoot) {
    using namespace sp::engine;
    const auto fnApply = [](DistributedEngine &engine, const sp::Json &js,
                            uint64_t u64Index = 0) {
        const std::string strCommand = sp::dumpJson(cmd::withCommandVersion(js));
        const std::string strResult = u64Index == 0
                                          ? applyCommandForTest(engine, strCommand)
                                          : applyCommandForTest(engine, strCommand, u64Index);
        return sp::parseJsonStrict(strResult, "auto placement apply");
    };
    const auto fnBegin = []() {
        return sp::Json{{"op", cmd::kPlacementAutoBegin},
                        {"expected_epoch", 0ULL},
                        {"conf_index", 0ULL},
                        {"plan_seq", 1ULL},
                        {"leader_term", 1ULL},
                        {"leader_epoch", 1ULL},
                        {"attempt_id", "auto-0-1-deadbeef"},
                        {"nodes", {"src-1", "src-2", "src-3"}},
                        {"target_nodes", {"node-1", "node-2", "node-3"}},
                        {"sample_digest", std::string(64, 'd')},
                        {"budget_bytes_per_sec", 1000ULL},
                        {"effective_bandwidth_bytes_per_sec", 300ULL}};
    };

    // ---- begin -> PLANNING，手动 begin / 成员变更 / 块登记全部被暂停 ----
    fs::remove_all(pathRoot / "auto-placement-apply");
    sp::Config config = makeEngineConfig(pathRoot / "auto-placement-apply");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "自动放置：引擎启动");
    waitEngineLeader(engine, "自动放置");

    const std::string strBegin = sp::dumpJson(cmd::withCommandVersion(fnBegin()));
    const auto jsBegin = sp::parseJsonStrict(
        applyCommandForTest(engine, strBegin, 1000), "auto begin");
    check(jsBegin.value("ok", false), "自动放置：begin 提交成功");
    const sp::Json jsPlanning = jsBegin.at("response");
    check(jsPlanning.value("state", "") == "PLANNING", "自动放置：begin 进入 PLANNING");
    check(jsPlanning.value("epoch", ~0ULL) == 0ULL, "自动放置：begin 不推进 epoch");
    check(jsPlanning.value("auto", false), "自动放置：持久化自动标记");
    check(jsPlanning.at("prior_state").value("state", "") == "IDLE",
          "自动放置：持久化 prior 状态");
    check(jsPlanning.at("nodes") ==
              sp::Json::array({"src-1", "src-2", "src-3"}) &&
              jsPlanning.at("prior_state").at("nodes") == jsPlanning.at("nodes"),
          "自动放置：源节点取自命令，不写入本机 CLUSTER_NODES 默认值");
    check(jsPlanning.value("cursor", std::string("sentinel")) == "",
          "自动放置：规划不继承旧游标");
    const auto jsReplayBegin =
        sp::parseJsonStrict(applyCommandForTest(engine, strBegin, 1000), "auto begin replay");
    check(jsReplayBegin.at("response") == jsBegin.at("response"),
          "自动放置：同索引 begin 重放返回同一持久状态");

    // 手动 begin 在 PLANNING 必须拒绝（状态机串行化）。
    cmd::AdminEnvelope env;
    env.m_strAdminOpId = "manual-during-auto";
    env.m_strSource = cmd::kAdminSourceOfflineQueue;
    env.m_i64NowMs = 2000000;
    const auto jsManual = fnApply(engine, cmd::withAdminEnvelopeVersion(
        {{"op", "placement_begin"},
         {"expected_epoch", 0},
         {"nodes", {"node-1", "node-2", "node-3"}},
         {"target_nodes", {"node-2", "node-3", "node-4"}}},
        env, 5));
    check(jsManual.value("code", "") == "placement_conflict",
          "自动放置：PLANNING 期间手动 begin 被拒");
    // 成员变更同样拒绝（engine_rpc_backend 已要求 IDLE/COMPLETE）。
    std::string strMembershipError;
    const auto optMembership = engine.changeMembership({"node-1"}, {}, strMembershipError);
    check(!optMembership.has_value() && strMembershipError == "placement_migration_active",
          "自动放置：PLANNING 期间成员变更被拒");

    // 块登记在 apply 侧被权威写暂停挡住（applyCommandForTest 绕过 preflight）。
    ChunkRecord chunk;
    chunk.m_strChunkId = std::string(64, 'a');
    chunk.m_u64Length = 4096;
    chunk.m_strSha256 = chunk.m_strChunkId;
    chunk.m_u32PgId = 7;
    chunk.m_vReplicaNodes = {"node-1", "node-2", "node-3"};
    const auto jsChunkRejected = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodePutChunk(chunk)), "auto planning put_chunk");
    check(jsChunkRejected.value("code", "") == "reservation_stale",
          "自动放置：PLANNING 期间 put_chunk apply 被拒");
    // 错误身份（attempt / epoch / conf / 目标）一律不能进入 RUNNING。
    auto jsStart = sp::Json{{"op", cmd::kPlacementAutoStart},
                            {"attempt_id", "auto-0-1-deadbeef"},
                            {"expected_epoch", 0ULL},
                            {"conf_index", 0ULL},
                            {"plan_seq", 1ULL},
                            {"leader_term", 1ULL},
                            {"leader_epoch", 1ULL},
                            {"target_nodes", {"node-1", "node-2", "node-3"}},
                            {"post_sample_digest", std::string(64, 'e')},
                            {"effective_bandwidth_bytes_per_sec", 300ULL},
                            {"transition", "start"}};
    auto jsBad = jsStart;
    jsBad["attempt_id"] = "wrong-attempt";
    check(fnApply(engine, jsBad).value("code", "") == "placement_conflict",
          "自动放置：错误 attempt 的 start 被拒");
    jsBad = jsStart;
    jsBad["expected_epoch"] = 9ULL;
    check(fnApply(engine, jsBad).value("code", "") == "placement_conflict",
          "自动放置：错误 epoch 的 start 被拒");
    jsBad = jsStart;
    jsBad["conf_index"] = 1ULL;
    check(fnApply(engine, jsBad).value("code", "") == "placement_conflict",
          "自动放置：错误 conf index 的 start 被拒");
    jsBad = jsStart;
    jsBad["plan_seq"] = 2ULL;
    check(fnApply(engine, jsBad).value("code", "") == "placement_conflict",
          "自动放置：错误 plan_seq 的 start 被拒");
    jsBad = jsStart;
    jsBad["post_sample_digest"] = std::string(64, 'x');
    check(fnApply(engine, jsBad).value("code", "") == "placement_conflict",
          "自动放置：非法 post 样本摘要的 start 被拒");
    jsBad = jsStart;
    jsBad["target_nodes"] = {"node-1", "node-2", "node-4"};
    check(fnApply(engine, jsBad).value("code", "") == "placement_conflict",
          "自动放置：目标集合改变的 start 被拒");
    jsBad = jsStart;
    jsBad["effective_bandwidth_bytes_per_sec"] = 999ULL;
    check(fnApply(engine, jsBad).value("code", "") == "placement_conflict",
          "自动放置：规划中途改变生效带宽被拒");
    const std::string strStart = sp::dumpJson(cmd::withCommandVersion(jsStart));
    const auto jsRunningRaw =
        sp::parseJsonStrict(applyCommandForTest(engine, strStart, 1001), "auto start");
    check(jsRunningRaw.value("ok", false), "自动放置：合法 start 提交成功");
    const sp::Json jsRunning = jsRunningRaw.at("response");
    check(jsRunning.value("state", "") == "RUNNING", "自动放置：start 进入 RUNNING");
    check(jsRunning.value("epoch", 0ULL) == 1ULL, "自动放置：start 推进 epoch");
    check(jsRunning.value("auto", false), "自动放置：RUNNING 保留自动标记");
    check(jsRunning.value("auto_effective_bandwidth_bytes_per_sec", 0ULL) == 300ULL,
          "自动放置：start 持久化生效带宽");
    const auto jsReplayStart =
        sp::parseJsonStrict(applyCommandForTest(engine, strStart, 1001), "auto start replay");
    check(jsReplayStart.at("response") == jsRunning,
          "自动放置：同索引 start 重放返回同一持久状态");
    const auto jsChunkAgain = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodePutChunk(chunk)), "auto running put_chunk");
    check(jsChunkAgain.value("code", "") == "reservation_stale",
          "自动放置：RUNNING 期间块登记仍被拒（既有语义）");
    // 旧 cv43 的二进制不能提交 cv44：下调本节点自报版本后，提交侧门控必须先拒绝。
    setCommandVersionReportForTest(engine, 43);
    const auto optRejected = commitForTest(engine, sp::dumpJson(cmd::withCommandVersion(fnBegin())));
    check(optRejected.has_value() &&
              sp::parseJsonStrict(*optRejected).value("code", "") ==
                  "cluster_version_too_old",
          "自动放置：仅支持 cv43 的成员不能提交 cv44");
    setCommandVersionReportForTest(engine, 0);
    engine.stop();
    // ---- abort：恢复 prior IDLE 与活动节点，不推进 epoch ----
    fs::remove_all(pathRoot / "auto-placement-abort");
    sp::Config configAbort = makeEngineConfig(pathRoot / "auto-placement-abort");
    configAbort.m_strNodeId = "node-1";
    configAbort.m_vClusterNodes = {"node-1"};
    DistributedEngine engineAbort(configAbort);
    check(engineAbort.start(), "自动放置 abort：引擎启动");
    waitEngineLeader(engineAbort, "自动放置 abort");
    const auto jsAbortBegin = sp::parseJsonStrict(
        applyCommandForTest(engineAbort,
                            sp::dumpJson(cmd::withCommandVersion(fnBegin())), 2000),
        "auto abort begin");
    check(jsAbortBegin.value("ok", false), "自动放置 abort：begin 成功");
    const sp::Json jsPrior = jsAbortBegin.at("response").at("prior_state");
    const auto jsAbort = fnApply(engineAbort,
        {{"op", cmd::kPlacementAutoAbort},
         {"attempt_id", "auto-0-1-deadbeef"},
         {"expected_epoch", 0ULL},
         {"conf_index", 0ULL},
         {"plan_seq", 1ULL},
         {"leader_term", 1ULL},
         {"leader_epoch", 1ULL},
         {"reason", "test_abort"}},
        2001);
    check(jsAbort.value("ok", false), "自动放置 abort：abort 成功");
    const sp::Json jsAborted = jsAbort.at("response");
    check(jsAborted.value("state", "") == "IDLE", "自动放置 abort：恢复 prior IDLE");
    check(jsAborted.value("epoch", 0ULL) == 0ULL, "自动放置 abort：epoch 不变");
    check(!jsAborted.value("auto", false), "自动放置 abort：清除自动标记");
    check(jsAborted.at("nodes") == jsPrior.at("nodes"),
          "自动放置 abort：活动节点原样保留");
    // 迟到重复 begin：abort 已把 plan_seq=1 持久化为围栏，不能用同一序列重开。
    const auto jsDelayedBegin = fnApply(engineAbort, fnBegin(), 2002);
    check(jsDelayedBegin.value("code", "") == "placement_conflict",
          "自动放置 abort：迟到重复 begin 被 plan_seq 围栏拒绝");
    // 零生效带宽（预算<4 派生）与超过 30% 预算的生效带宽都必须在 apply 拒绝。
    auto jsBadPolicy = fnBegin();
    jsBadPolicy["plan_seq"] = 2ULL;
    jsBadPolicy["budget_bytes_per_sec"] = 3ULL;
    jsBadPolicy["effective_bandwidth_bytes_per_sec"] = 0ULL;
    check(fnApply(engineAbort, jsBadPolicy, 2003).value("code", "") == "invalid_argument",
          "自动放置：零生效带宽 begin 被拒（不得退化为不限速）");
    jsBadPolicy = fnBegin();
    jsBadPolicy["plan_seq"] = 2ULL;
    jsBadPolicy["effective_bandwidth_bytes_per_sec"] = 301ULL;
    check(fnApply(engineAbort, jsBadPolicy, 2004).value("code", "") == "invalid_argument",
          "自动放置：生效带宽超过 30% 预算被拒");
    jsBadPolicy = fnBegin();
    jsBadPolicy["plan_seq"] = 2ULL;
    jsBadPolicy["sample_digest"] = "not-a-sha256";
    check(fnApply(engineAbort, jsBadPolicy, 2005).value("code", "") == "invalid_argument",
          "自动放置：非法样本摘要被拒");
    auto jsDriftBegin = fnBegin();
    jsDriftBegin["plan_seq"] = 2ULL;
    jsDriftBegin["nodes"] = sp::Json::array({"other-1", "other-2", "other-3"});
    check(fnApply(engineAbort, jsDriftBegin, 2006).value("code", "") == "placement_conflict",
          "自动放置：epoch>0 持久化源节点改变被拒");
    auto jsSecondBegin = fnBegin();
    jsSecondBegin["plan_seq"] = 2ULL;
    check(fnApply(engineAbort, jsSecondBegin, 2007).value("ok", false),
          "自动放置：abort 后新 plan_seq 可正常 begin");
    engineAbort.stop();
    // ---- 同一 begin 命令在本地默认节点不同的两个新库上必须得到同一持久化状态 ----
    fs::remove_all(pathRoot / "auto-placement-replay-a");
    fs::remove_all(pathRoot / "auto-placement-replay-b");
    sp::Config configReplayA = makeEngineConfig(pathRoot / "auto-placement-replay-a");
    configReplayA.m_strNodeId = "local-a-1";
    configReplayA.m_vClusterNodes = {"local-a-1"};
    DistributedEngine engineReplayA(configReplayA);
    check(engineReplayA.start(), "自动放置 replay-a：引擎启动");
    waitEngineLeader(engineReplayA, "自动放置 replay-a");
    const auto jsReplayA = sp::parseJsonStrict(
        applyCommandForTest(engineReplayA, strBegin, 5000), "replay-a begin");
    check(jsReplayA.value("ok", false) &&
              jsReplayA.at("response").at("nodes") ==
                  sp::Json::array({"src-1", "src-2", "src-3"}),
          "自动放置 replay-a：源节点来自命令而非本地默认");
    engineReplayA.stop();
    sp::Config configReplayB = makeEngineConfig(pathRoot / "auto-placement-replay-b");
    configReplayB.m_strNodeId = "local-b-1";
    configReplayB.m_vClusterNodes = {"local-b-1"};
    DistributedEngine engineReplayB(configReplayB);
    check(engineReplayB.start(), "自动放置 replay-b：引擎启动");
    waitEngineLeader(engineReplayB, "自动放置 replay-b");
    const auto jsReplayB = sp::parseJsonStrict(
        applyCommandForTest(engineReplayB, strBegin, 5000), "replay-b begin");
    check(jsReplayB.at("response") == jsReplayA.at("response"),
          "自动放置：不同本地默认值的副本重放同一命令得到同一状态");
    engineReplayB.stop();
    // ---- FailNextBatch：原子无状态/水位更新，可安全重试 ----
    fs::remove_all(pathRoot / "auto-placement-failbatch");
    sp::Config configFail = makeEngineConfig(pathRoot / "auto-placement-failbatch");
    configFail.m_strNodeId = "node-1";
    configFail.m_vClusterNodes = {"node-1"};
    DistributedEngine engineFail(configFail);
    check(engineFail.start(), "自动放置 FailNextBatch：引擎启动");
    waitEngineLeader(engineFail, "自动放置 FailNextBatch");
    const uint64_t u64WatermarkBefore = metaStateForTest(engineFail)->maxCommandVersion();
    metaStateForTest(engineFail)->failNextBatchForTest();
    const auto jsBeginFailed =
        sp::parseJsonStrict(applyCommandForTest(engineFail, strBegin, 3000),
                            "auto begin failed");
    check(!jsBeginFailed.value("ok", true), "自动放置：begin 落盘失败返回失败");
    check(metaStateForTest(engineFail)->maxCommandVersion() == u64WatermarkBefore,
          "自动放置：begin 失败不推进命令版本水位");
    const auto jsBeginRetry =
        sp::parseJsonStrict(applyCommandForTest(engineFail, strBegin, 3002),
                            "auto begin retry");
    check(jsBeginRetry.value("ok", false) &&
              jsBeginRetry.at("response").value("state", "") == "PLANNING",
          "自动放置：begin 失败后可安全重试");
    // append 前守卫：命令里的 term/leader_epoch/conf 必须与 Raft 锁内实际值一致。
    uint64_t u64OriginTerm = 0;
    uint64_t u64OriginLeaderEpoch = 0;
    uint64_t u64OriginConf = 0;
    std::vector<std::string> vOriginVoters;
    std::string strOriginReason;
    check(captureAutoPlacementOriginForTest(engineFail, u64OriginTerm,
                                            u64OriginLeaderEpoch, u64OriginConf,
                                            vOriginVoters, strOriginReason),
          "自动放置守卫：可捕获当前 Leader 的 Raft 起始身份");
    auto jsGuardStart = jsStart;
    jsGuardStart["leader_term"] = u64OriginTerm;
    jsGuardStart["leader_epoch"] = u64OriginLeaderEpoch;
    jsGuardStart["conf_index"] = u64OriginConf;
    check(placementAutoTransitionAllowedForTest(engineFail, jsGuardStart, strOriginReason),
          "自动放置守卫：term/epoch/conf 一致时 start 通过");
    jsGuardStart["leader_term"] = u64OriginTerm + 1;
    check(!placementAutoTransitionAllowedForTest(engineFail, jsGuardStart, strOriginReason) &&
              strOriginReason == "leadership_changed",
          "自动放置守卫：term 改变时拒绝 stale start");
    jsGuardStart = jsStart;
    jsGuardStart["leader_term"] = u64OriginTerm;
    jsGuardStart["leader_epoch"] = u64OriginLeaderEpoch;
    jsGuardStart["conf_index"] = u64OriginConf + 1;
    check(!placementAutoTransitionAllowedForTest(engineFail, jsGuardStart, strOriginReason) &&
              strOriginReason == "membership_conf_changed",
          "自动放置守卫：committed conf 改变时拒绝 stale start");
    // start 失败。
    const uint64_t u64WatermarkBeforeStart = metaStateForTest(engineFail)->maxCommandVersion();
    metaStateForTest(engineFail)->failNextBatchForTest();
    const auto jsStartFailed =
        sp::parseJsonStrict(applyCommandForTest(
                                engineFail,
                                sp::dumpJson(cmd::withCommandVersion(jsStart)), 3003),
                            "auto start failed");
    check(!jsStartFailed.value("ok", true), "自动放置：start 落盘失败返回失败");
    check(metaStateForTest(engineFail)->maxCommandVersion() == u64WatermarkBeforeStart,
          "自动放置：start 失败不推进命令版本水位");
    const auto jsStillPlanning =
        sp::parseJsonStrict(applyCommandForTest(engineFail, strBegin, 3004),
                            "auto begin replay after start failure");
    check(jsStillPlanning.value("ok", false) &&
              jsStillPlanning.at("response").value("state", "") == "PLANNING",
          "自动放置：start 失败后仍是 PLANNING");
    const auto jsStartRetry =
        sp::parseJsonStrict(applyCommandForTest(
                                engineFail,
                                sp::dumpJson(cmd::withCommandVersion(jsStart)), 3005),
                            "auto start retry");
    check(jsStartRetry.value("ok", false) &&
              jsStartRetry.at("response").value("state", "") == "RUNNING",
          "自动放置：start 失败后可安全重试");
    engineFail.stop();
    // abort FailNextBatch 单独现场。
    fs::remove_all(pathRoot / "auto-placement-abort-failbatch");
    sp::Config configAbortFail = makeEngineConfig(pathRoot / "auto-placement-abort-failbatch");
    configAbortFail.m_strNodeId = "node-1";
    configAbortFail.m_vClusterNodes = {"node-1"};
    DistributedEngine engineAbortFail(configAbortFail);
    check(engineAbortFail.start(), "自动放置 abort FailNextBatch：引擎启动");
    waitEngineLeader(engineAbortFail, "自动放置 abort FailNextBatch");
    check(sp::parseJsonStrict(
              applyCommandForTest(engineAbortFail, strBegin, 4000), "abort fb begin")
              .value("ok", false),
          "自动放置 abort FailNextBatch：begin 成功");
    metaStateForTest(engineAbortFail)->failNextBatchForTest();
    const uint64_t u64WatermarkBeforeAbort =
        metaStateForTest(engineAbortFail)->maxCommandVersion();
    const auto jsAbortFailed = fnApply(engineAbortFail,
        {{"op", cmd::kPlacementAutoAbort},
         {"attempt_id", "auto-0-1-deadbeef"},
         {"expected_epoch", 0ULL},
         {"conf_index", 0ULL},
         {"plan_seq", 1ULL},
         {"leader_term", 1ULL},
         {"leader_epoch", 1ULL},
         {"reason", "test_abort_fail"}},
        4001);
    check(!jsAbortFailed.value("ok", true), "自动放置：abort 落盘失败返回失败");
    check(metaStateForTest(engineAbortFail)->maxCommandVersion() == u64WatermarkBeforeAbort,
          "自动放置：abort 失败不推进命令版本水位");
    const auto jsAbortRetry = fnApply(engineAbortFail,
        {{"op", cmd::kPlacementAutoAbort},
         {"attempt_id", "auto-0-1-deadbeef"},
         {"expected_epoch", 0ULL},
         {"conf_index", 0ULL},
         {"plan_seq", 1ULL},
         {"leader_term", 1ULL},
         {"leader_epoch", 1ULL},
         {"reason", "test_abort_retry"}},
        4002);
    check(jsAbortRetry.value("ok", false) &&
              jsAbortRetry.at("response").value("state", "") == "IDLE",
          "自动放置：abort 失败后可安全重试");
    engineAbortFail.stop();
}

int runEngineAdminBootstrapUnitTests(const fs::path &pathRoot) {
    testBootstrapWriteGateRejectsOnSnapshot(pathRoot);
    testBootstrapWriteGateWarnsWhenLogNonEmpty(pathRoot);
    testBootstrapProjectKeyspace(pathRoot);
    testRepairTaskApply(pathRoot);
    testTopologyAndResumableRepair(pathRoot);
    testAutoPlacementApply(pathRoot);
    testInspectMembershipDowngradeBlocked(pathRoot);
    testInspectDowngradeCriterionCostIsO1(pathRoot);
    testBootstrapAdminFlagCommand(pathRoot);
    // B123-R07 §10.2：带 pending 依赖的机器可读查询（bootstrap-list-* --json --include-pending）。
    testBootstrapListJsonPendingDependencies(pathRoot);
    testOnlineEnvelopeSourceFixed();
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
    return runEngineAdminBootstrapUnitTests(pathRoot) == 0 ? 0 : 1;
}
