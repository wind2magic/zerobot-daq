// admin_queue 消费、诊断、离线检查与确认（引擎单测，P0-6 按域拆分，纯机械搬移）。
// 测试函数体逐字未改；共享 fixture 见 tests/support/（offline_fixtures 依次包含
// support 与 fixtures）。
#include "support/engine_unit_offline_fixtures.h"
#include "support/engine_unit_entrypoints.h"


// §5.9.4：队列——入队 → 启动消费 → 队列清空、命令经 Raft 生效；队列非空时 ready
// 未就绪；pending 安装期间暂停消费；"删除前崩溃"靠 adminop/ 去重（重放不二次施加）。
// 判别性：ready 门控去掉 → "队列非空未就绪"失败；drain 去掉 pending 检查 →
// "pending 期间暂停消费"失败；去掉 adminop/ 去重 → "重放不二次施加"失败。
void testAdminQueueDrainAndReadiness(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathQueue = pathRoot / "admin-queue-drain";
    fs::remove_all(pathQueue);

    // 离线来源的管理命令（模拟停机引导入队）：create_project + revoke_token。
    cmd::AdminEnvelope envOffline;
    envOffline.m_strAdminOpId = "offline-op-1";
    envOffline.m_strOperatorUserId = "offline-queue";
    envOffline.m_strSource = cmd::kAdminSourceOfflineQueue;
    envOffline.m_i64NowMs = 6000000;
    const std::string strCreateCmd =
        cmd::encodeCreateProject("proj-queue", "队列项目", envOffline);

    sp::Config config = makeEngineConfig(pathQueue);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    // 先把命令预置进队列（等价于停机 bootstrap-* 的入队）。
    {
        MetaState state(config, "seed");
        state.open();  // 建目录
        state.close();
        RaftLog log(config, "seed");
        log.open();
        check(log.putAdminQueueEntry(log.nextAdminQueueSeq(), strCreateCmd),
              "队列：预置入队成功");
        log.close();
    }

    DistributedEngine engine(config);
    check(engine.start(), "队列：引擎启动");
    waitEngineLeader(engine, "队列");
    // 消费：队列清空、命令生效。
    const bool bPendingAfter = drainAdminQueueForTest(engine);
    check(!bPendingAfter, "队列：消费后队列清空");
    check(metaStateForTest(engine)->getProjectRecord("proj-queue").has_value(),
          "队列：队列命令经 Raft 生效（项目已建）");
    check(!adminQueuePendingForTest(engine), "队列：ready 门控解除（队列已空）");

    // pending 安装期间暂停消费：预置第二条命令 + 强制置 pending，drain 不得消费。
    cmd::AdminEnvelope envOffline2 = envOffline;
    envOffline2.m_strAdminOpId = "offline-op-2";
    check(putAdminQueueEntryForTest(engine, 100,
                                    cmd::encodeCreateProject("proj-queue-2", "队列项目2",
                                                             envOffline2)),
          "队列：预置第二条入队");
    setRaftSnapshotInstallPendingForTest(engine, true);
    (void)drainAdminQueueForTest(engine);
    check(adminQueuePendingForTest(engine),
          "队列：pending 安装期间暂停消费（队列仍非空）");
    check(!metaStateForTest(engine)->getProjectRecord("proj-queue-2").has_value(),
          "队列：pending 期间命令未施加");
    setRaftSnapshotInstallPendingForTest(engine, false);
    (void)drainAdminQueueForTest(engine);
    check(!adminQueuePendingForTest(engine), "队列：解除 pending 后消费完成");
    check(metaStateForTest(engine)->getProjectRecord("proj-queue-2").has_value(),
          "队列：解除 pending 后第二条命令生效");

    // "提交成功、删队列项之前崩溃"：把同一条命令（同 admin_op_id）重新入队并消费，
    // adminop/ 去重使其无害（项目仍在、不重复创建）。
    cmd::AdminEnvelope envReplay = envOffline2;
    envReplay.m_strAdminOpId = "offline-op-replay";
    // 用**同名项目**但不同 admin_op_id：apply 幂等（existed=true）且不报错。
    (void)putAdminQueueEntryForTest(engine, 101,
                                    cmd::encodeCreateProject("proj-queue-2", "队列项目2",
                                                             envReplay));
    (void)drainAdminQueueForTest(engine);
    check(metaStateForTest(engine)->getProjectRecord("proj-queue-2").has_value(),
          "队列：崩溃重放不破坏状态（项目仍在）");
    // 真去重（同 admin_op_id 同指纹）：直接投喂同一条命令，返回缓存、不报冲突。
    const std::string strReplay = applyCommandForTest(engine, strCreateCmd);
    check(sp::parseJsonStrict(strReplay, "queue replay").value("ok", false),
          "队列：同 admin_op_id 重放返回缓存（去重生效）");

    engine.stop();
}

// §10.1 消费规则：确定性业务失败必须**保留原条目、停止自动重试、不越序**，readiness 非 200
// 并给出可读诊断；成功条目同步删除且按序继续；版本门控（未提交）只退避重试、不丢条目。
// 判别性：把"ok=false"当成功删除条目 → 保留/readiness/不越序三组断言失败。
void testAdminQueueConsumeOutcomes(const fs::path &pathRoot) {
    using namespace sp::engine;
    // ---- 现场 A：成功 + 确定性业务失败 + 后续条目 ----
    fs::remove_all(pathRoot / "admin-queue-outcomes");
    sp::Config config = makeEngineConfig(pathRoot / "admin-queue-outcomes");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    const std::string strMissingUser = "00112233445566778899aabbccddeeff";
    const std::string strOkCmd = cmd::encodeCreateProject(
        "proj-q-ok", "队列项目OK", offlineQueueEnvForTest("qop-ok", 8000000));
    // 不存在的用户 → apply 确定性失败 not_found（R07 后同 ID 失败不可变）。
    const std::string strFailCmd = cmd::encodeSetWebUserDisabled(
        strMissingUser, true, offlineQueueEnvForTest("qop-blocked", 8000001));
    const std::string strAfterCmd = cmd::encodeCreateProject(
        "proj-q-after", "队列项目后续", offlineQueueEnvForTest("qop-after", 8000002));
    const auto vSeqs = seedAdminQueueForTest(config, {strOkCmd, strFailCmd, strAfterCmd});
    check(vSeqs.size() == 3 && vSeqs[0] == 1 && vSeqs[1] == 2 && vSeqs[2] == 3,
          "R08 队列：预置三条按序入队（seq 1/2/3）");

    {
        DistributedEngine engine(config);
        check(engine.start(), "R08 队列：引擎启动");
        waitAdminQueueLeaderForTest(engine, "R08 队列");
        (void)drainAdminQueueForTest(engine);
        // 成功条目：同步删除、业务经 Raft 生效。
        check(metaStateForTest(engine)->getProjectRecord("proj-q-ok").has_value(),
              "R08 队列：成功条目生效（seq1 项目已建）");
        // 确定性失败：保留原条目，不越序。
        check(adminQueuePendingForTest(engine),
              "R08 队列：确定性失败条目被保留（未当成功删除）");
        check(!metaStateForTest(engine)->getProjectRecord("proj-q-after").has_value(),
              "R08 队列：不越过失败序号（seq3 未执行）");
        std::string strDetail;
        const bool bReady = engine.ready(strDetail);
        check(!bReady, "R08 队列：存在 blocked 条目时 ready() 为 false");
        check(strDetail.find("not_found") != std::string::npos,
              "R08 队列：readiness 诊断含失败码（可读、非泛化文案）");
        // 停止自动重试：ticker 仍在跑（每 20ms 消费一轮），已应用索引不得再前进。
        const uint64_t u64Applied0 = raftAppliedIndexForTest(engine);
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        check(raftAppliedIndexForTest(engine) == u64Applied0,
              "R08 队列：blocked 后不重放同一个确定失败（已应用索引不前进）");
        engine.stop();
    }
    // 诊断族与原队列载荷：诊断是**新增族**，命令载荷逐字保留（旧原始条目仍可读）。
    const auto vQueueLeft = raftRawPrefixForTest(config, "admin_queue/");
    check(vQueueLeft.size() == 2 && vQueueLeft[0].second == strFailCmd &&
              vQueueLeft[1].second == strAfterCmd,
          "R08 队列：原队列载荷逐字保留（诊断不改写命令）");
    const auto optDiagA = adminQueueStatusJsonForTest(config, 2);
    check(optDiagA.has_value(), "R08 队列：确定性失败落盘 admin_queue_status/<seq> 诊断");
    if (optDiagA.has_value()) {
        check(optDiagA->value("seq", uint64_t{0}) == 2 &&
                  optDiagA->value("state", std::string()) == "blocked" &&
                  optDiagA->value("code", std::string()) == "not_found" &&
                  optDiagA->value("admin_op_id", std::string()) == "qop-blocked" &&
                  optDiagA->value("action", std::string()) == "set_web_user_disabled" &&
                  optDiagA->value("target", std::string()).find(strMissingUser) !=
                      std::string::npos,
              "R08 队列：诊断含序号/去重键/动作/脱敏目标/失败码");
    }
    check(!raftRawKeyForTest(config, "admin_queue_status/1").has_value(),
          "R08 队列：成功条目不留诊断键（成功即删除本地状态）");

    // ---- 现场 B：版本门控（未提交）→ 保留重试、不越序；门控解除后按序继续 ----
    fs::remove_all(pathRoot / "admin-queue-gate");
    sp::Config configGate = makeEngineConfig(pathRoot / "admin-queue-gate");
    configGate.m_strNodeId = "node-1";
    configGate.m_vClusterNodes = {"node-1"};
    const std::string strGateCmd =
        cmd::encodeAdminEnableSafeBlobGc(offlineQueueEnvForTest("qop-gate", 8100000));
    const sp::Json jsGate = sp::parseJsonStrict(strGateCmd, "gate cmd");
    check(jsGate.value("cv", uint64_t{0}) == 3ULL,
          "R08 队列：门控用例的命令是 cv=3（提交侧门控生效的前提）");
    const std::string strGateAfter = cmd::encodeCreateProject(
        "proj-q-gate-after", "门控后续", offlineQueueEnvForTest("qop-gate-after", 8100001));
    seedAdminQueueForTest(configGate, {strGateCmd, strGateAfter});
    {
        DistributedEngine engine(configGate);
        // 暂停 ticker：版本门控是"提交前"的判定，必须让第一次提交就发生在只上报 cv=2 的现场，
        // 否则后台消费会先以 cv=3 把它提交掉（那样测的就不是门控了）。
        setAdminQueueDrainPausedForTest(engine, true);
        check(engine.start(), "R08 门控：引擎启动");
        waitAdminQueueLeaderForTest(engine, "R08 门控");
        // 本节点只上报 cv=2（混跑窗口的旧成员）→ cv=3 命令在提交侧被拒，
        // 命令**未进 Raft**，属"未提交"：必须保留条目、有限退避重试。
        setCommandVersionReportForTest(engine, 2);
        drainAdminQueueOnceForTest(engine);
        check(adminQueuePendingForTest(engine), "R08 门控：版本门控条目被保留（未当成功删除）");
        check(!metaStateForTest(engine)->safeBlobGcEnabled(), "R08 门控：命令未被施加");
        check(!metaStateForTest(engine)->getProjectRecord("proj-q-gate-after").has_value(),
              "R08 门控：不越过该序号（后续条目未执行）");
        std::string strDetail;
        check(!engine.ready(strDetail), "R08 门控：仍有待办时 unready");
        // 门控解除（peer 版本上报收敛）→ 重试成功并按序继续。
        setCommandVersionReportForTest(engine, cmd::kCurrentCommandVersion);
        setAdminQueueDrainPausedForTest(engine, false);
        (void)drainAdminQueueForTest(engine);
        check(!adminQueuePendingForTest(engine), "R08 门控：门控解除后队列消费完成");
        check(metaStateForTest(engine)->safeBlobGcEnabled(), "R08 门控：门控解除后命令生效");
        check(metaStateForTest(engine)->getProjectRecord("proj-q-gate-after").has_value(),
              "R08 门控：删除成功后按序继续（后续条目已执行）");
        engine.stop();
    }
}

