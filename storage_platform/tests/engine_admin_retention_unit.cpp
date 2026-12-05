// adminop/admin_audit 保留期与 Raft 快照边界回收（引擎单测，P0-6 按域拆分，纯机械搬移）。
// 测试函数体逐字未改；共享 fixture 见 tests/support/（offline_fixtures 依次包含
// support 与 fixtures）。
#include "support/engine_unit_offline_fixtures.h"
#include "support/engine_unit_entrypoints.h"


// 核心判据（判别性）：日志压缩越过该命令后才回收；未越过时即使记录很旧、即使反复跑
// 维护轮次也不回收。时间完全不是判据——把边界比较改成"按 created_at_ms 过期"会让
// "未越过不回收"整组断言失败。
void testAdminOpRetentionBoundaryCriterion(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "adminop-retention");
    sp::Config config = makeEngineConfig(pathRoot / "adminop-retention");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "adminop 保留期：引擎启动");
    waitEngineLeader(engine, "adminop 保留期");

    constexpr uint64_t kMargin = DistributedEngine::kAdminOpReclaimSafetyMargin;
    // 远早于真实时钟：证明"按时间过期"既不是判据也不是兜底。
    const int64_t i64AncientMs = 1000;
    auto [strAdmin, strSession] = seedAdminAndSession(engine, "admin-ret", "admin-ret",
                                                      i64AncientMs, i64AncientMs + 3600000);
    const uint64_t u64OpIndex = 500;
    const std::string strCmd = cmd::encodeCreateProject(
        "proj-ret", "保留期项目",
        onlineEnv("op-ret", strAdmin, strSession, i64AncientMs));
    const std::string strFirst = applyCommandForTest(engine, strCmd, u64OpIndex);
    check(sp::parseJsonStrict(strFirst, "ret first").value("ok", false),
          "adminop 保留期：首次执行成功");
    check(reclaimApplyIndexOf(engine, "op-ret") == u64OpIndex,
          "adminop 保留期：记录携带 apply_index（边界判据的唯一依据）");
    check(metaStateForTest(engine)->getAdminAuditRecord("op-ret").has_value(),
          "adminop 保留期：审计与去重记录同时存在");

    // 未越过边界：apply_index + 余量 - 1 仍小于记录索引。跑三轮维护，一条都不删。
    for (int nRound = 0; nRound < 3; ++nRound) {
        check(reclaimAdminOpRecordsAtBoundaryForTest(
                  engine, u64OpIndex + kMargin - 1, 256) == 0,
              "adminop 保留期：边界未越过时即使记录很旧也不回收");
    }
    check(adminOpForTest(engine, "op-ret").has_value(), "adminop 保留期：未越过边界的记录仍在");
    check(reclaimTrailOf(engine, "adminop").empty(), "adminop 保留期：未回收时不写留痕");

    // apply 侧的第二道复核：即使命令被伪造/过期，只要它携带的边界不足以证明"已压缩
    // 越过"，apply 也拒绝删除（直接投喂命令，绕过 Leader 侧决策）。
    {
        const std::string strDirect = applyCommandForTest(
            engine,
            cmd::encodeReclaimAdminOp({"op-ret"}, u64OpIndex, kMargin, i64AncientMs), 800);
        const sp::Json jsDirect = sp::parseJsonStrict(strDirect, "reclaim_adminop direct");
        check(jsDirect.value("deleted", int64_t{-1}) == 0 &&
                  adminOpForTest(engine, "op-ret").has_value(),
              "adminop 保留期：apply 复核命令携带的边界不足时拒绝删除");
    }

    // 恰好越过边界：apply_index + 余量 == 上界 → 允许回收。
    check(reclaimAdminOpRecordsAtBoundaryForTest(engine, u64OpIndex + kMargin, 256) == 1,
          "adminop 保留期：日志已压缩越过该命令后回收 1 条");
    check(!adminOpForTest(engine, "op-ret").has_value(), "adminop 保留期：去重记录已删除");
    check(metaStateForTest(engine)->getAdminAuditRecord("op-ret").has_value(),
          "adminop 保留期：审计记录不受去重回收影响（保留期分别决策）");
    const std::vector<sp::Json> vTrail = reclaimTrailOf(engine, "adminop");
    check(vTrail.size() == 1 && vTrail[0].value("deleted", 0) == 1,
          "adminop 保留期：删除动作写独立族留痕（条数）");
    check(vTrail.size() == 1 &&
              vTrail[0].value("boundary_index", uint64_t{0}) == u64OpIndex + kMargin,
          "adminop 保留期：留痕携带边界证据");
    check(vTrail.size() == 1 && vTrail[0].contains("deleted_ids_digest"),
          "adminop 保留期：留痕携带被删 id 摘要（可事后核对）");

    engine.stop();
}