// §10.1/§10.3：确定性失败条目跨**进程重启**保持 blocked（不自动解除），后续条目仍不执行；
// 目标后来被创建也不会把旧条目变成成功（不重放 → 不会因条件变化转成功）。
// 判别性：把 blocked 只留在内存（重启即重试）→ 重启后的 blocked/不越序断言失败。
void testAdminQueueBlockedSurvivesRestart(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "admin-queue-blocked");
    sp::Config config = makeEngineConfig(pathRoot / "admin-queue-blocked");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    const std::string strUser = "ffeeddccbbaa99887766554433221100";
    const std::string strFailCmd = cmd::encodeSetWebUserDisabled(
        strUser, true, offlineQueueEnvForTest("qop-restart", 8200000));
    const std::string strAfterCmd = cmd::encodeCreateProject(
        "proj-q-restart-after", "重启后续", offlineQueueEnvForTest("qop-restart-after", 8200001));
    seedAdminQueueForTest(config, {strFailCmd, strAfterCmd});

    {
        DistributedEngine engine(config);
        check(engine.start(), "R08 重启：第一轮引擎启动");
        waitAdminQueueLeaderForTest(engine, "R08 重启");
        (void)drainAdminQueueForTest(engine);
        check(adminQueuePendingForTest(engine), "R08 重启：第一轮即 blocked（条目保留）");
        std::string strDetail;
        check(!engine.ready(strDetail) && strDetail.find("not_found") != std::string::npos,
              "R08 重启：第一轮 readiness 非 200 且诊断可读");
        engine.stop();
    }
    const auto optDiag = adminQueueStatusJsonForTest(config, 1);
    check(optDiag.has_value() && optDiag->value("state", std::string()) == "blocked",
          "R08 重启：blocked 诊断已持久化在本节点 Raft 库");

    // 重启（同一根目录）：blocked **不自动解除**，也不重放同一确定失败。
    {
        DistributedEngine engine(config);
        check(engine.start(), "R08 重启：第二轮引擎启动");
        waitAdminQueueLeaderForTest(engine, "R08 重启");
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        const uint64_t u64Applied0 = raftAppliedIndexForTest(engine);
        (void)drainAdminQueueForTest(engine);
        check(adminQueuePendingForTest(engine), "R08 重启：条目仍在（重启不自动解除 blocked）");
        std::string strDetail;
        check(!engine.ready(strDetail) && strDetail.find("not_found") != std::string::npos,
              "R08 重启：readiness 仍非 200 且诊断可读（同 ID 诊断可恢复）");
        check(!metaStateForTest(engine)->getProjectRecord("proj-q-restart-after").has_value(),
              "R08 重启：后续条目仍不执行（不越序）");
        check(raftAppliedIndexForTest(engine) == u64Applied0,
              "R08 重启：不重放已确认失败的条目（无自动重试）");
        engine.stop();
    }

    // 目标后来创建（旁路状态机）：旧 ID 不得因此变成"已禁用成功"。
    {
        DistributedEngine engine(config);
        check(engine.start(), "R08 目标后建：引擎启动");
        waitAdminQueueLeaderForTest(engine, "R08 目标后建");
        MetaState *pMeta = metaStateForTest(engine);
        WebUserRecord record;
        record.m_strUserId = strUser;
        record.m_strUsername = "later-appeared";
        record.m_strUsernameNormalized = "later-appeared";
        record.m_strPasswordHash = "unused-hash";
        record.i64CreatedAtMs = 8300000;
        const std::string strJson = encodeWebUser(record);
        check(pMeta->applyBatch(
                  {MetaState::rawPut(MetaState::cfMeta(), keyUser(strUser), strJson),
                   MetaState::rawPut(MetaState::cfMeta(), keyUserName("later-appeared"), strJson)}),
              "R08 目标后建：旁路创建目标用户（模拟目标后来出现）");
        (void)drainAdminQueueForTest(engine);
        check(adminQueuePendingForTest(engine),
              "R08 目标后建：目标出现后旧条目仍保留（blocked 不自动重试）");
        bool bDisabled = true;
        const auto optUserRaw = pMeta->getGeneric(MetaState::cfMeta(), keyUser(strUser));
        if (optUserRaw.has_value()) {
            const auto optUser = decodeWebUser(*optUserRaw);
            bDisabled = optUser.has_value() && optUser->m_bDisabled;
        }
        check(!bDisabled, "R08 目标后建：旧 ID 未变成业务成功（用户仍未被禁用）");
        std::string strDetail;
        check(!engine.ready(strDetail), "R08 目标后建：ready 仍非 200");
        engine.stop();
    }
}

// §10.1「无法解析的响应或条目 → 保留并报告异常、不推断成功、阻断消费与 readiness」。
// 载荷不是 JSON 对象时**不得**提交（否则状态机 halt 或静默成功），必须就地阻断。
// 判别性：去掉入口解析前置检查 → 引擎 halt（applyHalted）、条目被删除，断言失败。
void testAdminQueueUnparseableEntryBlocks(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "admin-queue-unparseable");
    sp::Config config = makeEngineConfig(pathRoot / "admin-queue-unparseable");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    // 合法 JSON 但**不是对象**：命令解析得到空 op，基线会一路走到 apply 的未知 op → halt。
    const std::string strBadPayload = R"([1,2,3])";
    const std::string strAfterCmd = cmd::encodeCreateProject(
        "proj-q-bad-after", "异常后续", offlineQueueEnvForTest("qop-bad-after", 8400001));
    seedAdminQueueForTest(config, {strBadPayload, strAfterCmd});

    {
        DistributedEngine engine(config);
        check(engine.start(), "R08 异常：引擎启动");
        waitAdminQueueLeaderForTest(engine, "R08 异常");
        (void)drainAdminQueueForTest(engine);
        check(!engine.applyHalted(),
              "R08 异常：无法解析的条目不得进入 apply（不触发 fail-stop）");
        check(adminQueuePendingForTest(engine), "R08 异常：无法解析的条目被保留");
        check(!metaStateForTest(engine)->getProjectRecord("proj-q-bad-after").has_value(),
              "R08 异常：阻断消费（后续条目未执行）");
        std::string strDetail;
        check(!engine.ready(strDetail), "R08 异常：存在异常条目时 ready() 为 false");
        check(strDetail.find("unparseable") != std::string::npos ||
                  strDetail.find("无法解析") != std::string::npos,
              "R08 异常：readiness 诊断说明是条目无法解析");
        engine.stop();
    }
    const auto optDiag = adminQueueStatusJsonForTest(config, 1);
    check(optDiag.has_value() && optDiag->value("state", std::string()) == "anomaly",
          "R08 异常：异常条目落盘 state=anomaly 诊断（不推断成功）");
}

// §10.1 兼容性：老条目缺字段按**既有推导规则**处理（无 cv → 基线），不因此误判成功。
// 缺 admin_op_id 的管理命令是确定性失败（invalid_request）→ blocked，而不是"删掉算成功"。
// 判别性：把缺字段当成功 → blocked/unready/保留 断言失败。
void testAdminQueueLegacyEntryCompat(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "admin-queue-legacy");
    sp::Config config = makeEngineConfig(pathRoot / "admin-queue-legacy");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    // 老条目①：升级前入队的载荷没有 cv 字段（cv 由 commit 侧的既有推导补基线）。
    sp::Json jsLegacy =
        sp::parseJsonStrict(cmd::encodeCreateProject("proj-q-legacy", "老条目项目",
                                                     offlineQueueEnvForTest("qop-legacy", 8500000)),
                            "legacy cmd");
    jsLegacy.erase("cv");
    const std::string strLegacyOk = sp::dumpJson(jsLegacy);
    // 老条目②：缺 admin_op_id 的改状态命令 → apply invalid_request（确定性失败），不得算成功。
    const std::string strLegacyNoId = sp::dumpJson(
        {{"op", "set_web_user_disabled"},
         {"user_id", "1234567890abcdef1234567890abcdef"},
         {"disabled", true},
         {"source", "offline_queue"},
         {"operator_user_id", "offline-queue"},
         {"now_ms", 8500001}});
    seedAdminQueueForTest(config, {strLegacyOk, strLegacyNoId});

    {
        DistributedEngine engine(config);
        check(engine.start(), "R08 旧格式：引擎启动");
        waitAdminQueueLeaderForTest(engine, "R08 旧格式");
        (void)drainAdminQueueForTest(engine);
        check(metaStateForTest(engine)->getProjectRecord("proj-q-legacy").has_value(),
              "R08 旧格式：缺 cv 的老条目按基线推导并正常生效");
        check(adminQueuePendingForTest(engine),
              "R08 旧格式：缺 admin_op_id 的条目按确定性失败保留（不误判成功）");
        std::string strDetail;
        check(!engine.ready(strDetail) && strDetail.find("invalid_request") != std::string::npos,
              "R08 旧格式：readiness 诊断给出去确定失败码 invalid_request");
        engine.stop();
    }
    const auto vQueueLeft = raftRawPrefixForTest(config, "admin_queue/");
    check(vQueueLeft.size() == 1 && vQueueLeft[0].second == strLegacyNoId,
          "R08 旧格式：失败条目原载荷逐字保留（成功条目已删除）");
}