// 保护窗口内去重语义不变：同键同指纹仍回放缓存结果（不二次施加），异指纹仍 409。
// 判别性：把回收判据放宽到"时间到就删"会让本用例先删掉记录 → 回放变成再执行、异指纹
// 不再 409，两条断言同时失败。
void testAdminOpRetentionKeepsIdempotencyWithinProtection(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "adminop-retention-idem");
    sp::Config config = makeEngineConfig(pathRoot / "adminop-retention-idem");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "adminop 保留期幂等：引擎启动");
    waitEngineLeader(engine, "adminop 保留期幂等");

    constexpr uint64_t kMargin = DistributedEngine::kAdminOpReclaimSafetyMargin;
    const int64_t i64AncientMs = 1000;
    auto [strAdmin, strSession] = seedAdminAndSession(engine, "admin-ret-idem", "admin-ret-idem",
                                                      i64AncientMs, i64AncientMs + 3600000);
    const uint64_t u64OpIndex = 600;
    const std::string strFirst = applyCommandForTest(
        engine,
        cmd::encodeCreateProject("proj-idem-ret", "保留期幂等A",
                                 onlineEnv("op-ret-idem", strAdmin, strSession, i64AncientMs)),
        u64OpIndex);
    check(sp::parseJsonStrict(strFirst, "ret idem first").value("ok", false),
          "adminop 保留期幂等：首次执行成功");

    // 边界未越过 → 记录被保留（保护窗口内）。
    check(reclaimAdminOpRecordsAtBoundaryForTest(engine, u64OpIndex + kMargin - 1, 256) == 0,
          "adminop 保留期幂等：保护窗口内不回收");

    // 同键同指纹回放：返回同一缓存结果。
    const std::string strReplay = applyCommandForTest(
        engine,
        cmd::encodeCreateProject("proj-idem-ret", "保留期幂等A",
                                 onlineEnv("op-ret-idem", strAdmin, strSession, i64AncientMs)),
        u64OpIndex);
    check(strReplay == strFirst, "adminop 保留期幂等：保护窗口内同键同指纹回放同一结果");
    // 同键异指纹：仍 409，且不施加业务更新。
    const std::string strConflict = applyCommandForTest(
        engine,
        cmd::encodeCreateProject("proj-idem-ret-b", "保留期幂等B",
                                 onlineEnv("op-ret-idem", strAdmin, strSession, i64AncientMs)),
        u64OpIndex);
    check(sp::parseJsonStrict(strConflict, "ret idem conflict").value("code", "") ==
              "idempotency_conflict",
          "adminop 保留期幂等：保护窗口内同键异指纹仍返回 idempotency_conflict");
    check(!metaStateForTest(engine)->getProjectRecord("proj-idem-ret-b").has_value(),
          "adminop 保留期幂等：冲突请求不改状态");

    engine.stop();
}