// §10.1/§10.3：成功 commit 后"删除前崩溃"（既有测试缝：重新入队同一条命令 = 崩溃后磁盘现场）
// → 重放命中 adminop/ 成功缓存，不二次施加；同步删除成功后按序继续。
void testAdminQueueSuccessReplayAfterCrash(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "admin-queue-replay");
    sp::Config config = makeEngineConfig(pathRoot / "admin-queue-replay");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    const std::string strCmd = cmd::encodeCreateProject(
        "proj-q-replay", "重放项目", offlineQueueEnvForTest("qop-replay", 8600000));
    seedAdminQueueForTest(config, {strCmd});

    {
        DistributedEngine engine(config);
        check(engine.start(), "R08 重放：引擎启动");
        waitAdminQueueLeaderForTest(engine, "R08 重放");
        (void)drainAdminQueueForTest(engine);
        check(!adminQueuePendingForTest(engine), "R08 重放：首轮消费后队列清空");
        check(metaStateForTest(engine)->getProjectRecord("proj-q-replay").has_value(),
              "R08 重放：首轮项目已建");
        // 模拟"提交成功、删队列项之前崩溃"：同一条命令（同 admin_op_id）再次出现在队列里。
        check(putAdminQueueEntryForTest(engine, 50, strCmd), "R08 重放：重新入队同一条命令");
        (void)drainAdminQueueForTest(engine);
        check(!adminQueuePendingForTest(engine),
              "R08 重放：重放条目被消费（同键同指纹回放缓存）");
        check(metaStateForTest(engine)->getProjectRecord("proj-q-replay").has_value(),
              "R08 重放：重放不破坏业务状态（项目仍在）");
        std::string strDetail;
        check(engine.ready(strDetail), "R08 重放：队列清空后 ready() 恢复");
        engine.stop();
    }
    check(raftRawPrefixForTest(config, "admin_queue/").empty(),
          "R08 重放：队列最终为空（成功条目已同步删除）");
}

// §10.1：命中**失败缓存**同样不因目标后来出现而变成功——R07 后同 ID 失败不可变，
// 重放同键同指纹必须回放首失败结果（不得改写为成功）。
void testAdminQueueFailedEntryResultIsImmutable(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "admin-queue-immutable");
    sp::Config config = makeEngineConfig(pathRoot / "admin-queue-immutable");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    const std::string strUser = "abcdefabcdefabcdefabcdefabcdef01";
    const std::string strFailCmd = cmd::encodeSetWebUserDisabled(
        strUser, true, offlineQueueEnvForTest("qop-immutable", 8700000));
    seedAdminQueueForTest(config, {strFailCmd});

    DistributedEngine engine(config);
    // 先暂停 ticker 消费：本条命令的**首次**提交必须发生在 R07 边界启用之后，否则失败
    // 首结果不会被缓存，"重放命中失败缓存"的判据就无从成立（本用例要验证的正是那条缓存）。
    setAdminQueueDrainPausedForTest(engine, true);
    check(engine.start(), "R08 失败不可变：引擎启动");
    waitAdminQueueLeaderForTest(engine, "R08 失败不可变");
    // 边界之后（R07）：失败首结果与审计同批落盘。
    const auto [strAdmin, strSession] =
        seedAdminAndSession(engine, "admin-r08", "admin-r08", 8700000, 8700000 + 3600000);
    const std::string strEnable =
        cmd::encodeEnableAdminResultV1(onlineEnv("op-r08-enable", strAdmin, strSession, 8700000));
    check(sp::parseJsonStrict(applyCommandForTest(engine, strEnable), "r08 enable")
              .value("ok", false),
          "R08 失败不可变：admin_result_v1 边界已启用");
    check(metaStateForTest(engine)->adminResultEnabled(), "R08 失败不可变：失败首结果落盘已开启");
    setAdminQueueDrainPausedForTest(engine, false);
    (void)drainAdminQueueForTest(engine);
    check(adminQueuePendingForTest(engine), "R08 失败不可变：失败条目被保留（blocked）");
    // 目标后来创建（旁路状态机），随后**直接重放同一条命令**：必须回放首失败。
    MetaState *pMeta = metaStateForTest(engine);
    WebUserRecord record;
    record.m_strUserId = strUser;
    record.m_strUsername = "appeared-later";
    record.m_strUsernameNormalized = "appeared-later";
    record.m_strPasswordHash = "unused-hash";
    record.i64CreatedAtMs = 8700001;
    const std::string strJson = encodeWebUser(record);
    check(pMeta->applyBatch(
              {MetaState::rawPut(MetaState::cfMeta(), keyUser(strUser), strJson),
               MetaState::rawPut(MetaState::cfMeta(), keyUserName("appeared-later"), strJson)}),
          "R08 失败不可变：目标用户后来出现");
    const sp::Json jsReplay =
        sp::parseJsonStrict(applyCommandForTest(engine, strFailCmd), "r08 replay");
    check(jsReplay.value("code", std::string()) == "not_found" && !jsReplay.value("ok", true),
          "R08 失败不可变：同键同指纹重放仍返回首失败（不因目标存在转成功）");
    bool bDisabled = true;
    const auto optUserRaw = pMeta->getGeneric(MetaState::cfMeta(), keyUser(strUser));
    if (optUserRaw.has_value()) {
        const auto optUser = decodeWebUser(*optUserRaw);
        bDisabled = optUser.has_value() && optUser->m_bDisabled;
    }
    check(!bDisabled, "R08 失败不可变：失败命令未施加业务写入（用户仍未被禁用）");
    engine.stop();
}

// §10.1 脱敏：诊断只含白名单派生字段，**不得**成为命令里凭据的旁路副本。
// 现场：同名用户已存在 → create_web_user 确定性失败 username_exists → blocked，
// 诊断里不得出现口令明文，也不得出现命令携带的口令哈希（哈希不是明文，但同样不该被
// 复制进诊断族）。队列载荷本身只带哈希（bootstrap 既有约束）。
void testAdminQueueDiagnosticRedaction(const fs::path &pathRoot) {
    using namespace sp::engine;
    if (!sp::argon2Available()) {
        std::cout << "SKIP: 未编译 libargon2，跳过 R08 诊断脱敏用例\n";
        return;
    }
    fs::remove_all(pathRoot / "admin-queue-redaction");
    sp::Config config = makeEngineConfig(pathRoot / "admin-queue-redaction");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    const std::string strPassword = "R08-plain-password-MARKER";
    const std::string strUserNew = "11112222333344445555666677778888";
    // 先旁路写入一个同名用户，使后续 create_web_user 确定性失败（username_exists）。
    {
        MetaState state(config, "seed");
        state.open();
        WebUserRecord record;
        record.m_strUserId = "99998888777766665555444433332222";
        record.m_strUsername = "dup-user-r08";
        record.m_strUsernameNormalized = "dup-user-r08";
        record.m_strPasswordHash = "existing-hash";
        record.i64CreatedAtMs = 8800000;
        const std::string strJson = encodeWebUser(record);
        check(state.applyBatch(
                  {MetaState::rawPut(MetaState::cfMeta(), keyUser(record.m_strUserId), strJson),
                   MetaState::rawPut(MetaState::cfMeta(), keyUserName("dup-user-r08"), strJson)}),
              "R08 脱敏：预置同名用户");
        state.close();
    }
    // 走真实离线引导入队：口令只以 Argon2 哈希进入命令。
    std::string strUserId;
    std::string strError;
    check(bootstrapCreateUser(config.m_pathRoot.string(), "dup-user-r08", strPassword, "Dup",
                              {{"proj-r08-redaction", true}}, strUserId, strError,
                              strUserNew) == 0,
          "R08 脱敏：bootstrap-user 入队成功");
    const auto vQueueBefore = raftRawPrefixForTest(config, "admin_queue/");
    bool bPlainInQueue = false;
    for (const auto &[strKey, strValue] : vQueueBefore) {
        (void)strKey;
        bPlainInQueue = bPlainInQueue || strValue.find(strPassword) != std::string::npos;
    }
    check(!bPlainInQueue, "R08 脱敏：队列载荷不含口令明文（只带哈希）");

    {
        DistributedEngine engine(config);
        check(engine.start(), "R08 脱敏：引擎启动");
        waitAdminQueueLeaderForTest(engine, "R08 脱敏");
        (void)drainAdminQueueForTest(engine);
        check(adminQueuePendingForTest(engine), "R08 脱敏：同名用户条目 blocked（username_exists）");
        engine.stop();
    }
    const auto optDiag = adminQueueStatusJsonForTest(config, 1);
    check(optDiag.has_value(), "R08 脱敏：诊断已落盘");
    if (optDiag.has_value()) {
        const std::string strDiag = sp::dumpJson(*optDiag);
        check(optDiag->value("code", std::string()) == "username_exists",
              "R08 脱敏：诊断记录失败码 username_exists");
        check(strDiag.find(strPassword) == std::string::npos,
              "R08 脱敏：诊断不含口令明文");
        check(strDiag.find("password") == std::string::npos,
              "R08 脱敏：诊断不含任何口令字段（password_hash 也不复制）");
        check(strDiag.find("session_digest") == std::string::npos,
              "R08 脱敏：诊断不含会话摘要字段");
    }
}

// §10.1 四类判据的**唯一**定义点：分类纯函数逐类覆盖（含"提交成功 ≠ 业务成功"与
// "不推断成功"）。判别性：把 ok=false 归入 kSuccess → 确定性失败断言失败；把缺 ok 字段
// 归入 kSuccess → "不推断成功"断言失败。
void testAdminQueueOutcomeClassification() {
    using namespace sp::engine;
    check(classifyAdminQueueOutcome(std::nullopt) == AdminQueueOutcome::kTransientRetry,
          "R08 分类：未提交（nullopt）→ 退避重试");
    check(classifyAdminQueueOutcome(std::string("not json at all")) ==
              AdminQueueOutcome::kAnomaly,
          "R08 分类：非 JSON 结果 → 异常（不推断成功）");
    check(classifyAdminQueueOutcome(std::string("[1,2]")) == AdminQueueOutcome::kAnomaly,
          "R08 分类：JSON 非对象 → 异常（不推断成功）");
    check(classifyAdminQueueOutcome(std::string("{}")) == AdminQueueOutcome::kAnomaly,
          "R08 分类：缺 ok 字段 → 异常（绝不按非 JSON 即成功处理）");
    check(classifyAdminQueueOutcome(std::string(R"({"apply_halted":true})")) ==
              AdminQueueOutcome::kAnomaly,
          "R08 分类：apply_halted 形状（无 ok）→ 异常（不推断成功）");
    check(classifyAdminQueueOutcome(std::string(R"({"ok":"false"})")) ==
              AdminQueueOutcome::kAnomaly,
          "R08 分类：ok 类型不符 → 异常（不按真值转换猜测）");
    check(classifyAdminQueueOutcome(std::string(R"({"ok":true,"code":"ok"})")) ==
              AdminQueueOutcome::kSuccess,
          "R08 分类：ok=true → 成功（含命中成功缓存）");
    check(classifyAdminQueueOutcome(
              std::string(R"({"ok":false,"code":"not_found","message":"用户不存在"})")) ==
              AdminQueueOutcome::kBlocked,
          "R08 分类：ok=false → 确定性失败（提交成功不等于业务成功）");
    check(classifyAdminQueueOutcome(std::string(
              R"({"ok":false,"code":"database_unavailable","storage_failure":true})")) ==
              AdminQueueOutcome::kTransientRetry,
          "R08 分类：落盘失败（storage_failure）→ 退避重试（不是确定性业务失败）");
}

// §10.1 诊断/归档族的**布局与隔离**：键在<root>/raft（与队列同库）、大端序号、
// 不写 MetaState、不随业务快照迁移、日志压缩/截断不碰它；旧原始队列载荷保持可读。
// 判别性：把诊断写进 MetaState → "快照正文里没有它"断言失败。
void testAdminQueueDiagnosticLayoutAndIsolation(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "admin-queue-layout");
    sp::Config config = makeEngineConfig(pathRoot / "admin-queue-layout");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    {
        RaftLog log(config, "seed");
        log.open();
        // 键布局：admin_queue_status/ + 大端 8 字节序号（与 admin_queue/ 同形状）。
        check(RaftLog::adminQueueStatusKey(1) ==
                  std::string(kRaftAdminQueueStatusPrefix) + encodeUint64(1),
              "R08 布局：诊断键 = admin_queue_status/ + 大端 uint64 序号");
        check(RaftLog::adminQueueArchiveKey(258) ==
                  std::string(kRaftAdminQueueArchivePrefix) + encodeUint64(258),
              "R08 布局：归档键 = admin_queue_archive/ + 大端 uint64 序号");
        check(RaftLog::adminQueueArchiveKey(258) !=
                  std::string(kRaftAdminQueuePrefix) + encodeUint64(258),
              "R08 布局：归档族与队列族键空间不重叠");
        check(log.putAdminQueueEntry(1, R"({"op":"x"})"), "R08 布局：写入队列项");
        check(log.putAdminQueueStatus(1, R"({"state":"blocked"})"), "R08 布局：写入诊断");
        check(log.putAdminQueueArchive(1, R"({"disposition":"acknowledged_failure"})"),
              "R08 布局：写入失败归档");
        const auto optStatus = log.getAdminQueueStatus(1);
        const auto optArchive = log.getAdminQueueArchive(1);
        check(optStatus.has_value() && *optStatus == R"({"state":"blocked"})",
              "R08 布局：诊断键值往返");
        check(optArchive.has_value() && *optArchive == R"({"disposition":"acknowledged_failure"})",
              "R08 布局：归档键值往返");
        check(log.listAdminQueueStatuses(8).size() == 1 && log.listAdminQueueArchives(8).size() == 1,
              "R08 布局：按前缀列举诊断/归档");
        check(log.listAdminQueueEntries(8).size() == 1,
              "R08 布局：诊断/归档不污染队列前缀列举");
        // 日志压缩与截断不得碰诊断/归档（与队列同一约束：它们是本节点运维事实）。
        check(log.truncateFrom(1), "R08 布局：截断日志");
        check(log.putAdminQueueStatus(2, R"({"state":"anomaly"})"), "R08 布局：再写一条诊断");
        check(log.listAdminQueueStatuses(8).size() == 2, "R08 布局：日志截断不碰诊断族");
        check(log.listAdminQueueArchives(8).size() == 1, "R08 布局：日志截断不碰归档族");
        check(log.removeAdminQueueEntryAndStatus(1), "R08 布局：原子删除条目与诊断");
        check(!log.getAdminQueueStatus(1).has_value() && log.listAdminQueueEntries(8).empty(),
              "R08 布局：原子删除同时清掉队列项与诊断键");
        check(log.getAdminQueueArchive(1).has_value(),
              "R08 布局：原子删除不碰失败归档（归档是处置记录，必须留存）");
        log.close();
    }
    // 重启后仍在（sync 落盘），且**不在** MetaState 里、不进业务快照。
    {
        RaftLog reopened(config, "node-1");
        reopened.open();
        check(reopened.getAdminQueueArchive(1).has_value(), "R08 布局：归档重开后仍在（sync 落盘）");
        reopened.close();
    }
    {
        MetaState state(config, "chk");
        state.open();
        const std::string strSnapshot = state.snapshotJson();
        const std::string strRestore = state.snapshotJson();
        check(strSnapshot.find("admin_queue_status") == std::string::npos &&
                  strRestore.find("admin_queue_archive") == std::string::npos,
              "R08 布局：诊断/归档不写 MetaState、不进业务快照（不随快照迁移）");
        state.close();
    }
}

// §10.1 验收第 3 条：**诊断落盘失败时原队列项仍保留**——不能删除、不能 ready，也不得因此
// 恢复自动重试。判别性：把"诊断写失败"当成可继续 → 条目被删/ready 变 true，断言失败。
void testAdminQueueDiagnosticPersistFailure(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "admin-queue-diagfail");
    sp::Config config = makeEngineConfig(pathRoot / "admin-queue-diagfail");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    const std::string strUser = "0f0f0f0f0f0f0f0f0f0f0f0f0f0f0f0f";
    const std::string strFailCmd = cmd::encodeSetWebUserDisabled(
        strUser, true, offlineQueueEnvForTest("qop-diagfail", 8900000));
    seedAdminQueueForTest(config, {strFailCmd});

    {
        DistributedEngine engine(config);
        // 暂停 ticker：故障注入必须是"这一轮"的现场，不能被后台消费先一步写掉诊断。
        setAdminQueueDrainPausedForTest(engine, true);
        check(engine.start(), "R08 诊断落盘失败：引擎启动");
        waitAdminQueueLeaderForTest(engine, "R08 诊断落盘失败");
        // 只让**下一次**诊断落盘失败：条目已被判定失败，但"失败证据"没能写进去。
        failNextAdminQueueStatusPutForTest(engine);
        drainAdminQueueOnceForTest(engine);
        check(adminQueuePendingForTest(engine),
              "R08 诊断落盘失败：原队列项仍保留（诊断失败不得删除条目）");
        check(!adminQueueStatusForTest(engine, 1).has_value(), "R08 诊断落盘失败：诊断确实没落盘");
        check(adminQueueBlockedSeqForTest(engine) == 1,
              "R08 诊断落盘失败：内存里仍标记该序号 blocked（不停自动重试之外也不放行）");
        std::string strDetail;
        check(!engine.ready(strDetail) && strDetail.find("not_found") != std::string::npos,
              "R08 诊断落盘失败：readiness 仍非 200 且给出诊断");
        // 解除 ticker 暂停：让后台真的每 20ms 尝试一轮，验证它不会重放同一个确定失败。
        const uint64_t u64Applied = raftAppliedIndexForTest(engine);
        setAdminQueueDrainPausedForTest(engine, false);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        check(raftAppliedIndexForTest(engine) == u64Applied,
              "R08 诊断落盘失败：仍不重放同一个确定失败（已应用索引不前进）");
        check(!adminQueueStatusForTest(engine, 1).has_value(),
              "R08 诊断落盘失败：ticker 多轮后诊断仍未落盘（失败只发生一次且未被掩盖）");
        engine.stop();
    }
    // 重启：诊断缺失 → 重新提交并命中失败缓存（R07）→ 重新落盘诊断并继续保持 blocked。
    {
        DistributedEngine engine(config);
        check(engine.start(), "R08 诊断落盘失败重启：引擎启动");
        waitAdminQueueLeaderForTest(engine, "R08 诊断落盘失败重启");
        (void)drainAdminQueueForTest(engine);
        const auto optDiag = adminQueueStatusForTest(engine, 1);
        check(optDiag.has_value(),
              "R08 诊断落盘失败重启：通过同 ID 的失败缓存恢复诊断（重新落盘）");
        if (optDiag.has_value()) {
            const sp::Json js = sp::parseJsonStrict(*optDiag, "r08 diag retry");
            check(js.value("state", std::string()) == "blocked" &&
                      js.value("code", std::string()) == "not_found" &&
                      js.value("admin_op_id", std::string()) == "qop-diagfail",
                  "R08 诊断落盘失败重启：诊断内容仍指向同一条确定失败");
        }
        check(adminQueuePendingForTest(engine), "R08 诊断落盘失败重启：条目仍保留");
        std::string strDetail;
        check(!engine.ready(strDetail), "R08 诊断落盘失败重启：ready 仍非 200");
        engine.stop();
    }
}