// 回收之后的重放仍然正确（安全论证的第二层）：去重记录被边界判据回收后，同一命令在同一
// 键上重新出现时会被**重新施加**——管理命令的 apply 是确定性的（不读时钟/随机数），
// 重新施加得到同一业务状态（建项目幂等），只是首结果从 existed=false 变为 existed=true。
// 延迟到达的旧边界回收命令也删不掉被重建的记录（新记录的 apply_index 更大）。
void testAdminOpRetentionReplayAfterReclaimIsSafe(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "adminop-retention-replay");
    sp::Config config = makeEngineConfig(pathRoot / "adminop-retention-replay");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "adminop 回收后重放：引擎启动");
    waitEngineLeader(engine, "adminop 回收后重放");

    constexpr uint64_t kMargin = DistributedEngine::kAdminOpReclaimSafetyMargin;
    const int64_t i64AncientMs = 1000;
    auto [strAdmin, strSession] = seedAdminAndSession(engine, "admin-ret-replay",
                                                      "admin-ret-replay", i64AncientMs,
                                                      i64AncientMs + 3600000);
    const std::string strCmd =
        cmd::encodeCreateProject("proj-replay", "回收后重放",
                                 onlineEnv("op-ret-replay", strAdmin, strSession, i64AncientMs));
    const uint64_t u64FirstIndex = 700;
    const std::string strFirst = applyCommandForTest(engine, strCmd, u64FirstIndex);
    const sp::Json jsFirst = sp::parseJsonStrict(strFirst, "ret replay first");
    check(jsFirst.value("ok", false) && !jsFirst["response"].value("existed", true),
          "adminop 回收后重放：首次执行新建项目（existed=false）");

    check(reclaimAdminOpRecordsAtBoundaryForTest(engine, u64FirstIndex + kMargin, 256) == 1,
          "adminop 回收后重放：越过边界后记录被回收");
    check(!adminOpForTest(engine, "op-ret-replay").has_value(),
          "adminop 回收后重放：记录已不存在");

    // 同一条命令（同键同载荷）在新索引上重放：重新施加，得到同一业务状态。
    const uint64_t u64ReplayIndex = 900;
    const std::string strReplay = applyCommandForTest(engine, strCmd, u64ReplayIndex);
    const sp::Json jsReplay = sp::parseJsonStrict(strReplay, "ret replay again");
    check(jsReplay.value("ok", false),
          "adminop 回收后重放：记录缺失时重放仍正确（重新施加成功）");
    check(jsReplay["response"].value("existed", false),
          "adminop 回收后重放：重新施加得到同一状态（项目已存在）");
    check(metaStateForTest(engine)->getProjectRecord("proj-replay").has_value(),
          "adminop 回收后重放：项目仍在（无重复/无破坏）");
    check(reclaimApplyIndexOf(engine, "op-ret-replay") == u64ReplayIndex,
          "adminop 回收后重放：重放重建的记录带新的 apply_index");

    // 旧边界（第一次回收用的边界）无法删除重建后的记录：apply_index 已变大。
    check(reclaimAdminOpRecordsAtBoundaryForTest(engine, u64FirstIndex + kMargin, 256) == 0,
          "adminop 回收后重放：延迟到达的旧边界回收命令删不掉重建后的记录");
    check(adminOpForTest(engine, "op-ret-replay").has_value(),
          "adminop 回收后重放：重建的记录仍在（去重恢复保护）");

    engine.stop();
}