// §10.1 第二行后半句：**同步删除失败则保留并重放**（删除成功才按序继续）。判别性：把删除
// 失败当成功 → 条目仍在但队列被判空/ready 变 true，断言失败。
void testAdminQueueRemoveFailureReplays(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "admin-queue-removefail");
    sp::Config config = makeEngineConfig(pathRoot / "admin-queue-removefail");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    const std::string strCmd = cmd::encodeCreateProject(
        "proj-q-removefail", "删除失败重放", offlineQueueEnvForTest("qop-removefail", 9000000));
    const std::string strAfterCmd = cmd::encodeCreateProject(
        "proj-q-removefail-after", "后续", offlineQueueEnvForTest("qop-removefail-after", 9000001));
    seedAdminQueueForTest(config, {strCmd, strAfterCmd});

    {
        DistributedEngine engine(config);
        // 暂停 ticker：要让"第一次提交成功、同步删除失败"这一轮成为可断言的现场。
        setAdminQueueDrainPausedForTest(engine, true);
        check(engine.start(), "R08 删除失败：引擎启动");
        waitAdminQueueLeaderForTest(engine, "R08 删除失败");
        failNextAdminQueueRemoveForTest(engine);
        // 只驱动**一轮**：删除失败必须保留条目，不能在这一轮里把队列当作已消费。
        drainAdminQueueOnceForTest(engine);
        check(adminQueuePendingForTest(engine), "R08 删除失败：条目保留（删除失败不当作已消费）");
        std::string strDetail;
        check(!engine.ready(strDetail), "R08 删除失败：队列未清空时 ready 非 200");
        // 失败点只生效一次：解除暂停后重放同一条命令（命中成功缓存）删除成功、按序继续。
        setAdminQueueDrainPausedForTest(engine, false);
        (void)drainAdminQueueForTest(engine);
        check(!adminQueuePendingForTest(engine), "R08 删除失败：恢复后重放并完成删除");
        check(metaStateForTest(engine)->getProjectRecord("proj-q-removefail").has_value() &&
                  metaStateForTest(engine)->getProjectRecord("proj-q-removefail-after").has_value(),
              "R08 删除失败：重放不破坏业务状态且按序继续（后续条目已执行）");
        engine.stop();
    }
}

// §10.1 恢复消费的唯一途径：条目被移出队列（未来由 §10.2 的离线处置入口归档并原子删除
// 条目与诊断）。移除后消费自动恢复、readiness 自动恢复，**无需重启**。
void testAdminQueueRecoversAfterExternalDisposal(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "admin-queue-dispose");
    sp::Config config = makeEngineConfig(pathRoot / "admin-queue-dispose");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    const std::string strUser = "22223333444455556666777788889999";
    const std::string strFailCmd = cmd::encodeSetWebUserDisabled(
        strUser, true, offlineQueueEnvForTest("qop-dispose", 9100000));
    const std::string strAfterCmd = cmd::encodeCreateProject(
        "proj-q-dispose-after", "处置后续", offlineQueueEnvForTest("qop-dispose-after", 9100001));
    seedAdminQueueForTest(config, {strFailCmd, strAfterCmd});

    DistributedEngine engine(config);
    check(engine.start(), "R08 处置：引擎启动");
    waitAdminQueueLeaderForTest(engine, "R08 处置");
    (void)drainAdminQueueForTest(engine);
    check(adminQueueBlockedSeqForTest(engine) == 1, "R08 处置：entry 1 已 blocked");
    std::string strDetail;
    check(!engine.ready(strDetail), "R08 处置：处置前 ready 非 200");
    // 模拟离线处置入口：同一 sync 批次归档失败并移除原条目与诊断（本任务不含 CLI，
    // 这里直接调 RaftLog 的原子接口验证"处置后消费恢复"）。
    adminQueuePutArchiveForTest(
        engine, 1,
        sp::dumpJson({{"disposition", "acknowledged_failure"},
                      {"admin_op_id", "qop-dispose"},
                      {"code", "not_found"}}));
    check(adminQueueArchiveForTest(engine, 1).has_value(), "R08 处置：归档失败结果");
    check(removeAdminQueueEntryAndStatusForTest(engine, 1), "R08 处置：原子移除原条目与诊断");
    (void)drainAdminQueueForTest(engine);
    check(adminQueueBlockedSeqForTest(engine) == 0, "R08 处置：blocked 状态被清除");
    check(!adminQueuePendingForTest(engine), "R08 处置：后续条目按序消费完成");
    check(metaStateForTest(engine)->getProjectRecord("proj-q-dispose-after").has_value(),
          "R08 处置：后续条目已执行");
    check(engine.ready(strDetail), "R08 处置：处置后 ready 恢复");
    check(adminQueueArchiveForTest(engine, 1).has_value(),
          "R08 处置：失败归档保留（处置记录不被消费器清掉）");
    engine.stop();
}

// §10.2 前半：只读诊断（状态/原因码/时间/队首阻塞项/脱敏/过滤），确认处置的状态机
// （pending/未知序号/op id 不符拒绝，成功归档，幂等不改首次时间），以及处置后重启
// 队列按序继续。判别性：ack 接受 pending、或只删条目不写归档 → 对应断言失败。
void testAdminQueueOfflineInspectAndAck(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "admin-queue-offline-ack");
    sp::Config config = makeEngineConfig(pathRoot / "admin-queue-offline-ack");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    const std::string strUser = "0123456789abcdef0123456789abcdef";
    const std::string strFailCmd = cmd::encodeSetWebUserDisabled(
        strUser, true, offlineQueueEnvForTest("qop-offline-ack", 9300000));
    const std::string strAfterCmd = cmd::encodeCreateProject(
        "proj-q-offline-ack-after", "确认后续", offlineQueueEnvForTest("qop-offline-ack-after", 9300001));
    seedAdminQueueForTest(config, {strFailCmd, strAfterCmd});
    {
        DistributedEngine engine(config);
        check(engine.start(), "R08 离线处置：引擎启动");
        waitAdminQueueLeaderForTest(engine, "R08 离线处置");
        (void)drainAdminQueueForTest(engine);
        check(adminQueueBlockedSeqForTest(engine) == 1, "R08 离线处置：前置 seq1 已 blocked");
        std::string strDetail;
        check(!engine.ready(strDetail), "R08 离线处置：处置前 ready 非 200");
        engine.stop();
    }

    // ---- 只读诊断：blocked 在 seq1、后续 seq2 pending、队首阻塞项 seq1；不改任何键 ----
    const auto vKeysBefore = raftRawPrefixForTest(config, "admin_");
    const AdminQueueInspection insp = inspectOfflineAdminQueue(config, {});
    const auto vKeysAfter = raftRawPrefixForTest(config, "admin_");
    check(insp.m_bComplete && insp.m_bLockHeld && insp.m_nExitCode == 0,
          "R08 离线诊断：完成、取得实例锁、退出码 0");
    check(vKeysBefore == vKeysAfter, "R08 离线诊断：只读（队列/诊断/归档键逐字节不变）");
    const auto optSeq1 = adminQueueInspectEntry(insp.m_jsReport, 1);
    check(optSeq1.has_value(), "R08 离线诊断：列出 seq1 条目");
    if (optSeq1.has_value()) {
        check(optSeq1->value("state", std::string()) == "blocked", "R08 离线诊断：seq1 状态 blocked");
        check(optSeq1->value("code", std::string()) == "not_found",
              "R08 离线诊断：给出阻塞原因码 not_found");
        check(optSeq1->value("op", std::string()) == "set_web_user_disabled",
              "R08 离线诊断：列出 op");
        check(optSeq1->value("head_blocked", false), "R08 离线诊断：seq1 是队首阻塞项");
        check(optSeq1->value("enqueued_at_ms", int64_t{0}) == 9300000,
              "R08 离线诊断：入队时间取自队列载荷 now_ms");
        check(optSeq1->value("target", std::string()).find(strUser) == std::string::npos &&
                  optSeq1->value("target", std::string()).find("<redacted>") != std::string::npos,
              "R08 离线诊断：目标已脱敏（不打印 32 位十六进制标识）");
    }
    const auto optSeq2 = adminQueueInspectEntry(insp.m_jsReport, 2);
    check(optSeq2.has_value() && optSeq2->value("state", std::string()) == "pending",
          "R08 离线诊断：无诊断的后续条目报 pending");
    const auto iterHead = insp.m_jsReport.find("head_blocked_seq");
    check(iterHead != insp.m_jsReport.end() && iterHead->is_number() &&
              iterHead->get<uint64_t>() == 1,
          "R08 离线诊断：head_blocked_seq = 1");

    // 状态过滤：只列 blocked 时不含 pending 条目（过滤不是全量）。
    const AdminQueueInspection inspFiltered = inspectOfflineAdminQueue(config, {"blocked"});
    check(inspFiltered.m_nExitCode == 0 && adminQueueInspectEntry(inspFiltered.m_jsReport, 1).has_value() &&
              !adminQueueInspectEntry(inspFiltered.m_jsReport, 2).has_value(),
          "R08 离线诊断：--status 过滤只返回匹配状态");
    const AdminQueueInspection inspUnknown =
        inspectOfflineAdminQueue(config, {"bogus"});
    check(inspUnknown.m_nExitCode == 0 && inspUnknown.m_jsReport["entries"].empty(),
          "R08 离线诊断：未知状态取值不匹配任何条目（不退回全量）");

    // ---- 拒绝路径：pending 条目、未知序号、op id 不符都明确失败且不改任何键 ----
    const auto vKeysBeforeReject = raftRawPrefixForTest(config, "admin_");
    const AdminQueueAck ackPending = ackOfflineAdminQueueFailure(config, 2, "");
    check(!ackPending.m_bComplete && ackPending.m_nExitCode == 1,
          "R08 确认处置：pending 条目被拒绝（退出码 1）");
    check(ackPending.m_strError.find("pending") != std::string::npos,
          "R08 确认处置：拒绝原因明确写出 pending");
    const AdminQueueAck ackUnknown = ackOfflineAdminQueueFailure(config, 99, "");
    check(!ackUnknown.m_bComplete && ackUnknown.m_nExitCode == 1 &&
              ackUnknown.m_strError.find("不存在") != std::string::npos,
          "R08 确认处置：未知序号明确失败（不创建任何键）");
    const AdminQueueAck ackWrongOp =
        ackOfflineAdminQueueFailure(config, 1, std::string(32, '0'));
    check(!ackWrongOp.m_bComplete && ackWrongOp.m_nExitCode == 1,
          "R08 确认处置：--admin-op-id 与条目不符时拒绝");
    check(raftRawPrefixForTest(config, "admin_") == vKeysBeforeReject,
          "R08 确认处置：所有拒绝路径都没有改动任何键");

    // ---- 成功路径：归档 + 移除条目 + 移除诊断；回执带确认时间与来源 ----
    const AdminQueueAck ack = ackOfflineAdminQueueFailure(config, 1, "qop-offline-ack");
    check(ack.m_bComplete && ack.m_nExitCode == 0 && !ack.m_bIdempotent,
          "R08 确认处置：blocked 条目确认成功（首次处置）");
    check(ack.m_jsReport.value("state", std::string()) == "acked", "R08 确认处置：状态 acked");
    const int64_t i64AckedAtMs = ack.m_jsReport.value("acked_at_ms", int64_t{0});
    check(i64AckedAtMs > 0, "R08 确认处置：回执含确认时间");
    check(ack.m_jsReport.value("first_acked_at_ms", int64_t{0}) == i64AckedAtMs,
          "R08 确认处置：首次确认时间 = 本次确认时间");
    check(ack.m_jsReport.value("ack_source", std::string()) == "offline_ack",
          "R08 确认处置：回执含确认来源 offline_ack");
    check(!ack.m_jsReport.value("acked_by", std::string()).empty(),
          "R08 确认处置：回执含确认操作者（OS 用户）");
    check(!raftRawKeyForTest(config, "admin_queue/" + encodeUint64(1)).has_value(),
          "R08 确认处置：原队列条目已移除（后续条目不再被堵）");
    check(!adminQueueStatusJsonForTest(config, 1).has_value(),
          "R08 确认处置：诊断键已移除（同批删除）");
    const auto optArchive = raftRawKeyForTest(config, "admin_queue_archive/" + encodeUint64(1));
    check(optArchive.has_value(), "R08 确认处置：失败归档已写入");
    if (optArchive.has_value()) {
        const sp::Json jsArchive = sp::parseJsonStrict(*optArchive, "admin_queue_archive");
        check(jsArchive.value("state", std::string()) == "acked" &&
                  jsArchive.value("admin_op_id", std::string()) == "qop-offline-ack" &&
                  jsArchive.value("code", std::string()) == "not_found" &&
                  jsArchive.value("ack_source", std::string()) == "offline_ack" &&
                  jsArchive.value("acked_at_ms", int64_t{0}) == i64AckedAtMs,
              "R08 确认处置：归档含状态/去重键/原因码/确认时间/来源");
        check(jsArchive.value("disposition", std::string()) == "acknowledged_failure" &&
                  jsArchive.value("followup", std::string()) == "new_admin_op_id_required",
              "R08 确认处置：归档写明'确认放弃原失败'与'新操作待完成'");
        check(jsArchive.value("first_seen_ms", int64_t{0}) > 0 &&
                  jsArchive.value("enqueued_at_ms", int64_t{0}) == 9300000,
              "R08 确认处置：归档保留首见与入队时间");
    }

    // 幂等：重复确认成功且**不改首次确认时间**（归档逐字节不变）。
    const auto optArchiveBefore = raftRawKeyForTest(config, "admin_queue_archive/" + encodeUint64(1));
    const AdminQueueAck ackAgain = ackOfflineAdminQueueFailure(config, 1, "");
    check(ackAgain.m_bComplete && ackAgain.m_nExitCode == 0 && ackAgain.m_bIdempotent,
          "R08 确认处置：重复确认成功且标记为幂等");
    check(ackAgain.m_jsReport.value("acked_at_ms", int64_t{0}) == i64AckedAtMs &&
              ackAgain.m_jsReport.value("first_acked_at_ms", int64_t{0}) == i64AckedAtMs,
          "R08 确认处置：幂等重放不改变首次确认时间");
    check(raftRawKeyForTest(config, "admin_queue_archive/" + encodeUint64(1)) == optArchiveBefore,
          "R08 确认处置：幂等重放不重写归档（逐字节不变）");

    // 处置后诊断视图：seq1 已确认、队首阻塞项消失、seq2 仍待处理。
    const AdminQueueInspection inspAfter = inspectOfflineAdminQueue(config, {});
    const auto optAcked = adminQueueInspectEntry(inspAfter.m_jsReport, 1);
    check(optAcked.has_value() && optAcked->value("state", std::string()) == "acked" &&
              optAcked->value("acked_at_ms", int64_t{0}) == i64AckedAtMs &&
              !optAcked->value("head_blocked", true),
          "R08 离线诊断：处置后显示为已确认（acked + 首次确认时间）");
    const auto iterHeadAfter = inspAfter.m_jsReport.find("head_blocked_seq");
    check(iterHeadAfter != inspAfter.m_jsReport.end() && iterHeadAfter->is_null(),
          "R08 离线诊断：处置后不再有队首阻塞项");
    const auto optPending2 = adminQueueInspectEntry(inspAfter.m_jsReport, 2);
    check(optPending2.has_value() && optPending2->value("state", std::string()) == "pending",
          "R08 离线诊断：确认只影响目标 seq，后续条目仍是 pending");

    // ---- 重启：队列按序继续（seq2 生效），归档保留，ready 恢复 ----
    {
        DistributedEngine engine(config);
        check(engine.start(), "R08 离线处置：处置后重启引擎");
        waitAdminQueueLeaderForTest(engine, "R08 离线处置重启");
        (void)drainAdminQueueForTest(engine);
        check(metaStateForTest(engine)->getProjectRecord("proj-q-offline-ack-after").has_value(),
              "R08 离线处置：重启后后续命令生效");
        check(!adminQueuePendingForTest(engine), "R08 离线处置：重启后队列清空");
        std::string strDetail;
        check(engine.ready(strDetail), "R08 离线处置：重启后 ready 恢复");
        engine.stop();
    }
    check(raftRawKeyForTest(config, "admin_queue_archive/" + encodeUint64(1)).has_value(),
          "R08 离线处置：处置归档跨重启保留（不被消费器清掉）");
}

// §10.2「写失败不推进任何状态」：确认处置的整批落盘失败时，条目、诊断、归档三者都不变，
// 诊断视图仍是 blocked；测试缝只失败一次，下一次确认能正常完成。
// 判别性：先删条目再写归档（两次写）→ 失败时条目已消失，断言失败。
void testAdminQueueOfflineAckWriteFailureKeepsState(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "admin-queue-offline-ackfail");
    sp::Config config = makeEngineConfig(pathRoot / "admin-queue-offline-ackfail");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    const std::string strUser = "fedcba9876543210fedcba9876543210";
    const std::string strFailCmd = cmd::encodeSetWebUserDisabled(
        strUser, true, offlineQueueEnvForTest("qop-offline-ackfail", 9400000));
    seedAdminQueueForTest(config, {strFailCmd});
    {
        DistributedEngine engine(config);
        check(engine.start(), "R08 处置落盘失败：引擎启动");
        waitAdminQueueLeaderForTest(engine, "R08 处置落盘失败");
        (void)drainAdminQueueForTest(engine);
        check(adminQueueBlockedSeqForTest(engine) == 1, "R08 处置落盘失败：前置 seq1 已 blocked");
        engine.stop();
    }
    const auto vKeysBefore = raftRawPrefixForTest(config, "admin_");
    RaftLog::failNextAdminQueueAckForTest();
    const AdminQueueAck ackFailed = ackOfflineAdminQueueFailure(config, 1, "");
    check(!ackFailed.m_bComplete && ackFailed.m_nExitCode == 1,
          "R08 处置落盘失败：整批写失败 → 退出码 1（不报告已确认）");
    check(raftRawPrefixForTest(config, "admin_") == vKeysBefore,
          "R08 处置落盘失败：条目/诊断/归档三键都没有改动（同批原子）");
    const AdminQueueInspection insp = inspectOfflineAdminQueue(config, {});
    const auto optSeq1 = adminQueueInspectEntry(insp.m_jsReport, 1);
    check(optSeq1.has_value() && optSeq1->value("state", std::string()) == "blocked",
          "R08 处置落盘失败：诊断视图仍是 blocked");
    // 测试缝只失败一次：下一次确认正常完成，队列恢复推进。
    const AdminQueueAck ackRetry = ackOfflineAdminQueueFailure(config, 1, "");
    check(ackRetry.m_bComplete && ackRetry.m_nExitCode == 0 && !ackRetry.m_bIdempotent,
          "R08 处置落盘失败：重试确认成功（失败只发生一次）");
    check(!raftRawKeyForTest(config, "admin_queue/" + encodeUint64(1)).has_value(),
          "R08 处置落盘失败：重试成功后条目移除");
    {
        DistributedEngine engine(config);
        check(engine.start(), "R08 处置落盘失败：重试后重启引擎");
        waitAdminQueueLeaderForTest(engine, "R08 处置落盘失败重启");
        (void)drainAdminQueueForTest(engine);
        check(!adminQueuePendingForTest(engine), "R08 处置落盘失败：重试后队列清空");
        engine.stop();
    }
}