// 有界批：一条维护轮次最多删 nLimit 条（扫描也有上界），不会一次清空整族。
void testAdminOpRetentionBoundedBatch(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "adminop-retention-batch");
    sp::Config config = makeEngineConfig(pathRoot / "adminop-retention-batch");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "adminop 有界批：引擎启动");
    waitEngineLeader(engine, "adminop 有界批");

    constexpr uint64_t kMargin = DistributedEngine::kAdminOpReclaimSafetyMargin;
    const int64_t i64AncientMs = 1000;
    auto [strAdmin, strSession] = seedAdminAndSession(engine, "admin-ret-batch",
                                                      "admin-ret-batch", i64AncientMs,
                                                      i64AncientMs + 3600000);
    const uint64_t u64FirstIndex = 1000;
    for (uint64_t nIndex = 0; nIndex < 5; ++nIndex) {
        const std::string strId = "op-ret-batch-" + std::to_string(nIndex);
        (void)applyCommandForTest(
            engine,
            cmd::encodeCreateProject("proj-ret-batch-" + std::to_string(nIndex), "有界批",
                                     onlineEnv(strId, strAdmin, strSession, i64AncientMs)),
            u64FirstIndex + nIndex);
    }
    check(reclaimRecordCount(engine) == 5, "adminop 有界批：5 条记录待回收");
    const uint64_t u64Boundary = u64FirstIndex + 4 + kMargin;

    check(reclaimAdminOpRecordsAtBoundaryForTest(engine, u64Boundary, 2) == 2,
          "adminop 有界批：一轮最多删 nLimit 条（2）");
    check(reclaimRecordCount(engine) == 3, "adminop 有界批：剩余 3 条未删");
    check(reclaimAdminOpRecordsAtBoundaryForTest(engine, u64Boundary, 2) == 2,
          "adminop 有界批：第二轮再删 2 条");
    check(reclaimAdminOpRecordsAtBoundaryForTest(engine, u64Boundary, 2) == 1,
          "adminop 有界批：第三轮删最后 1 条");
    check(reclaimRecordCount(engine) == 0, "adminop 有界批：全部回收完成");

    engine.stop();
}

// 生产路径：边界来自 RaftNode::snapshotIndex()（快照 lastIncludedIndex）。用例真的生成
// 快照、真的抬高已应用索引，验证"没有快照/未越过余量 → 不删；越过 → 删"。
void testAdminOpReclaimUsesRaftSnapshotBoundary(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "adminop-reclaim-snapshot");
    sp::Config config = makeEngineConfig(pathRoot / "adminop-reclaim-snapshot");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    config.m_u64SnapshotThreshold = 1;  // 便于造出快照（边界 == lastApplied）
    config.m_u64SnapshotMinIntervalMs = 0;
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "adminop 边界来源：引擎启动");
    waitEngineLeader(engine, "adminop 边界来源");
    setAdminRetentionEnabledForTest(true);

    const int64_t i64Now = reclaimEpochMsNow();
    auto [strAdmin, strSession] = seedAdminAndSession(engine, "admin-snap", "admin-snap", i64Now,
                                                      i64Now + 3600000);
    const sp::engine::EngineResult resCreate = engine.adminCreateProject(
        strAdmin, strSession, "op-snapshot", "快照边界项目", "proj-snapshot");
    check(resCreate.m_nStatus == 201, "adminop 边界来源：管理命令经 Raft 施加成功");
    const uint64_t u64ApplyIndex = reclaimApplyIndexOf(engine, "op-snapshot");
    check(u64ApplyIndex > 0, "adminop 边界来源：记录携带非零 apply_index");

    // 尚无快照：snapshotIndex == 0，边界不足 → 不回收。
    check(engine.reclaimAdminOpRecords(256) == 0,
          "adminop 边界来源：无快照（日志未压缩）时不回收");
    (void)engine.maybeSnapshot();
    check(engine.reclaimAdminOpRecords(256) == 0,
          "adminop 边界来源：快照刚越过该命令但不足安全余量时不回收");
    check(adminOpForTest(engine, "op-snapshot").has_value(),
          "adminop 边界来源：记录仍在");

    // 抬高已应用索引后重新快照：边界越过 apply_index + 安全余量 → 回收。
    const uint64_t u64Margin = DistributedEngine::kAdminOpReclaimSafetyMargin;
    for (uint64_t nStep = 0; nStep < u64Margin + 8; ++nStep) {
        (void)commitForTest(engine, cmd::encodeDeleteIdempotency("filler", "k", 0));
    }
    (void)engine.maybeSnapshot();
    check(engine.reclaimAdminOpRecords(256) == 1,
          "adminop 边界来源：快照越过 apply_index+余量后回收");
    check(!adminOpForTest(engine, "op-snapshot").has_value(),
          "adminop 边界来源：生产路径确实删除了记录");

    setAdminRetentionEnabledForTest(false);

    engine.stop();
}

// 快照往返：apply_index 随记录进快照并原样恢复，回收判据在恢复后仍然成立。
// 运维闸门：默认关闭时，即使边界已越过安全余量也**一条都不删**（滚动升级期间不得提交
// 回收命令——旧二进制同样上报 cv=3，未知 op 会让尚未升级的节点 fail-stop）。
void testAdminRetentionGateDefaultsOff(const fs::path &pathRoot) {
    using namespace sp::engine;
    setAdminRetentionEnabledForTest(false);  // 显式复位：与用例执行顺序无关
    fs::remove_all(pathRoot / "adminop-retention-gate");
    sp::Config config = makeEngineConfig(pathRoot / "adminop-retention-gate");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    config.m_u64SnapshotThreshold = 1;
    config.m_u64SnapshotMinIntervalMs = 0;
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "保留期闸门：引擎启动");
    waitEngineLeader(engine, "保留期闸门");

    const int64_t i64Now = reclaimEpochMsNow();
    auto [strAdmin, strSession] = seedAdminAndSession(engine, "admin-gate", "admin-gate", i64Now,
                                                      i64Now + 3600000);
    const sp::engine::EngineResult resCreate = engine.adminCreateProject(
        strAdmin, strSession, "op-gate", "闸门项目", "proj-gate");
    check(resCreate.m_nStatus == 201, "保留期闸门：管理命令施加成功");
    check(reclaimApplyIndexOf(engine, "op-gate") > 0, "保留期闸门：记录携带 apply_index");
    const uint64_t u64Margin = DistributedEngine::kAdminOpReclaimSafetyMargin;
    for (uint64_t nStep = 0; nStep < u64Margin + 8; ++nStep) {
        (void)commitForTest(engine, cmd::encodeDeleteIdempotency("filler", "gate", 0));
    }
    (void)engine.maybeSnapshot();  // 边界已越过 apply_index + 余量

    check(engine.reclaimAdminOpRecords(256) == 0,
          "保留期闸门：默认关闭时不得提交回收命令（哪怕边界已越过）");
    check(adminOpForTest(engine, "op-gate").has_value(),
          "保留期闸门：默认关闭时记录原样保留");

    setAdminRetentionEnabledForTest(true);
    check(engine.reclaimAdminOpRecords(256) == 1,
          "保留期闸门：显式打开 ADMIN_RETENTION_ENABLED=1 后按边界回收");
    check(!adminOpForTest(engine, "op-gate").has_value(),
          "保留期闸门：打开后确实删除");
    setAdminRetentionEnabledForTest(false);
    engine.stop();
}