// §10.2 前置条件：**已施加但尚未清理**的条目（成功首结果已在状态机里、队列项因删除失败
// 保留）不得被"确认失败"——确认它会把成功当成失败归档，并掩盖真实的业务结果。
// 现场用既有测试缝 failNextAdminQueueRemoveForTest 构造。判别性：ack 只看 queue 是否存在
// 就处置 → applied 断言失败，且成功缓存被错误归档。
void testAdminQueueOfflineAppliedIsNotAckable(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "admin-queue-offline-applied");
    sp::Config config = makeEngineConfig(pathRoot / "admin-queue-offline-applied");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    const std::string strOkCmd = cmd::encodeCreateProject(
        "proj-q-offline-applied", "已施加待清理", offlineQueueEnvForTest("qop-offline-applied", 9500000));
    seedAdminQueueForTest(config, {strOkCmd});
    {
        DistributedEngine engine(config);
        // 暂停 ticker：要让"业务已施加、同步删除失败"成为可断言的现场。
        setAdminQueueDrainPausedForTest(engine, true);
        check(engine.start(), "R08 已施加条目：引擎启动");
        waitAdminQueueLeaderForTest(engine, "R08 已施加条目");
        failNextAdminQueueRemoveForTest(engine);
        drainAdminQueueOnceForTest(engine);
        check(adminQueuePendingForTest(engine), "R08 已施加条目：前置条目仍在队列（删除失败）");
        check(metaStateForTest(engine)->getProjectRecord("proj-q-offline-applied").has_value(),
              "R08 已施加条目：业务已施加（成功首结果已写状态机）");
        engine.stop();
    }
    const AdminQueueInspection insp = inspectOfflineAdminQueue(config, {});
    check(insp.m_bAppliedDetection, "R08 已施加条目：状态机可读（能区分 applied）");
    const auto optSeq1 = adminQueueInspectEntry(insp.m_jsReport, 1);
    check(optSeq1.has_value() && optSeq1->value("state", std::string()) == "applied",
          "R08 已施加条目：诊断报 applied（不误报 pending/blocked）");
    const auto vKeysBefore = raftRawPrefixForTest(config, "admin_");
    const AdminQueueAck ack = ackOfflineAdminQueueFailure(config, 1, "");
    check(!ack.m_bComplete && ack.m_nExitCode == 1,
          "R08 已施加条目：确认处置拒绝 applied 条目（退出码 1）");
    check(ack.m_strError.find("applied") != std::string::npos,
          "R08 已施加条目：拒绝原因明确写出 applied");
    check(raftRawPrefixForTest(config, "admin_") == vKeysBefore,
          "R08 已施加条目：拒绝路径不改动任何键（不归档成功为失败）");
    // 重启后由成功缓存重放删除：条目消失、业务状态不变（确认拒绝不丢命令）。
    {
        DistributedEngine engine(config);
        check(engine.start(), "R08 已施加条目：重启引擎");
        waitAdminQueueLeaderForTest(engine, "R08 已施加条目重启");
        (void)drainAdminQueueForTest(engine);
        check(!adminQueuePendingForTest(engine), "R08 已施加条目：重放命中成功缓存并清理条目");
        check(metaStateForTest(engine)->getProjectRecord("proj-q-offline-applied").has_value(),
              "R08 已施加条目：业务状态未被确认拒绝破坏");
        std::string strDetail;
        check(engine.ready(strDetail), "R08 已施加条目：重启后 ready 恢复");
        engine.stop();
    }
}

// §10.2「服务停机后取得 LOCK 才可操作」：实例锁被占（服务运行中）时两个入口都退出码 2、
// 不写任何键；数据目录/Raft 库缺失时"未完成"（退出码 1）且**不创建**目录或库。
void testAdminQueueOfflineRequiresStoppedService(const fs::path &pathRoot) {
    using namespace sp::engine;
    // ---- 数据目录缺失 ----
    fs::remove_all(pathRoot / "admin-queue-offline-lock");
    sp::Config config = makeEngineConfig(pathRoot / "admin-queue-offline-lock");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    const AdminQueueInspection inspMissing = inspectOfflineAdminQueue(config, {});
    check(!inspMissing.m_bComplete && inspMissing.m_nExitCode == 1,
          "R08 离线入口：数据目录缺失 → 未完成（退出码 1）");
    check(!fs::exists(config.m_pathRoot), "R08 离线入口：诊断不创建数据目录");
    fs::create_directories(config.m_pathRoot);
    const AdminQueueInspection inspNoRaft = inspectOfflineAdminQueue(config, {});
    check(!inspNoRaft.m_bComplete && inspNoRaft.m_nExitCode == 1 &&
              !fs::exists(config.m_pathRoot / "raft"),
          "R08 离线入口：Raft 库缺失 → 未完成且不建库");
    const AdminQueueAck ackNoRaft = ackOfflineAdminQueueFailure(config, 1, "");
    check(!ackNoRaft.m_bComplete && ackNoRaft.m_nExitCode == 1 &&
              !fs::exists(config.m_pathRoot / "raft"),
          "R08 离线入口：确认处置在缺库现场明确失败且不建库");

    // ---- 实例锁被占（等价服务运行中）----
    const std::string strUser = "aabbccddeeff00112233445566778899";
    const std::string strFailCmd = cmd::encodeSetWebUserDisabled(
        strUser, true, offlineQueueEnvForTest("qop-offline-lock", 9600000));
    seedAdminQueueForTest(config, {strFailCmd});
    const auto vKeysBefore = raftRawPrefixForTest(config, "admin_");
    {
        sp::InstanceLock lock(config.m_pathRoot / "instance.lock");
        const AdminQueueInspection inspLocked = inspectOfflineAdminQueue(config, {});
        check(!inspLocked.m_bComplete && !inspLocked.m_bLockHeld && inspLocked.m_nExitCode == 2,
              "R08 离线入口：实例锁被占时诊断退出码 2（服务运行中）");
        const AdminQueueAck ackLocked = ackOfflineAdminQueueFailure(config, 1, "");
        check(!ackLocked.m_bComplete && !ackLocked.m_bLockHeld && ackLocked.m_nExitCode == 2,
              "R08 离线入口：实例锁被占时确认处置退出码 2");
        check(raftRawPrefixForTest(config, "admin_") == vKeysBefore,
              "R08 离线入口：锁失败路径不写任何键");
    }
    // 锁释放后同一现场可读（证明上面的 2 来自锁，不是别的失败）。
    const AdminQueueInspection inspFree = inspectOfflineAdminQueue(config, {});
    check(inspFree.m_bComplete && inspFree.m_bLockHeld && inspFree.m_nExitCode == 0,
          "R08 离线入口：锁释放后诊断成功（退出码 0）");
}

// learner 的 matchIndex 在重启后重新建立，未追平只能等待，不能把合法升票永久阻断。
void testAdminQueuePromotionWaitsForCatchUp(const fs::path &pathRoot) {
    using namespace sp::engine;
    sp::Config config = makeEngineConfig(pathRoot / "admin-queue-promote-catchup");
    fs::remove_all(config.m_pathRoot);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    const std::string strPromote = sp::dumpJson(cmd::withAdminEnvelopeVersion(
        {{"op", "cluster_change_membership"}, {"voters", {"node-1", "node-2"}},
         {"learners", sp::Json::array()}},
        offlineQueueEnvForTest("qop-promote-catchup", 9700000), 4));
    const std::string strAfter = cmd::encodeCreateProject(
        "proj-after-promote", "升票后续", offlineQueueEnvForTest("qop-after-promote", 9700001));
    for (int nRestart = 0; nRestart < 2; ++nRestart) {
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        setAdminQueueDrainPausedForTest(engine, true);
        check(engine.start(), "升票队列：引擎启动");
        waitAdminQueueLeaderForTest(engine, "升票队列");
        if (nRestart == 0) {
            std::string strError;
            check(engine.changeMembership({"node-1"}, {"node-2"}, strError).has_value(),
                  "升票队列：加入不可达 learner，单投票成员仍可提交配置");
            check(putAdminQueueEntryForTest(engine, 1, strPromote) &&
                      putAdminQueueEntryForTest(engine, 2, strAfter),
                  "升票队列：顺序写入 promote 和后续业务命令");
        }
        std::string strError;
        check(!engine.changeMembership({"node-1", "node-2"}, {}, strError).has_value() &&
                  strError == "membership_learner_not_caught_up",
              "升票队列：现场确实因 learner 尚未追平而拒绝升票");
        for (int nAttempt = 0; nAttempt < 2; ++nAttempt) {
            drainAdminQueueOnceForTest(engine);
            check(adminQueuePendingForTest(engine) && adminQueueBlockedSeqForTest(engine) == 0 &&
                      !adminQueueStatusForTest(engine, 1).has_value(),
                  "升票队列：未追平保留 pending，不写永久 blocked 诊断");
            check(!metaStateForTest(engine)->getProjectRecord("proj-after-promote").has_value(),
                  "升票队列：等待追平时不越序执行后续条目");
            std::string strDetail;
            check(!engine.ready(strDetail) && strDetail == "管理命令队列待提交",
                  "升票队列：等待复制期间 readiness 继续拒绝");
        }
        engine.stop();
    }
}