void testAdminOpReclaimCriterionSurvivesSnapshotRestore(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "adminop-reclaim-restore");
    sp::Config config = makeEngineConfig(pathRoot / "adminop-reclaim-restore");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    config.m_u64SnapshotThreshold = 1;
    config.m_u64SnapshotMinIntervalMs = 0;

    uint64_t u64ApplyIndex = 0;
    {
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), "adminop 快照往返：引擎启动");
        waitEngineLeader(engine, "adminop 快照往返");
        const int64_t i64Now = reclaimEpochMsNow();
        auto [strAdmin, strSession] = seedAdminAndSession(engine, "admin-rest", "admin-rest",
                                                          i64Now, i64Now + 3600000);
        const sp::engine::EngineResult resCreate = engine.adminCreateProject(
            strAdmin, strSession, "op-restore", "快照往返项目", "proj-restore");
        check(resCreate.m_nStatus == 201, "adminop 快照往返：管理命令施加成功");
        u64ApplyIndex = reclaimApplyIndexOf(engine, "op-restore");
        check(u64ApplyIndex > 0, "adminop 快照往返：记录携带 apply_index");
        (void)engine.maybeSnapshot();  // 记录随快照落盘
        engine.stop();
    }
    {
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), "adminop 快照往返：重启引擎");
        waitEngineLeader(engine, "adminop 快照往返重启");
        setAdminRetentionEnabledForTest(true);
        check(adminOpForTest(engine, "op-restore").has_value(),
              "adminop 快照往返：去重记录随快照恢复");
        check(reclaimApplyIndexOf(engine, "op-restore") == u64ApplyIndex,
              "adminop 快照往返：apply_index 原样保留（判据依据不丢）");
        check(engine.reclaimAdminOpRecords(256) == 0,
              "adminop 快照往返：恢复后的边界仍不足安全余量时不回收");
        const uint64_t u64Margin = DistributedEngine::kAdminOpReclaimSafetyMargin;
        for (uint64_t nStep = 0; nStep < u64Margin + 8; ++nStep) {
            (void)commitForTest(engine, cmd::encodeDeleteIdempotency("filler", "key", 0));
        }
        (void)engine.maybeSnapshot();
        check(engine.reclaimAdminOpRecords(256) == 1,
              "adminop 快照往返后回收判据仍成立（越过边界即回收）");
        check(!adminOpForTest(engine, "op-restore").has_value(),
              "adminop 快照往返：回收生效");
        setAdminRetentionEnabledForTest(false);
        engine.stop();
    }
}