void testAdminQueueMembershipHandoffValidationAndIdempotency(const fs::path &pathRoot) {
    using namespace sp::engine;
    sp::Config config = makeEngineConfig(pathRoot / "admin-queue-handoff");
    fs::remove_all(config.m_pathRoot);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};

    DistributedEngine engine(config, manualMetricsComponentsForTest());
    setAdminQueueDrainPausedForTest(engine, true);
    check(engine.start(), "handoff unit: engine starts");
    waitAdminQueueLeaderForTest(engine, "handoff unit");

    const MembershipConfView conf = engine.onMembershipConf();
    // 1) Invalid op shape -> non-retryable rejection.
    MembershipHandoffRequest invalidReq;
    invalidReq.m_strAdminOpId = "op-invalid-1";
    invalidReq.m_strOp = "unknown_op";
    invalidReq.m_vVoters = {"node-1"};
    const MembershipHandoffResponse invalidRes = engine.onHandoffMembership(invalidReq);
    check(!invalidRes.m_bAccepted && !invalidRes.m_bRetryable &&
              invalidRes.m_strErrorCode == "membership_handoff_invalid",
          "handoff unit: invalid op rejected deterministically");

    // 2) Stale expected_conf_index -> non-retryable rejection.
    MembershipHandoffRequest staleReq;
    staleReq.m_strAdminOpId = "op-stale-1";
    staleReq.m_strOp = "cluster_change_membership";
    staleReq.m_vVoters = {"node-1"};
    staleReq.m_vLearners = {"node-2"};
    staleReq.m_bHasExpectedConfIndex = true;
    staleReq.m_u64ExpectedConfIndex = conf.m_u64CommittedConfIndex + 999;
    const MembershipHandoffResponse staleRes = engine.onHandoffMembership(staleReq);
    check(!staleRes.m_bAccepted && !staleRes.m_bRetryable &&
              staleRes.m_strErrorCode == "membership_handoff_stale",
          "handoff unit: stale expected_conf_index rejected deterministically");

    // 3) Valid handoff adding learner node-2 -> accepted & proposed; replay is idempotent.
    MembershipHandoffRequest addReq;
    addReq.m_strAdminOpId = "op-handoff-add-learner";
    addReq.m_strOp = "cluster_change_membership";
    addReq.m_vVoters = {"node-1"};
    addReq.m_vLearners = {"node-2"};
    addReq.m_bHasExpectedConfIndex = conf.m_bAvailable;
    addReq.m_u64ExpectedConfIndex = conf.m_u64CommittedConfIndex;
    const MembershipHandoffResponse firstRes = engine.onHandoffMembership(addReq);
    check(firstRes.m_bAccepted && firstRes.m_u64ConfIndex > 0,
          "handoff unit: leader proposes valid handoff: " + firstRes.m_strErrorCode);

    const MembershipHandoffResponse replayRes = engine.onHandoffMembership(addReq);
    check(replayRes.m_bAccepted && replayRes.m_u64ConfIndex >= firstRes.m_u64ConfIndex,
          "handoff unit: same admin_op_id and payload is idempotent");

    // 4) Reusing admin_op_id with altered payload -> non-retryable conflict.
    MembershipHandoffRequest conflictReq = addReq;
    conflictReq.m_vLearners = {"node-3"};
    const MembershipHandoffResponse conflictRes = engine.onHandoffMembership(conflictReq);
    check(!conflictRes.m_bAccepted && !conflictRes.m_bRetryable &&
              conflictRes.m_strErrorCode == "membership_handoff_conflict",
          "handoff unit: reused admin_op_id with different target rejected as conflict");

    // 5) already_committed handoff is also recorded durably before restart.
    const MembershipConfView confNow = engine.onMembershipConf();
    MembershipHandoffRequest alreadyReq;
    alreadyReq.m_strAdminOpId = "op-handoff-already-committed";
    alreadyReq.m_strOp = "cluster_change_membership";
    alreadyReq.m_vVoters = confNow.m_vVoters;
    alreadyReq.m_vLearners = confNow.m_vLearners;
    alreadyReq.m_bHasExpectedConfIndex = true;
    alreadyReq.m_u64ExpectedConfIndex = confNow.m_u64CommittedConfIndex;
    const MembershipHandoffResponse alreadyRes = engine.onHandoffMembership(alreadyReq);
    check(alreadyRes.m_bAccepted && !alreadyRes.m_bRetryable,
          "handoff unit: already committed request accepted before restart");

    engine.stop();

    // 6) Restart durability (P2-01): admin_op_id replay/conflict detection survives engine restart.
    {
        DistributedEngine restarted(config, manualMetricsComponentsForTest());
        setAdminQueueDrainPausedForTest(restarted, true);
        check(restarted.start(), "handoff unit: engine restarts");
        waitAdminQueueLeaderForTest(restarted, "handoff unit restart");

        const MembershipHandoffResponse afterReplay = restarted.onHandoffMembership(addReq);
        check(afterReplay.m_bAccepted && !afterReplay.m_bRetryable,
              "handoff unit: same admin_op_id remains idempotent after restart: " +
                  afterReplay.m_strErrorCode);

        const MembershipHandoffResponse afterConflict = restarted.onHandoffMembership(conflictReq);
        check(!afterConflict.m_bAccepted && !afterConflict.m_bRetryable &&
                  afterConflict.m_strErrorCode == "membership_handoff_conflict",
              "handoff unit: conflicting admin_op_id rejected after restart: " +
                  afterConflict.m_strErrorCode);

        MembershipHandoffRequest alreadyConflict = alreadyReq;
        alreadyConflict.m_vLearners = {"node-9"};
        const MembershipHandoffResponse afterAlreadyConflict =
            restarted.onHandoffMembership(alreadyConflict);
        check(!afterAlreadyConflict.m_bAccepted && !afterAlreadyConflict.m_bRetryable &&
                  afterAlreadyConflict.m_strErrorCode == "membership_handoff_conflict",
              "handoff unit: already_committed admin_op_id conflict rejected after restart");

        restarted.stop();
    }
}

void testAdminQueueLocalStaleConfBlockedAndLegacyCompat(const fs::path &pathRoot) {
    using namespace sp::engine;
    sp::Config config = makeEngineConfig(pathRoot / "admin-queue-local-stale-conf");
    fs::remove_all(config.m_pathRoot);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};

    {
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        setAdminQueueDrainPausedForTest(engine, true);
        check(engine.start(), "local stale conf: engine starts");
        waitAdminQueueLeaderForTest(engine, "local stale conf");

        std::string strErr;
        const auto optConf1 = engine.changeMembership({"node-1"}, {"node-2"}, strErr);
        check(optConf1.has_value(), "local stale conf: add node-2 learner: " + strErr);
        if (!optConf1.has_value()) {
            engine.stop();
            return;
        }
        const uint64_t u64StaleIndex = *optConf1;
        for (int nWait = 0; nWait < 100; ++nWait) {
            if (engine.onMembershipConf().m_u64CommittedConfIndex >= u64StaleIndex) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }

        const auto optConf2 = engine.changeMembership({"node-1"}, {"node-2", "node-3"}, strErr);
        check(optConf2.has_value(), "local stale conf: add node-3 learner: " + strErr);
        if (!optConf2.has_value()) {
            engine.stop();
            return;
        }
        const uint64_t u64CurrentIndex = *optConf2;
        for (int nWait = 0; nWait < 100; ++nWait) {
            if (engine.onMembershipConf().m_u64CommittedConfIndex >= u64CurrentIndex) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        check(engine.onMembershipConf().m_u64CommittedConfIndex == u64CurrentIndex &&
                  u64CurrentIndex > u64StaleIndex,
              "local stale conf: conf index advanced past stale baseline");

        // 1) Stale local queue entry trying to drop node-3 must be rejected deterministically.
        const std::string strStaleCmd = sp::dumpJson(sp::Json{
            {"op", "cluster_change_membership"},
            {"voters", {"node-1"}},
            {"learners", {"node-2"}},
            {"admin_op_id", "op-local-stale-drop-node3"},
            {"expected_conf_index", u64StaleIndex}});
        check(putAdminQueueEntryForTest(engine, 1, strStaleCmd),
              "local stale conf: seed seq 1");
        drainAdminQueueOnceForTest(engine);

        const auto optDiag1 = adminQueueStatusJsonForTest(config, 1);
        check(optDiag1.has_value() &&
                  optDiag1->value("state", std::string()) == "blocked" &&
                  optDiag1->value("code", std::string()) == "membership_handoff_stale",
              "local stale conf: stale local command blocked as membership_handoff_stale");
        const MembershipConfView confAfter1 = engine.onMembershipConf();
        check(confAfter1.m_u64CommittedConfIndex == u64CurrentIndex &&
                  confAfter1.m_vLearners == std::vector<std::string>({"node-2", "node-3"}),
              "local stale conf: learner node-3 preserved and conf index unchanged");
        check(removeAdminQueueEntryAndStatusForTest(engine, 1),
              "local stale conf: clear seq 1");

        // 2) Even if target sets match current committed sets, stale expected_conf_index is rejected.
        const std::string strStaleSameSets = sp::dumpJson(sp::Json{
            {"op", "cluster_change_membership"},
            {"voters", {"node-1"}},
            {"learners", {"node-2", "node-3"}},
            {"admin_op_id", "op-local-stale-same-sets"},
            {"expected_conf_index", u64StaleIndex}});
        check(putAdminQueueEntryForTest(engine, 2, strStaleSameSets),
              "local stale conf: seed seq 2");
        drainAdminQueueOnceForTest(engine);
        const auto optDiag2 = adminQueueStatusJsonForTest(config, 2);
        check(optDiag2.has_value() &&
                  optDiag2->value("state", std::string()) == "blocked" &&
                  optDiag2->value("code", std::string()) == "membership_handoff_stale",
              "local stale conf: stale command matching current sets still blocked");
        check(removeAdminQueueEntryAndStatusForTest(engine, 2),
              "local stale conf: clear seq 2");

        // 3) Legacy queued command without expected_conf_index still executes cleanly.
        const std::string strLegacyCmd = sp::dumpJson(sp::Json{
            {"op", "cluster_change_membership"},
            {"voters", {"node-1"}},
            {"learners", {"node-2", "node-3", "node-4"}},
            {"admin_op_id", "op-local-legacy-add-node4"}});
        check(putAdminQueueEntryForTest(engine, 3, strLegacyCmd),
              "local stale conf: seed seq 3");
        setAdminQueueDrainPausedForTest(engine, false);
        (void)drainAdminQueueForTest(engine);
        check(!adminQueuePendingForTest(engine),
              "local stale conf: legacy entry without expected_conf_index drained cleanly");
        check(engine.onMembershipConf().m_vLearners ==
                  std::vector<std::string>({"node-2", "node-3", "node-4"}),
              "local stale conf: legacy entry committed learner node-4");

        engine.stop();
    }
    fs::remove_all(config.m_pathRoot);
}

int runEngineAdminQueueUnitTests(const fs::path &pathRoot) {
    testAdminQueueMembershipHandoffValidationAndIdempotency(pathRoot);
    testAdminQueueLocalStaleConfBlockedAndLegacyCompat(pathRoot);
    testAdminQueuePromotionWaitsForCatchUp(pathRoot);
    testAdminQueueDrainAndReadiness(pathRoot);
    // B4-R08 §10.1：离线管理队列的消费规则、blocked 诊断与 readiness。
    testAdminQueueConsumeOutcomes(pathRoot);
    testAdminQueueBlockedSurvivesRestart(pathRoot);
    testAdminQueueUnparseableEntryBlocks(pathRoot);
    testAdminQueueLegacyEntryCompat(pathRoot);
    testAdminQueueSuccessReplayAfterCrash(pathRoot);
    testAdminQueueFailedEntryResultIsImmutable(pathRoot);
    testAdminQueueDiagnosticRedaction(pathRoot);
    testAdminQueueOutcomeClassification();
    testAdminQueueDiagnosticLayoutAndIsolation(pathRoot);
    testAdminQueueDiagnosticPersistFailure(pathRoot);
    testAdminQueueRemoveFailureReplays(pathRoot);
    testAdminQueueRecoversAfterExternalDisposal(pathRoot);
    // §10.2：离线诊断与确认处置（inspect-admin-queue / ack-admin-queue-failure 的实现面）。
    testAdminQueueOfflineInspectAndAck(pathRoot);
    testAdminQueueOfflineAckWriteFailureKeepsState(pathRoot);
    testAdminQueueOfflineAppliedIsNotAckable(pathRoot);
    testAdminQueueOfflineRequiresStoppedService(pathRoot);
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
    return runEngineAdminQueueUnitTests(pathRoot) == 0 ? 0 : 1;
}