// admin_audit/ 的显式保留期：默认（0）一条不删；显式窗口内过期才删，删除留痕写独立族，
// 未过期保留，且不碰 adminop/ 去重记录（两者分别决策）。
void testAdminAuditRetentionExplicitWindow(const fs::path &pathRoot) {
    using namespace sp::engine;
    setAdminRetentionEnabledForTest(true);  // 生产路径闸门
    constexpr int64_t kAncientMs = 1000;
    // 阶段一：默认配置（ADMIN_AUDIT_RETENTION_DAYS 未设 = 0）→ 不回收。
    {
        const fs::path pathOff = pathRoot / "admin-audit-retention-off";
        fs::remove_all(pathOff);
        sp::Config config = makeEngineConfig(pathOff);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1"};
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), "审计保留期：未配置时引擎启动");
        waitEngineLeader(engine, "审计保留期未配置");
        for (uint64_t nIndex = 0; nIndex < 3; ++nIndex) {
            const std::string strId = "op-audit-off-" + std::to_string(nIndex);
            (void)applyCommandForTest(
                engine,
                cmd::encodeCreateProject("proj-audit-off-" + std::to_string(nIndex), "审计",
                                         reclaimOfflineEnv(strId, kAncientMs)),
                1100 + nIndex);
        }
        check(engine.pruneAdminAuditRecords(256) == 0,
              "审计保留期：配置为不回收时一条不删");
        check(metaStateForTest(engine)->getAdminAuditRecord("op-audit-off-0").has_value(),
              "审计保留期：未配置时审计记录仍在");
        check(sp::Metrics::instance().render().find("sp_admin_audit_retention_days 0") !=
                  std::string::npos,
              "审计保留期：指标暴露保留天数为 0（不回收）");
        engine.stop();
    }
    // 阶段二：显式 1 天窗口 → 过期删、未过期留、留痕、去重记录不动。
    {
        const fs::path pathOn = pathRoot / "admin-audit-retention-on";
        fs::remove_all(pathOn);
        sp::Config config = makeEngineConfig(pathOn);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1"};
        config.m_nAdminAuditRetentionDays = 1;
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), "审计保留期：显式 1 天窗口引擎启动");
        waitEngineLeader(engine, "审计保留期显式窗口");
        for (uint64_t nIndex = 0; nIndex < 3; ++nIndex) {
            const std::string strId = "op-audit-old-" + std::to_string(nIndex);
            (void)applyCommandForTest(
                engine,
                cmd::encodeCreateProject("proj-audit-old-" + std::to_string(nIndex), "旧审计",
                                         reclaimOfflineEnv(strId, kAncientMs)),
                1200 + nIndex);
        }
        const int64_t i64FreshMs = reclaimEpochMsNow();
        (void)applyCommandForTest(
            engine,
            cmd::encodeCreateProject("proj-audit-fresh", "新审计",
                                     reclaimOfflineEnv("op-audit-fresh", i64FreshMs)),
            1210);
        // 有界批：一轮最多删 nLimit 条，剩下的下一轮继续。
        check(engine.pruneAdminAuditRecords(2) == 2,
              "审计保留期：一轮最多删 nLimit 条（2）");
        check(engine.pruneAdminAuditRecords(256) == 1,
              "审计保留期：下一轮删掉剩余过期条目（1 条）");
        check(!metaStateForTest(engine)->getAdminAuditRecord("op-audit-old-0").has_value(),
              "审计保留期：过期审计已删除");
        check(metaStateForTest(engine)->getAdminAuditRecord("op-audit-fresh").has_value(),
              "审计保留期：未过期审计保留");
        check(adminOpForTest(engine, "op-audit-old-0").has_value(),
              "审计保留期：去重记录不受审计回收影响（分别决策）");
        const std::vector<sp::Json> vTrail = reclaimTrailOf(engine, "admin_audit");
        int64_t i64TrailDeleted = 0;
        for (const sp::Json &jsTrail : vTrail) {
            i64TrailDeleted += jsTrail.value("deleted", int64_t{0});
        }
        check(vTrail.size() == 2 && i64TrailDeleted == 3,
              "审计保留期：删除动作写独立族留痕（每条命令一条、合计 3 条）");
        check(!vTrail.empty() && vTrail[0].value("retention_days", int64_t{0}) == 1 &&
                  vTrail[0].value("cutoff_ms", int64_t{0}) > 0,
              "审计保留期：留痕携带保留天数与截断时刻");
        // 精确截断（测试钩子注入时刻）：截断早于新鲜记录 → 一条都不删。
        check(pruneAdminAuditRecordsAtCutoffForTest(engine, i64FreshMs - 1, 256) == 0,
              "审计保留期：截断时刻之前的记录不被删除");
        engine.stop();
    }
}

// 指标语义：回收成功计数、失败计数；查询失败不得报 0（eligible 输出 NaN）。
void testAdminReclaimMetricsSemantics(const fs::path &pathRoot) {
    using namespace sp::engine;
    setAdminRetentionEnabledForTest(true);  // 生产路径闸门
    fs::remove_all(pathRoot / "admin-reclaim-metrics");
    sp::Config config = makeEngineConfig(pathRoot / "admin-reclaim-metrics");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    config.m_nAdminAuditRetentionDays = 1;
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "回收指标：引擎启动");
    waitEngineLeader(engine, "回收指标");
    // 一次性 batch 失败必须由本次同步提交消费；后台 apply 重试会先恢复已提交日志。
    stopEngineBackgroundForTest(engine);

    constexpr uint64_t kMargin = DistributedEngine::kAdminOpReclaimSafetyMargin;
    const int64_t i64AncientMs = 1000;
    auto [strAdmin, strSession] = seedAdminAndSession(engine, "admin-metric", "admin-metric",
                                                      i64AncientMs, i64AncientMs + 3600000);
    const uint64_t u64OpIndex = 1300;
    (void)applyCommandForTest(
        engine,
        cmd::encodeCreateProject("proj-metric", "指标项目",
                                 onlineEnv("op-metric", strAdmin, strSession, i64AncientMs)),
        u64OpIndex);
    const int64_t i64ReclaimedBefore = reclaimMetricValue("sp_adminop_reclaimed_total");
    check(reclaimAdminOpRecordsAtBoundaryForTest(engine, u64OpIndex + kMargin, 256) == 1,
          "回收指标：成功回收 1 条");
    check(reclaimMetricValue("sp_adminop_reclaimed_total") == i64ReclaimedBefore + 1,
          "回收指标：sp_adminop_reclaimed_total 按回收条数递增");

    // 审计回收计数（同一条命令同时验证审计侧指标）。
    const int64_t i64AuditBefore = reclaimMetricValue("sp_admin_audit_reclaimed_total");
    check(engine.pruneAdminAuditRecords(256) == 1, "回收指标：审计回收 1 条");
    check(reclaimMetricValue("sp_admin_audit_reclaimed_total") == i64AuditBefore + 1,
          "回收指标：sp_admin_audit_reclaimed_total 按回收条数递增");

    // 查询失败：eligible 不得报 0（NaN）+ 失败计数。
    const int64_t i64FailedBefore = reclaimMetricValue("sp_adminop_reclaim_failed_total");
    metaStateForTest(engine)->failNextScanForTest();
    check(reclaimAdminOpRecordsAtBoundaryForTest(engine, u64OpIndex + kMargin + 100, 256) == 0,
          "回收指标：扫描失败时本轮不回收");
    check(sp::Metrics::instance().render().find("sp_adminop_reclaim_eligible NaN") !=
              std::string::npos,
          "回收指标：扫描失败时 eligible 输出 NaN（不得报 0）");
    check(reclaimMetricValue("sp_adminop_reclaim_failed_total") == i64FailedBefore + 1,
          "回收指标：扫描失败计入失败计数");

    // 提交失败（落盘失败）：同样计入失败计数，且不冒充成功。
    (void)applyCommandForTest(
        engine,
        cmd::encodeCreateProject("proj-metric-2", "指标项目2",
                                 onlineEnv("op-metric-2", strAdmin, strSession, i64AncientMs)),
        u64OpIndex + 10);
    const int64_t i64FailedBeforeBatch = reclaimMetricValue("sp_adminop_reclaim_failed_total");
    metaStateForTest(engine)->failNextBatchForTest();
    check(reclaimAdminOpRecordsAtBoundaryForTest(engine, u64OpIndex + kMargin + 200, 256) == 0,
          "回收指标：落盘失败时不回收（不冒充成功）");
    check(reclaimMetricValue("sp_adminop_reclaim_failed_total") == i64FailedBeforeBatch + 1,
          "回收指标：落盘失败计入失败计数");
    check(metaStateForTest(engine)->getAdminOpRecord("op-metric-2").has_value(),
          "回收指标：失败批次保留原记录");
    check(raftApplyCommittedForTest(engine), "回收指标：已提交日志可在下一轮安全重放");
    check(!metaStateForTest(engine)->getAdminOpRecord("op-metric-2").has_value(),
          "回收指标：重放后完成原回收命令");

    engine.stop();
}

int runEngineAdminRetentionUnitTests(const fs::path &pathRoot) {
    // §5.9.4 遗留：adminop/ 的边界判据回收、admin_audit/ 的显式保留期回收。
    testAdminOpRetentionBoundaryCriterion(pathRoot);
    testAdminOpRetentionKeepsIdempotencyWithinProtection(pathRoot);
    testAdminOpRetentionReplayAfterReclaimIsSafe(pathRoot);
    testAdminOpRetentionBoundedBatch(pathRoot);
    testAdminOpReclaimUsesRaftSnapshotBoundary(pathRoot);
    testAdminRetentionGateDefaultsOff(pathRoot);
    testAdminOpReclaimCriterionSurvivesSnapshotRestore(pathRoot);
    testAdminAuditRetentionExplicitWindow(pathRoot);
    testAdminReclaimMetricsSemantics(pathRoot);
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
    return runEngineAdminRetentionUnitTests(pathRoot) == 0 ? 0 : 1;
}
