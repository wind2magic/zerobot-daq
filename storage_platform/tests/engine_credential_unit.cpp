// 批量撤销因果顺序、令牌形状与会话水位（引擎单测，P0-6 按域拆分，纯机械搬移）。
// 测试函数体逐字未改；共享 fixture 见 tests/support/（offline_fixtures 依次包含
// support 与 fixtures）。
#include "support/engine_unit_offline_fixtures.h"
#include "support/engine_unit_entrypoints.h"


// §4 矩阵 R05 行（头号判别用例）：签发时间 2000、撤销 apply 携带 now_ms 1000。
// 判别性：把撤销判定改回"比签发时间"→「撤销后拒绝」断言失败；把索引判定改成 >=（或漏掉
// legacy 分支）→「撤销后签发可用」断言失败。
void testCredentialOrderR05RevokeBeforeIssue(const fs::path &pathRoot) {
    using namespace sp::engine;

    // ① 缺陷现场（标记未启用）：旧判定按墙钟比较，签发时间 2000 晚于水位 1000，撤销后仍有效。
    fs::remove_all(pathRoot / "cred-order-r05-old");
    {
        sp::Config configOld = makeEngineConfig(pathRoot / "cred-order-r05-old");
        configOld.m_strNodeId = "node-1";
        configOld.m_vClusterNodes = {"node-1"};
        DistributedEngine engineOld(configOld, manualMetricsComponentsForTest());
        check(engineOld.start(), "R05：旧语义引擎启动");
        waitEngineLeader(engineOld, "R05 旧语义");
        const std::string strProject = "proj-r05-old";
        (void)applyCommandForTest(engineOld, cmd::encodeCreateProject(
                                                 strProject, "R05 old",
                                                 offlineOrderEnv("op-r05-old-proj", 1000)));
        const std::string strPlain = "r05-old-plain";
        const std::string strDigest = sp::tokenDigest(strPlain);
        (void)orderIssueToken(engineOld, "op-r05-old-tok", strDigest, strProject, true, 2000);
        const std::string strRevokeOld = applyCommandForTest(
            engineOld, cmd::encodeRevokeAllTokens(strProject,
                                                 offlineOrderEnv("op-r05-old-revoke", 1000)));
        check(sp::parseJsonStrict(strRevokeOld, "revoke old").value("ok", false),
              "R05：旧语义撤销成功");
        check(!credentialOrderOnForTest(engineOld), "R05：旧语义引擎未启用顺序标记");
        check(!orderTokenForTest(engineOld, strDigest).contains("issued_index"),
              "R05：未启用时不写 issued_index（旧形状不变）");
        check(engineOld.authenticate(strPlain, false).m_nStatus == 200,
              "R05：旧实现比墙钟 → 签发时间 2000 的令牌在 now_ms 1000 的撤销后仍返回 200（缺陷现场）");
        engineOld.stop();
    }

    // ② 新规则（标记启用）：同样的「签发 2000 / 撤销 1000」，撤销后鉴权必须拒绝。
    fs::remove_all(pathRoot / "cred-order-r05-new");
    sp::Config config = makeEngineConfig(pathRoot / "cred-order-r05-new");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "R05：顺序语义引擎启动");
    waitEngineLeader(engine, "R05 顺序语义");
    const std::string strEnable = applyCommandForTest(
        engine, cmd::encodeEnableCredentialOrderV1(offlineOrderEnv("op-r05-enable", 1000)));
    check(sp::parseJsonStrict(strEnable, "enable order").value("ok", false),
          "R05：credential_order_v1 启用命令 apply 成功");
    check(credentialOrderOnForTest(engine), "R05：标记已写入 meta CF（feature/credential_order_v1）");

    const std::string strProject = "proj-r05-new";
    (void)applyCommandForTest(engine, cmd::encodeCreateProject(
                                         strProject, "R05 new",
                                         offlineOrderEnv("op-r05-proj", 1000)));
    const std::string strPlain = "r05-new-plain";
    const std::string strDigest = sp::tokenDigest(strPlain);
    (void)orderIssueToken(engine, "op-r05-tok", strDigest, strProject, true, 2000);
    const uint64_t u64IssuedIndex =
        orderTokenForTest(engine, strDigest).value("issued_index", uint64_t{0});
    check(u64IssuedIndex > 0, "R05：apply 给令牌补了非零 issued_index（不信任命令自报字段）");
    const std::string strRevoke = applyCommandForTest(
        engine, cmd::encodeRevokeAllTokens(strProject, offlineOrderEnv("op-r05-revoke", 1000)));
    check(sp::parseJsonStrict(strRevoke, "revoke new").value("ok", false), "R05：撤销命令成功");
    const sp::Json jsWater = orderTokenWaterForTest(engine, strProject);
    const uint64_t u64Water = jsWater.value("revoked_through_index", uint64_t{0});
    check(u64Water >= u64IssuedIndex,
          "R05：撤销水位 revoked_through_index=" + std::to_string(u64Water) +
              " 覆盖签发索引 " + std::to_string(u64IssuedIndex));
    check(jsWater.value("revoked_at_ms", int64_t{0}) == 1000,
          "R05：旧墙钟字段仍按命令携带的 now_ms 记录（展示/legacy 范围辨认）");
    check(engine.authenticate(strPlain, false).m_nStatus == 401,
          "R05：撤销后鉴权拒绝（签发时间 2000 不敌 apply 顺序）");

    // ③ 撤销之后新签发：即使命令携带的 issued_at 比墙钟水位更早，顺序索引更大即有效。
    const std::string strNewPlain = "r05-new-plain-2";
    (void)orderIssueToken(engine, "op-r05-tok-2", sp::tokenDigest(strNewPlain), strProject, true,
                          900);
    check(orderTokenForTest(engine, sp::tokenDigest(strNewPlain))
                  .value("issued_index", uint64_t{0}) > u64Water,
          "R05：撤销后签发的凭据索引大于水位");
    check(engine.authenticate(strNewPlain, false).m_nStatus == 200,
          "R05：撤销后签发的令牌可用（墙钟更早也不影响）");
    engine.stop();
}

// §7.1 顺序语义：撤销前签发被拒、撤销后签发可用；同一时刻多命令交错按 apply 顺序裁决；
// 管理员操作者复核（verifyAdminOperator）走同一判定；会话侧同理。
// 判别性：把 any 判定改成"比 created_at/issued_at"→ 交错用例失败；verifyAdminOperator 另写
// 一套判据（不查水位）→「操作者会话被撤销后管理命令被拒」断言失败。
void testCredentialOrderSequenceSemantics(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "cred-order-seq");
    sp::Config config = makeEngineConfig(pathRoot / "cred-order-seq");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "顺序语义：引擎启动");
    waitEngineLeader(engine, "顺序语义");
    (void)applyCommandForTest(
        engine, cmd::encodeEnableCredentialOrderV1(offlineOrderEnv("op-seq-enable", 500)));
    check(credentialOrderOnForTest(engine), "顺序语义：标记已启用");

    const std::string strProject = "proj-seq";
    (void)applyCommandForTest(engine, cmd::encodeCreateProject(
                                         strProject, "顺序项目",
                                         offlineOrderEnv("op-seq-proj", 500)));

    // ① 令牌交错：A、B 在撤销之前签发，C 在其后；撤销命令携带的 now_ms 与前两条的
    //    issued_at 相同（"同一时刻"），先后只能由 apply 索引决定。
    const std::string strA = "seq-plain-a";
    const std::string strB = "seq-plain-b";
    const std::string strC = "seq-plain-c";
    (void)orderIssueToken(engine, "op-seq-tok-a", sp::tokenDigest(strA), strProject, true, 500);
    (void)orderIssueToken(engine, "op-seq-tok-b", sp::tokenDigest(strB), strProject, true, 500);
    (void)applyCommandForTest(engine, cmd::encodeRevokeAllTokens(
                                         strProject, offlineOrderEnv("op-seq-revoke-1", 500)));
    (void)orderIssueToken(engine, "op-seq-tok-c", sp::tokenDigest(strC), strProject, true, 500);
    check(engine.authenticate(strA, false).m_nStatus == 401, "顺序语义：撤销前签发的 A 被拒");
    check(engine.authenticate(strB, false).m_nStatus == 401, "顺序语义：撤销前签发的 B 被拒");
    check(engine.authenticate(strC, false).m_nStatus == 200, "顺序语义：撤销后签发的 C 可用");
    // 第二次撤销覆盖它之前签发的 C，A/B 保持拒绝。
    (void)applyCommandForTest(engine, cmd::encodeRevokeAllTokens(
                                         strProject, offlineOrderEnv("op-seq-revoke-2", 500)));
    check(engine.authenticate(strC, false).m_nStatus == 401,
          "顺序语义：第二次撤销覆盖其之前签发的 C");
    check(engine.authenticate(strA, false).m_nStatus == 401,
          "顺序语义：重复撤销不改变更早的拒绝");

    // ② 会话侧：revoke_user_sessions 之前创建的会话被拒，之后新建的可用。
    const int64_t i64Now = orderRealNowMs();
    auto [strUser, strSessionOld] =
        seedAdminAndSession(engine, "user-seq", "user-seq", i64Now, i64Now + 3600000);
    check(engine.webSession(strSessionOld).m_nStatus == 200, "顺序语义：撤销前会话有效");
    const sp::Json jsSessionOld = orderSessionForTest(engine, strSessionOld);
    check(jsSessionOld.value("created_index", uint64_t{0}) > 0,
          "顺序语义：会话创建由 apply 补 created_index");
    (void)applyCommandForTest(engine, cmd::encodeRevokeUserSessions(
                                         strUser, offlineOrderEnv("op-seq-revoke-sess", i64Now)));
    const uint64_t u64SessionWater =
        orderSessionWaterForTest(engine, strUser).value("revoked_through_index", uint64_t{0});
    check(u64SessionWater >= jsSessionOld.value("created_index", uint64_t{0}),
          "顺序语义：会话撤销水位覆盖既有会话的创建索引");
    check(engine.webSession(strSessionOld).m_nStatus == 401,
          "顺序语义：撤销之前创建的会话被拒");
    const std::string strSessionNew = sp::sha256Hex("ws-user-seq-new");
    (void)applyCommandForTest(engine, cmd::encodeCreateWebSession(
                                         strSessionNew, strUser, "", "browser", "metadata,transfer",
                                         i64Now, i64Now + 3600000,
                                         sp::sha256Hex("csrf-user-seq-new")));
    check(engine.webSession(strSessionNew).m_nStatus == 200, "顺序语义：撤销后新建的会话可用");

    // ③ 管理员操作者复核：新建的（有效）会话可以驱动管理命令；该会话被撤销后，同一条
    //    管理命令必须在 apply 内被 verifyAdminOperator 拒绝（与 webSession 同一判定）。
    const std::string strAdminOk = applyCommandForTest(
        engine, cmd::encodeCreateProject("proj-seq-2", "第二项目",
                                         onlineEnv("op-seq-admin-ok", strUser, strSessionNew,
                                                   i64Now)));
    check(sp::parseJsonStrict(strAdminOk, "admin ok").value("ok", false),
          "顺序语义：有效管理员会话可以驱动管理命令");
    (void)applyCommandForTest(engine, cmd::encodeRevokeUserSessions(
                                         strUser, offlineOrderEnv("op-seq-revoke-sess-2", i64Now)));
    const std::string strAdminRejected = applyCommandForTest(
        engine, cmd::encodeCreateProject("proj-seq-3", "第三项目",
                                         onlineEnv("op-seq-admin-rejected", strUser,
                                                   strSessionNew, i64Now)));
    check(!sp::parseJsonStrict(strAdminRejected, "admin rejected").value("ok", true),
          "顺序语义：操作者会话被撤销后管理命令被拒（verifyAdminOperator 用同一判定）");

    engine.stop();
}

// §7.1:1 + §7.2 幂等签发：复用幂等结果**不得**把旧凭据改成新索引——旧凭据必须仍按旧索引
// 被撤销。判别性：在 apply 里无条件用当前 u64Index 覆盖 issued_index →「重放不把旧凭据改成
// 新索引」与「重放后仍被撤销」两条断言同时失败。
void testCredentialOrderIdempotentIssueKeepsIndex(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "cred-order-idem");
    sp::Config config = makeEngineConfig(pathRoot / "cred-order-idem");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "幂等签发：引擎启动");
    waitEngineLeader(engine, "幂等签发");
    (void)applyCommandForTest(
        engine, cmd::encodeEnableCredentialOrderV1(offlineOrderEnv("op-idem-enable", 500)));

    const std::string strProject = "proj-idem-order";
    (void)applyCommandForTest(engine, cmd::encodeCreateProject(
                                         strProject, "幂等项目",
                                         offlineOrderEnv("op-idem-proj", 500)));
    const std::string strPlain = "idem-order-plain";
    const std::string strDigest = sp::tokenDigest(strPlain);
    const std::string strIssueCmd =
        cmd::encodePutTokenAdmin(strDigest,
                                 sp::dumpJson({{"project_id", strProject},
                                               {"can_write", 1},
                                               {"issued_at", 1000}}),
                                 offlineOrderEnv("op-idem-issue", 1000));
    const std::string strFirst = applyCommandForTest(engine, strIssueCmd);
    check(sp::parseJsonStrict(strFirst, "first issue").value("ok", false), "幂等签发：首次签发成功");
    const uint64_t u64IssuedIndex =
        orderTokenForTest(engine, strDigest).value("issued_index", uint64_t{0});
    check(u64IssuedIndex > 0, "幂等签发：apply 补上了 issued_index");

    (void)applyCommandForTest(engine, cmd::encodeRevokeAllTokens(
                                         strProject, offlineOrderEnv("op-idem-revoke", 500)));
    const uint64_t u64Water =
        orderTokenWaterForTest(engine, strProject).value("revoked_through_index", uint64_t{0});
    check(u64Water >= u64IssuedIndex, "幂等签发：撤销水位覆盖签发索引");
    check(engine.authenticate(strPlain, false).m_nStatus == 401, "幂等签发：撤销后令牌被拒");

    // 同一 admin_op_id 重放：返回缓存结果，**不**执行签发分支。
    const std::string strReplay = applyCommandForTest(engine, strIssueCmd);
    check(strReplay == strFirst, "幂等签发：同 admin_op_id 重放返回缓存结果（逐字节相同）");
    check(orderTokenForTest(engine, strDigest).value("issued_index", uint64_t{0}) == u64IssuedIndex,
          "幂等签发：重放不把旧凭据改成新索引");
    check(engine.authenticate(strPlain, false).m_nStatus == 401,
          "幂等签发：重放后旧凭据仍按旧索引被撤销");

    // 换新 admin_op_id 再次签发同一摘要：同一凭据保留原索引（不得借"重签发"越过撤销水位）。
    (void)applyCommandForTest(
        engine, cmd::encodePutTokenAdmin(strDigest,
                                         sp::dumpJson({{"project_id", strProject},
                                                       {"can_write", 1},
                                                       {"issued_at", 1000}}),
                                         offlineOrderEnv("op-idem-reissue", 1000)));
    check(orderTokenForTest(engine, strDigest).value("issued_index", uint64_t{0}) == u64IssuedIndex,
          "幂等签发：换 op_id 重签发同一摘要仍保留原索引");
    check(engine.authenticate(strPlain, false).m_nStatus == 401,
          "幂等签发：同一摘要不会因重签发而复活");
    engine.stop();
}

// §7.1:3 禁用/启用：禁用用户**同批**推进会话顺序水位；重新启用**不能复活**此前会话。
// 判别性：禁用不推进顺序水位 →「禁用后既有会话失效」失败；重新启用清零水位 →
//「重启用不复活」失败。
void testCredentialOrderDisableDoesNotRevive(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "cred-order-disable");
    sp::Config config = makeEngineConfig(pathRoot / "cred-order-disable");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "禁用/启用：引擎启动");
    waitEngineLeader(engine, "禁用/启用");
    (void)applyCommandForTest(
        engine, cmd::encodeEnableCredentialOrderV1(offlineOrderEnv("op-do-enable", 500)));

    const int64_t i64Now = orderRealNowMs();
    auto [strAdmin, strAdminSession] =
        seedAdminAndSession(engine, "admin-do", "admin-do", i64Now, i64Now + 3600000);
    auto [strTarget, strTargetSession] =
        seedAdminAndSession(engine, "user-do", "user-do", i64Now - 1000, i64Now + 3600000);
    check(engine.webSession(strTargetSession).m_nStatus == 200, "禁用/启用：禁用前会话有效");

    const std::string strDisable = applyCommandForTest(
        engine, cmd::encodeSetWebUserDisabled(
                    strTarget, true, onlineEnv("op-do-disable", strAdmin, strAdminSession, i64Now)));
    check(sp::parseJsonStrict(strDisable, "disable").value("ok", false), "禁用/启用：禁用成功");
    const sp::Json jsWater = orderSessionWaterForTest(engine, strTarget);
    const uint64_t u64Water = jsWater.value("revoked_through_index", uint64_t{0});
    check(u64Water > 0, "禁用/启用：禁用**同批**推进了会话顺序水位");
    check(u64Water >= orderSessionForTest(engine, strTargetSession)
                          .value("created_index", uint64_t{0}),
          "禁用/启用：水位覆盖禁用前已存在会话的创建索引");
    check(engine.webSession(strTargetSession).m_nStatus == 401, "禁用/启用：禁用后既有会话立即失效");

    const std::string strEnable = applyCommandForTest(
        engine, cmd::encodeSetWebUserDisabled(
                    strTarget, false, onlineEnv("op-do-enable-user", strAdmin, strAdminSession,
                                                i64Now)));
    check(sp::parseJsonStrict(strEnable, "reenable").value("ok", false), "禁用/启用：重新启用成功");
    check(orderSessionWaterForTest(engine, strTarget).value("revoked_through_index", uint64_t{0}) ==
              u64Water,
          "禁用/启用：重新启用不回退也不推进水位（单调）");
    check(engine.webSession(strTargetSession).m_nStatus == 401,
          "禁用/启用：重新启用不复活此前会话");

    // 重新启用后新建的会话（索引大于水位）可用。
    const std::string strFreshSession = sp::sha256Hex("ws-user-do-fresh");
    (void)applyCommandForTest(engine, cmd::encodeCreateWebSession(
                                         strFreshSession, strTarget, "", "browser",
                                         "metadata,transfer", i64Now, i64Now + 3600000,
                                         sp::sha256Hex("csrf-user-do-fresh")));
    check(engine.webSession(strFreshSession).m_nStatus == 200,
          "禁用/启用：重新启用后新建会话可用");
    engine.stop();
}

// §7.2 旧状态迁移（两条）+ 迁移不复活已撤销/禁用/过期/无授权凭据。
// 判别性：把 legacy（无索引）分支改成"直接放行"→「有旧水位时拒绝」失败；改成"一律拒绝"→
// 「无旧水位时可用」失败；把新凭据也拿旧墙钟水位比较→「旧墙钟水位不得误杀新凭据」失败。
void testCredentialOrderLegacyMigration(const fs::path &pathRoot) {
    using namespace sp::engine;

    // ① 目标范围**已有旧撤销水位**：该范围内所有未带顺序索引的凭据被拒绝（保守迁移）。
    fs::remove_all(pathRoot / "cred-order-legacy-water");
    {
        sp::Config config = makeEngineConfig(pathRoot / "cred-order-legacy-water");
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1"};
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), "legacy 迁移①：引擎启动");
        waitEngineLeader(engine, "legacy 迁移①");
        const std::string strProject = "proj-legacy-water";
        (void)applyCommandForTest(engine, cmd::encodeCreateProject(
                                             strProject, "legacy",
                                             offlineOrderEnv("op-lw-proj", 1000)));
        const std::string strOldPlain = "lw-old-plain";
        const std::string strNewPlain = "lw-new-plain";
        (void)orderIssueToken(engine, "op-lw-tok-old", sp::tokenDigest(strOldPlain), strProject,
                              true, 1000);
        (void)applyCommandForTest(engine, cmd::encodeRevokeAllTokens(
                                             strProject, offlineOrderEnv("op-lw-revoke", 1500)));
        // 撤销之后签发、但仍是 legacy（标记未启用，没有顺序索引）的令牌。
        (void)orderIssueToken(engine, "op-lw-tok-new", sp::tokenDigest(strNewPlain), strProject,
                              true, 2000);
        check(engine.authenticate(strNewPlain, false).m_nStatus == 200,
              "legacy 迁移①：旧语义下「晚于水位」的 legacy 令牌可用");
        check(!orderTokenForTest(engine, sp::tokenDigest(strNewPlain)).contains("issued_index"),
              "legacy 迁移①：启用前签发的令牌没有顺序索引");

        (void)applyCommandForTest(
            engine, cmd::encodeEnableCredentialOrderV1(offlineOrderEnv("op-lw-enable", 2000)));
        check(credentialOrderOnForTest(engine), "legacy 迁移①：标记已启用");
        check(!orderTokenWaterForTest(engine, strProject).contains("revoked_through_index"),
              "legacy 迁移①：启用本身不写顺序水位（旧水位键保留用于辨认 legacy 范围）");
        check(orderTokenWaterForTest(engine, strProject).value("revoked_at_ms", int64_t{0}) == 1500,
              "legacy 迁移①：旧墙钟水位原样保留");
        check(engine.authenticate(strOldPlain, false).m_nStatus == 401,
              "legacy 迁移①：旧水位之前的 legacy 令牌被拒");
        check(engine.authenticate(strNewPlain, false).m_nStatus == 401,
              "legacy 迁移①：目标范围已有旧水位 → 该范围内无索引凭据一律拒绝（要求重新签发）");

        // 旧墙钟水位（1500）不得继续误杀启用**之后**签发的新凭据（issued_at=1000 也有效）。
        const std::string strFreshPlain = "lw-fresh-plain";
        (void)orderIssueToken(engine, "op-lw-tok-fresh", sp::tokenDigest(strFreshPlain), strProject,
                              true, 1000);
        check(engine.authenticate(strFreshPlain, false).m_nStatus == 200,
              "legacy 迁移①：带顺序索引的新凭据不被旧墙钟水位误杀");
        engine.stop();
    }

    // ② 目标范围**没有**旧撤销水位：未单独撤销、未过期的 legacy 凭据可继续使用，下一次
    //    顺序撤销会覆盖它；单独 revoked / disabled / 过期 / 项目授权检查始终生效。
    fs::remove_all(pathRoot / "cred-order-legacy-nowater");
    {
        sp::Config config = makeEngineConfig(pathRoot / "cred-order-legacy-nowater");
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1"};
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), "legacy 迁移②：引擎启动");
        waitEngineLeader(engine, "legacy 迁移②");
        const std::string strProject = "proj-legacy-nowater";
        (void)applyCommandForTest(engine, cmd::encodeCreateProject(
                                             strProject, "legacy2",
                                             offlineOrderEnv("op-ln-proj", 1000)));
        const std::string strKeepPlain = "ln-keep-plain";
        (void)orderIssueToken(engine, "op-ln-tok-keep", sp::tokenDigest(strKeepPlain), strProject,
                              true, 1000);
        const std::string strSinglePlain = "ln-single-plain";
        const std::string strSingleDigest = sp::tokenDigest(strSinglePlain);
        (void)orderIssueToken(engine, "op-ln-tok-single", strSingleDigest, strProject, true, 1000);
        (void)applyCommandForTest(
            engine, cmd::encodeRevokeToken(strSingleDigest, offlineOrderEnv("op-ln-revoke-one", 1200)));

        // legacy 会话：未过期的浏览器会话与已过期的程序/浏览器会话（应拒绝）。
        // 浏览器与程序会话都受绝对/闲置期限约束；存量 absolute_expires_ms=0 的浏览器
        // 会话按 created_at + 配置租期补界，缺证据 fail closed。
        const int64_t i64Now = orderRealNowMs();
        (void)applyCommandForTest(engine, cmd::encodeCreateWebUser(
                                             "user-ln", "user-ln", "user-ln", "unused-hash",
                                             "user-ln", i64Now - 7200000, /*bAdmin=*/false));
        const std::string strLiveSession = sp::sha256Hex("ws-user-ln-live");
        (void)applyCommandForTest(engine, cmd::encodeCreateWebSession(
                                             strLiveSession, "user-ln", "", "browser",
                                             "metadata,transfer", i64Now - 1000,
                                             i64Now + 3600000, sp::sha256Hex("csrf-ln-live")));
        const std::string strExpiredSession = sp::sha256Hex("ws-user-ln-expired");
        (void)applyCommandForTest(engine, cmd::encodeCreateWebSession(
                                             strExpiredSession, "user-ln", "", "program",
                                             "metadata,transfer", i64Now - 7200000,
                                             i64Now - 3600000, sp::sha256Hex("csrf-ln-expired")));
        const std::string strExpiredBrowserSession =
            sp::sha256Hex("ws-user-ln-expired-browser");
        (void)applyCommandForTest(engine, cmd::encodeCreateWebSession(
                                             strExpiredBrowserSession, "user-ln", "", "browser",
                                             "metadata,transfer", i64Now - 7200000,
                                             i64Now - 3600000, sp::sha256Hex("csrf-ln-expired-browser")));

        (void)applyCommandForTest(
            engine, cmd::encodeEnableCredentialOrderV1(offlineOrderEnv("op-ln-enable", 2000)));
        check(credentialOrderOnForTest(engine), "legacy 迁移②：标记已启用");
        check(engine.authenticate(strKeepPlain, false).m_nStatus == 200,
              "legacy 迁移②：没有旧水位时 legacy 令牌继续可用");
        check(engine.authenticate(strSinglePlain, false).m_nStatus == 401,
              "legacy 迁移②：单独 revoked 的 legacy 令牌仍被拒（不因缺新字段复活）");
        check(engine.webSession(strLiveSession).m_nStatus == 200,
              "legacy 迁移②：没有旧水位时未过期的 legacy 会话可用");
        check(engine.webSession(strExpiredSession).m_nStatus == 401,
              "legacy 迁移②：过期检查始终生效（legacy 程序会话过期被拒）");
        check(engine.webSession(strExpiredBrowserSession).m_nStatus == 401,
              "legacy 迁移②：浏览器会话的绝对期限同样生效（已过期被拒）");
        check(engine.webSelectProject(strLiveSession, "proj-not-granted").m_nStatus == 404,
              "legacy 迁移②：项目授权检查始终生效（无授权 404）");

        // 下一次顺序撤销覆盖 legacy 凭据（0 不大于任何非零水位）。
        (void)applyCommandForTest(engine, cmd::encodeRevokeAllTokens(
                                             strProject, offlineOrderEnv("op-ln-revoke-all", 500)));
        check(engine.authenticate(strKeepPlain, false).m_nStatus == 401,
              "legacy 迁移②：下一次顺序撤销覆盖 legacy 令牌");
        (void)applyCommandForTest(engine, cmd::encodeRevokeUserSessions(
                                             "user-ln", offlineOrderEnv("op-ln-revoke-sess", 500)));
        check(engine.webSession(strLiveSession).m_nStatus == 401,
              "legacy 迁移②：下一次顺序撤销覆盖 legacy 会话");
        engine.stop();
    }

    // ③ 存量 disabled 用户（旧二进制写入、没有会话水位键）在启用后仍被拒：disabled 检查
    //    不依赖新字段，也不靠水位。用直接写状态机构造这份"迁移前状态"。
    fs::remove_all(pathRoot / "cred-order-legacy-disabled");
    {
        sp::Config config = makeEngineConfig(pathRoot / "cred-order-legacy-disabled");
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1"};
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), "legacy 迁移③：引擎启动");
        waitEngineLeader(engine, "legacy 迁移③");
        (void)applyCommandForTest(
            engine, cmd::encodeEnableCredentialOrderV1(offlineOrderEnv("op-ld-enable", 500)));
        const int64_t i64Now = orderRealNowMs();
        WebUserRecord user;
        user.m_strUserId = "user-ld";
        user.m_strUsername = "user-ld";
        user.m_strUsernameNormalized = "user-ld";
        user.m_strPasswordHash = "unused-hash";
        user.m_strDisplayName = "user-ld";
        user.m_bDisabled = true;
        user.i64CreatedAtMs = i64Now - 7200000;
        const std::string strLiveSession = sp::sha256Hex("ws-user-ld-live");
        WebSessionRecord session;
        session.m_strUserId = "user-ld";
        session.m_strKind = "browser";
        session.m_strScope = "metadata,transfer";
        session.m_strCsrfDigest = sp::sha256Hex("csrf-ld-live");
        session.i64CreatedAtMs = i64Now - 1000;
        session.i64LastSeenAtMs = i64Now - 1000;
        session.i64AbsoluteExpiresMs = i64Now + 3600000;
        check(metaStateForTest(engine)->applyBatch(
                  {MetaState::rawPut(MetaState::cfMeta(), keyUser("user-ld"),
                                     encodeWebUser(user)),
                   MetaState::rawPut(MetaState::cfMeta(), keyUserName("user-ld"),
                                     encodeWebUser(user)),
                   MetaState::rawPut(MetaState::cfMeta(), keyWebSession(strLiveSession),
                                     encodeWebSession(session))}),
              "legacy 迁移③：写入「迁移前状态」（disabled 用户 + 无索引会话，无水位键）");
        check(engine.webSession(strLiveSession).m_nStatus == 401,
              "legacy 迁移③：disabled 检查始终生效（不依赖顺序索引/水位）");
        engine.stop();
    }
}

// §7.2 末尾：日志重放与快照导出/恢复必须保存标记、索引与水位（禁止旧版原地降级）。
// 判别性：把索引/水位只放在内存或命令字段里（不进状态机）→ 快照往返断言失败。
void testCredentialOrderSnapshotAndReplay(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathEngine = pathRoot / "cred-order-snapshot";
    fs::remove_all(pathEngine);
    const std::string strProject = "proj-snap-order";
    const std::string strPlain = "snap-order-plain";
    const std::string strDigest = sp::tokenDigest(strPlain);
    uint64_t u64IssuedIndex = 0;
    uint64_t u64Water = 0;
    std::string strSnapshotJson;
    SnapshotFileDescriptor desc;
    {
        sp::Config config = makeEngineConfig(pathEngine);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1"};
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), "快照/重放：引擎启动");
        waitEngineLeader(engine, "快照/重放");
        (void)applyCommandForTest(
            engine, cmd::encodeEnableCredentialOrderV1(offlineOrderEnv("op-snap-enable", 500)));
        (void)applyCommandForTest(engine, cmd::encodeCreateProject(
                                             strProject, "快照项目",
                                             offlineOrderEnv("op-snap-proj", 500)));
        (void)orderIssueToken(engine, "op-snap-tok", strDigest, strProject, true, 1000);
        (void)applyCommandForTest(engine, cmd::encodeRevokeAllTokens(
                                             strProject, offlineOrderEnv("op-snap-revoke", 400)));
        u64IssuedIndex = orderTokenForTest(engine, strDigest).value("issued_index", uint64_t{0});
        u64Water =
            orderTokenWaterForTest(engine, strProject).value("revoked_through_index", uint64_t{0});
        check(u64IssuedIndex > 0 && u64Water >= u64IssuedIndex,
              "快照/重放：撤销后令牌索引不大于水位（撤销生效）");
        strSnapshotJson = metaStateForTest(engine)->snapshotJson();
        check(metaStateForTest(engine)->exportSnapshotFile(1, 1, &desc),
              "快照/重放：导出 format:3 快照");
        engine.stop();
    }

    // ① 快照文本往返（MetaState 层）：标记、令牌索引、水位都随快照保存。
    fs::remove_all(pathRoot / "cred-order-snapshot-restore");
    MetaState stateJson(makeEngineConfig(pathRoot / "cred-order-snapshot-restore"), "node-2");
    stateJson.open();
    check(stateJson.restoreSnapshotJson(strSnapshotJson), "快照/重放：恢复快照文本成功");
    const sp::Json jsFlag =
        orderJsonOf(stateJson.getGeneric(MetaState::cfMeta(), keyCredentialOrderFeature()),
                    "flag");
    check(jsFlag.value("enabled", false), "快照/重放：复制标记随快照保存与恢复");
    check(orderJsonOf(stateJson.getToken(strDigest), "token").value("issued_index", uint64_t{0}) ==
              u64IssuedIndex,
          "快照/重放：令牌 issued_index 随快照保存与恢复");
    const sp::Json jsWater =
        orderJsonOf(stateJson.getGeneric(MetaState::cfMeta(), keyTokenRevokeWater(strProject)),
                    "water");
    check(jsWater.value("revoked_through_index", uint64_t{0}) == u64Water,
          "快照/重放：撤销水位 revoked_through_index 随快照保存与恢复");
    stateJson.close();

    // ② format:3 文件快照往返。
    fs::remove_all(pathRoot / "cred-order-snapshot-file");
    MetaState stateFile(makeEngineConfig(pathRoot / "cred-order-snapshot-file"), "node-3");
    stateFile.open();
    check(stateFile.restoreSnapshotFile(desc, 1, 1), "快照/重放：安装 format:3 快照成功");
    check(orderJsonOf(stateFile.getGeneric(MetaState::cfMeta(), keyCredentialOrderFeature()),
                      "flag")
              .value("enabled", false),
          "快照/重放：文件快照保留复制标记");
    check(orderJsonOf(stateFile.getToken(strDigest), "token").value("issued_index", uint64_t{0}) ==
              u64IssuedIndex,
          "快照/重放：文件快照保留令牌索引");
    stateFile.close();

    // ③ 日志重放（同根重启）：同一条日志得到相同的索引、水位与鉴权结论。
    {
        sp::Config config = makeEngineConfig(pathEngine);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1"};
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), "快照/重放：同根重启（重放日志）");
        waitEngineLeader(engine, "快照/重放 重启");
        check(credentialOrderOnForTest(engine), "快照/重放：重放后复制标记仍在");
        check(orderTokenForTest(engine, strDigest).value("issued_index", uint64_t{0}) ==
                  u64IssuedIndex,
              "快照/重放：重放得到相同的 issued_index");
        check(orderTokenWaterForTest(engine, strProject).value("revoked_through_index",
                                                               uint64_t{0}) == u64Water,
              "快照/重放：重放得到相同的撤销水位");
        check(engine.authenticate(strPlain, false).m_nStatus == 401,
              "快照/重放：重放后鉴权结论不变（撤销仍生效）");
        // 重放出来的水位是**判据**：下一次撤销在它之上单调推进（取 max，而不是从头算），
        // 旧墙钟字段同样取 max——否则重启后的撤销会把水位往回拨、让旧凭据复活。
        (void)applyCommandForTest(engine, cmd::encodeRevokeAllTokens(
                                             strProject, offlineOrderEnv("op-snap-revoke-2", 100)));
        const sp::Json jsWaterAfter = orderTokenWaterForTest(engine, strProject);
        check(jsWaterAfter.value("revoked_through_index", uint64_t{0}) > u64Water,
              "快照/重放：重启后的撤销在重放出的水位之上单调推进");
        check(jsWaterAfter.value("revoked_at_ms", int64_t{0}) == 400,
              "快照/重放：旧墙钟水位按 max 单调（不被更早的 now_ms 回拨）");
        engine.stop();
    }
}

// §7.1:5 O(1) 撤销：撤销只写水位，**不**在 apply 扫描/重写全部凭据。
// 判别性：把撤销改成扫描重写令牌集 → 迭代计数随令牌数线性增长、"记录未被重写"断言失败。
void testCredentialOrderRevokeIsO1(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "cred-order-o1");
    sp::Config config = makeEngineConfig(pathRoot / "cred-order-o1");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "O(1) 撤销：引擎启动");
    waitEngineLeader(engine, "O(1) 撤销");
    (void)applyCommandForTest(
        engine, cmd::encodeEnableCredentialOrderV1(offlineOrderEnv("op-o1-enable", 500)));
    const std::string strProject = "proj-o1";
    (void)applyCommandForTest(engine, cmd::encodeCreateProject(
                                         strProject, "O1", offlineOrderEnv("op-o1-proj", 500)));
    uint64_t u64MaxIssued = 0;
    std::string strFirstDigest;
    for (int nIndex = 0; nIndex < 40; ++nIndex) {
        const std::string strDigest = sp::tokenDigest("o1-token-" + std::to_string(nIndex));
        if (nIndex == 0) {
            strFirstDigest = strDigest;
        }
        (void)orderIssueToken(engine, "op-o1-tok-" + std::to_string(nIndex), strDigest, strProject,
                              true, 500);
        u64MaxIssued = std::max(
            u64MaxIssued, orderTokenForTest(engine, strDigest).value("issued_index", uint64_t{0}));
    }
    const sp::Json jsBefore = orderTokenForTest(engine, strFirstDigest);
    metaStateForTest(engine)->resetScanCounter();
    (void)applyCommandForTest(engine, cmd::encodeRevokeAllTokens(
                                         strProject, offlineOrderEnv("op-o1-revoke", 500)));
    const uint64_t u64Scans = metaStateForTest(engine)->scanCounter();
    check(u64Scans <= 2ULL, "O(1) 撤销：撤销不做凭据族全量扫描（迭代计数=" +
                             std::to_string(u64Scans) + "）");
    check(orderTokenWaterForTest(engine, strProject).value("revoked_through_index",
                                                          uint64_t{0}) >= u64MaxIssued,
          "O(1) 撤销：一条命令推进水位覆盖全部既有凭据");
    check(orderTokenForTest(engine, strFirstDigest) == jsBefore,
          "O(1) 撤销：既有令牌记录未被重写（水位而非逐条吊销）");
    engine.stop();
}

// §7.2 末尾：启用前的脱敏影响报告——**只含目标数量**，供运维安排重新登录与令牌替换。
// 判别性：报告里带上摘要/用户/项目标识 → 「不含任何凭据标识」断言失败；统计口径错（把
// 没有旧水位的凭据算成需要重签）→ 数量断言失败。
void testCredentialOrderImpactReport(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "cred-order-impact");
    sp::Config config = makeEngineConfig(pathRoot / "cred-order-impact");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "影响报告：引擎启动");
    waitEngineLeader(engine, "影响报告");
    const int64_t i64Now = orderRealNowMs();

    // 项目 A：有旧墙钟水位 + 3 个无索引令牌（启用后都会失效）。
    const std::string strProjectA = "proj-impact-a";
    (void)applyCommandForTest(engine, cmd::encodeCreateProject(
                                         strProjectA, "影响A", offlineOrderEnv("op-imp-a", 1000)));
    std::vector<std::string> vDigestsA;
    for (int nIndex = 0; nIndex < 3; ++nIndex) {
        const std::string strDigest = sp::tokenDigest("imp-a-" + std::to_string(nIndex));
        vDigestsA.push_back(strDigest);
        (void)orderIssueToken(engine, "op-imp-a-tok-" + std::to_string(nIndex), strDigest,
                              strProjectA, true, 1000);
    }
    (void)applyCommandForTest(engine, cmd::encodeRevokeAllTokens(
                                         strProjectA, offlineOrderEnv("op-imp-a-revoke", 1500)));
    // 项目 B：没有水位 + 1 个令牌（legacy 仍可用，不需要重签）。
    const std::string strProjectB = "proj-impact-b";
    (void)applyCommandForTest(engine, cmd::encodeCreateProject(
                                         strProjectB, "影响B", offlineOrderEnv("op-imp-b", 1000)));
    (void)orderIssueToken(engine, "op-imp-b-tok", sp::tokenDigest("imp-b-0"), strProjectB, true,
                          1000);

    // 用户 U：禁用推进旧水位 + 2 个既有会话；用户 V：1 个会话、没有水位。
    (void)applyCommandForTest(engine, cmd::encodeCreateWebUser(
                                         "user-imp-u", "user-imp-u", "user-imp-u", "unused-hash",
                                         "user-imp-u", i64Now - 1000, /*bAdmin=*/false));
    for (int nIndex = 0; nIndex < 2; ++nIndex) {
        (void)applyCommandForTest(
            engine, cmd::encodeCreateWebSession(sp::sha256Hex("ws-imp-u-" + std::to_string(nIndex)),
                                                "user-imp-u", "", "browser", "metadata,transfer",
                                                i64Now - 500, i64Now + 3600000,
                                                sp::sha256Hex("csrf-imp-u")));
    }
    (void)applyCommandForTest(engine, cmd::encodeSetWebUserDisabled(
                                         "user-imp-u", true, offlineOrderEnv("op-imp-u-disable",
                                                                             i64Now)));
    (void)applyCommandForTest(engine, cmd::encodeCreateWebUser(
                                         "user-imp-v", "user-imp-v", "user-imp-v", "unused-hash",
                                         "user-imp-v", i64Now - 1000, /*bAdmin=*/false));
    (void)applyCommandForTest(
        engine, cmd::encodeCreateWebSession(sp::sha256Hex("ws-imp-v-0"), "user-imp-v", "",
                                            "browser", "metadata,transfer", i64Now - 500,
                                            i64Now + 3600000, sp::sha256Hex("csrf-imp-v")));

    // 入口必须挂在 StorageEngine 接口上（gateway 只经接口翻译、不碰引擎内部）：改走接口
    // 引用调用，编译期即钉住"运维有可启用的在线入口"，而不是只有一条引擎内部方法。
    StorageEngine &ifaceEngine = engine;
    const EngineResult resFlags = ifaceEngine.adminFeatureFlags();
    check(resFlags.m_nStatus == 200, "影响报告：GET features 成功（经 StorageEngine 接口）");
    const sp::Json jsOrder = resFlags.m_jsBody.value("credential_order_v1", sp::Json::object());
    check(!jsOrder.value("enabled", true), "影响报告：启用前 enabled=false");
    const sp::Json jsImpact = jsOrder.value("impact", sp::Json::object());
    check(jsImpact.value("tokens_total", uint64_t{0}) == 4ULL,
          "影响报告：令牌总数=4（实际 " +
              std::to_string(jsImpact.value("tokens_total", uint64_t{0})) + "）");
    check(jsImpact.value("tokens_requiring_reissue", uint64_t{0}) == 3ULL,
          "影响报告：需要重签的令牌数=3（有旧水位范围内的无索引令牌）");
    check(jsImpact.value("sessions_total", uint64_t{0}) == 3ULL,
          "影响报告：会话总数=3（实际 " +
              std::to_string(jsImpact.value("sessions_total", uint64_t{0})) + "）");
    check(jsImpact.value("sessions_requiring_reauth", uint64_t{0}) == 2ULL,
          "影响报告：需要重新登录的会话数=2");
    check(jsImpact.value("projects_with_legacy_token_water", uint64_t{0}) == 1ULL,
          "影响报告：有旧令牌水位的项目数=1");
    check(jsImpact.value("users_with_legacy_session_water", uint64_t{0}) == 1ULL,
          "影响报告：有旧会话水位的用户数=1");

    // 脱敏：报告只含数量（数字/布尔），不含任何摘要、用户/项目标识或凭据正文。
    std::string strReportText = sp::dumpJson(jsImpact);
    check(strReportText.find(strProjectA) == std::string::npos &&
              strReportText.find("user-imp-u") == std::string::npos &&
              strReportText.find(vDigestsA[0]) == std::string::npos,
          "影响报告：不含项目/用户标识与令牌摘要");
    bool bOnlyCounts = true;
    for (const auto &item : jsImpact.items()) {
        if (!item.value().is_number() && !item.value().is_boolean()) {
            bOnlyCounts = false;
        }
    }
    check(bOnlyCounts, "影响报告：字段只有数量/布尔（无自由文本，杜绝凭据外泄）");

    // 在线启用入口：响应里的 impact 是**提交之前**计算的目标数量。
    auto [strAdmin, strAdminSession] =
        seedAdminAndSession(engine, "admin-imp", "admin-imp", i64Now, i64Now + 3600000);
    const EngineResult resEnable =
        ifaceEngine.adminEnableCredentialOrderV1(strAdmin, strAdminSession, "op-imp-enable");
    check(resEnable.m_nStatus == 200, "影响报告：在线启用入口成功");
    check(resEnable.m_jsBody.value("credential_order_v1", sp::Json::object())
                  .value("enabled", false),
          "影响报告：启用响应汇报 enabled=true");
    check(resEnable.m_jsBody.value("credential_order_v1", sp::Json::object())
                  .value("impact", sp::Json::object())
                  .value("tokens_requiring_reissue", uint64_t{0}) == 3ULL,
          "影响报告：启用响应带启用前的脱敏影响报告（需要重签=3）");
    check(credentialOrderOnForTest(engine), "影响报告：启用后标记已写入");
    // 启用命令本身是 cv=3 的独立字面量 op（登记表与编码器一致）。
    check(cmd::minimumCommandVersionForOp("enable_credential_order_v1") ==
              cmd::kCredentialOrderCommandVersion &&
              cmd::kCredentialOrderCommandVersion == 3ULL,
          "影响报告：enable_credential_order_v1 按独立字面常量登记为 cv=3");
    check(cmd::minimumCommandVersionForOp("admin_enable_credential_order_v1") ==
              cmd::kCredentialOrderCommandVersion,
          "影响报告：admin_enable_credential_order_v1 与启用 op 同版本");
    {
        cmd::AdminEnvelope env = offlineOrderEnv("op-imp-cv", 1);
        const sp::Json jsEncoded = sp::parseJsonStrict(
            cmd::encodeEnableCredentialOrderV1(env), "cv probe");
        check(jsEncoded.value("op", std::string()) == "enable_credential_order_v1" &&
                  jsEncoded.value("cv", 0ULL) == cmd::kCredentialOrderCommandVersion,
              "影响报告：编码器写入的 cv 与登记值一致");
    }
    engine.stop();
}

// §7.1:6 所有凭据创建路径都由 apply 补索引：登录（create_web_session）、离线 bootstrap/
// 队列封装（admin_put_token，offline_queue 来源）与 put_token 直写；会话后续命令
//（touch/renew）不得丢掉 created_index —— 那会让"已撤销"的会话在一次续用后变成 legacy。
void testCredentialOrderIndexOnEveryIssuePath(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "cred-order-paths");
    sp::Config config = makeEngineConfig(pathRoot / "cred-order-paths");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "索引路径：引擎启动");
    waitEngineLeader(engine, "索引路径");
    (void)applyCommandForTest(
        engine, cmd::encodeEnableCredentialOrderV1(offlineOrderEnv("op-paths-enable", 500)));
    const std::string strProject = "proj-paths";
    (void)applyCommandForTest(engine, cmd::encodeCreateProject(
                                         strProject, "路径项目",
                                         offlineOrderEnv("op-paths-proj", 500)));

    // ① put_token 直写路径（离线/内部构造形状）：apply 补 issued_index。
    const std::string strPlain = "paths-put-token-plain";
    const std::string strDigest = sp::tokenDigest(strPlain);
    (void)applyCommandForTest(
        engine, cmd::encodePutToken(strDigest, sp::dumpJson({{"project_id", strProject},
                                                            {"can_write", 1},
                                                            {"issued_at", 1000}})));
    check(orderTokenForTest(engine, strDigest).value("issued_index", uint64_t{0}) > 0,
          "索引路径：put_token 由 apply 补 issued_index");
    check(engine.authenticate(strPlain, false).m_nStatus == 200,
          "索引路径：put_token 签发的令牌可用（水位为零）");

    // ② 登录路径（create_web_session，经 webLogin 的真实形状）：apply 补 created_index。
    const int64_t i64Now = orderRealNowMs();
    const std::string strSession = sp::sha256Hex("ws-paths-session");
    (void)applyCommandForTest(engine, cmd::encodeCreateWebUser(
                                         "user-paths", "user-paths", "user-paths", "unused-hash",
                                         "user-paths", i64Now - 1000, /*bAdmin=*/false));
    (void)applyCommandForTest(engine, cmd::encodeCreateWebSession(
                                         strSession, "user-paths", "", "browser",
                                         "metadata,transfer", i64Now - 100,
                                         i64Now + 3600000, sp::sha256Hex("csrf-paths")));
    const uint64_t u64Created =
        orderSessionForTest(engine, strSession).value("created_index", uint64_t{0});
    check(u64Created > 0, "索引路径：create_web_session（登录）由 apply 补 created_index");
    check(engine.webSession(strSession).m_nStatus == 200, "索引路径：登录会话可用");
    // 续用（touch/select/renew 都是 decode→encode 重写）：created_index 必须原样保留。
    check(orderSessionForTest(engine, strSession).value("created_index", uint64_t{0}) == u64Created,
          "索引路径：touch 重写会话后 created_index 不变");
    (void)engine.webRenewCsrf(strSession, sp::sha256Hex("csrf-paths-2"));
    check(orderSessionForTest(engine, strSession).value("created_index", uint64_t{0}) == u64Created,
          "索引路径：CSRF 轮换重写会话后 created_index 不变");
    engine.stop();
}

// 令牌签发只接受 64 位小写十六进制（与 randomToken() 同形）。HTTP 接入层剥离 Bearer 后
// 只放行 0-9a-f，因此任意明文"签发成功"等于产出永久不可用的凭据，也没有熵下限。
// 判别性：去掉 isHexSha256 校验 → 引导非 hex 签发与在线 400 断言失败（旧行为是成功）。
void testTokenIssueRequiresLowerHex64(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathTok = pathRoot / "token-hex64";
    fs::remove_all(pathTok);
    const std::string strProject = "0123456789abcdef0123456789abcdef";
    const std::string strRoot = pathTok.string();

    // ① 引导入口：各类非法形状一律拒绝，并给出可执行的错误信息。
    const std::vector<std::string> vBad = {
        "admin-online-token-plain",          // 任意明文（旧行为"签发成功"）
        std::string(63, 'a'),                 // 长度不足：没有 256 位熵下限
        std::string(64, 'A'),                 // 大写十六进制：接入层不放行
        "0123456789abcdef0123456789abcdeZ",   // 含非 hex 字符
    };
    for (const std::string &strBad : vBad) {
        std::string strError;
        std::string strToken;
        check(bootstrapIssueToken(strRoot, strProject, true, strToken, strError, strBad) != 0,
              "令牌形状：引导签发拒绝非 64 位小写十六进制");
        check(strToken.empty() && strError.find("64") != std::string::npos,
              "令牌形状：被拒时不留明文且错误信息指明 64 位小写十六进制");
    }
    {
        // 拒绝必须发生在入队之前：否则节点启动后会登记一个永远不可用的凭据。
        fs::create_directories(pathTok);
        RaftLog raftLog(makeEngineConfig(pathTok), "node-1");
        raftLog.open();
        check(raftLog.listAdminQueueEntries(32).empty(),
              "令牌形状：被拒的签发不写 admin_queue/");
        raftLog.close();
    }
    std::string strExplicit;
    std::string strError;
    const std::string strHex64(64, 'f');
    check(bootstrapIssueToken(strRoot, strProject, true, strExplicit, strError, strHex64) == 0 &&
              strExplicit == strHex64,
          "令牌形状：显式 64 位小写十六进制令牌仍可签发");
    std::string strAuto;
    check(bootstrapIssueToken(strRoot, strProject, false, strAuto, strError) == 0 &&
              sp::isHexSha256(strAuto),
          "令牌形状：自动生成令牌为 64 位小写十六进制");

    // ② 在线入口（POST /v1/admin/tokens → adminIssueToken）：同一约束，且在提交前拒绝。
    const fs::path pathOnline = pathRoot / "token-hex64-online";
    fs::remove_all(pathOnline);
    DistributedEngine engine(unitNodeConfig(pathOnline));
    check(engine.start(), "令牌形状：在线引擎启动");
    waitEngineLeader(engine, "令牌形状");
    // 会话必须相对**真实墙钟**未过期：admin* 封装的 envelope 用本节点当前时间，
    // 与其它在线管理用例一致；固定的远古时间会让 apply 的会话有效期判定直接 403。
    const int64_t i64Now = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
    auto [strAdmin, strSession] =
        seedAdminAndSession(engine, "admin-tokhex", "admin-tokhex", i64Now, i64Now + 3600000);
    const std::string strOpProject =
        cmd::adminOpIdForOnline(strAdmin, "POST", "projects", "tokhex-project");
    const EngineResult resProject =
        engine.adminCreateProject(strAdmin, strSession, strOpProject, "令牌形状项目", strProject);
    check(resProject.m_nStatus == 201, "令牌形状：在线建项目 201");

    const std::string strOpBad =
        cmd::adminOpIdForOnline(strAdmin, "POST", "tokens/" + strProject, "tokhex-bad");
    const EngineResult resBad = engine.adminIssueToken(strAdmin, strSession, strOpBad, strProject,
                                                       true, "admin-online-token-plain");
    check(resBad.m_nStatus == 400 &&
              resBad.m_jsBody["error"].value("code", std::string()) == "invalid_request",
          "令牌形状：在线签发非 hex 明文 400 invalid_request");
    check(!adminOpForTest(engine, strOpBad).has_value(),
          "令牌形状：在线拒绝发生在提交之前（不写 adminop/ 首结果）");

    const std::string strPlain = sp::randomToken();
    const std::string strOpGood =
        cmd::adminOpIdForOnline(strAdmin, "POST", "tokens/" + strProject, "tokhex-good");
    const EngineResult resGood =
        engine.adminIssueToken(strAdmin, strSession, strOpGood, strProject, true, strPlain);
    check(resGood.m_nStatus == 201, "令牌形状：在线签发 64 位小写十六进制 201");
    check(engine.authenticate(strPlain, false).m_nStatus == 200,
          "令牌形状：在线签发令牌可鉴权（200）");
    engine.stop();
}

// 索引分页的扫描错误必须与"没有更多"可区分：读失败时返回部分 ID 会让客户端把读失败当
// 末页，尾部数据被永久跳过（消费方据此返回 503，而不是残缺列表）。
// 判别性：去掉 listIndexPage 的 m_bError 分支 → "不返回部分 ID"断言失败。
void testListIndexPageScanErrorIsNotEndOfList(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathIndex = pathRoot / "idxpage-scan-error";
    fs::remove_all(pathIndex);
    MetaState state(makeEngineConfig(pathIndex), "node-1");
    state.open();
    check(state.opened(), "索引分页：状态机打开");
    const std::string strProject = "0123456789abcdef0123456789abcdef";
    // 预置两条索引键（值恒为空串）：读失败时这两条**不得**被当作本页结果返回。
    check(state.putGeneric(MetaState::cfMeta(),
                           keyPkgIndexPrefix(strProject) + encodeSegment("pkg-a"),
                           std::string()) &&
              state.putGeneric(MetaState::cfMeta(),
                               keyPkgIndexPrefix(strProject) + encodeSegment("pkg-b"),
                               std::string()),
          "索引分页：预置两条包索引");
    state.failNextScanForTest();
    const MetaState::IdPage failed = state.listPackageIndexPageForTest(strProject, "", 10);
    check(failed.m_bError, "索引分页：扫描失败置 m_bError（读失败与到底可区分）");
    check(failed.m_vIds.empty() && !failed.m_bHasMore,
          "索引分页：扫描失败不返回部分 ID，也不声称有没有更多");
    const MetaState::IdPage normal = state.listPackageIndexPageForTest(strProject, "", 10);
    check(!normal.m_bError && normal.m_vIds.size() == 2 && normal.m_vIds[0] == "pkg-a" &&
              normal.m_vIds[1] == "pkg-b",
          "索引分页：恢复后同一次调用读到完整两条（失败只落在注入那一轮）");
    state.close();
}

// 口令重哈希必须在**同一批**写 user/<id> 与 user/name/<规范化用户名>：登录失败计数按
// name 键副本的口令哈希摘要比对，只写 id 键会让比对永远不匹配、限流计数静默失效。
// 判别性：只写 keyUser（旧实现）→ "两键同值"与"失败计数生效"断言失败。
void testPasswordRehashWritesBothUserKeys(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathUser = pathRoot / "password-rehash";
    fs::remove_all(pathUser);
    DistributedEngine engine(unitNodeConfig(pathUser));
    check(engine.start(), "口令重哈希：引擎启动");
    waitEngineLeader(engine, "口令重哈希");
    MetaState *pMeta = metaStateForTest(engine);

    const std::string strUserId = "user-rehash-1";
    const std::string strUsername = "rehashuser";
    const std::string strOldHash = "old-hash-value";
    const std::string strNewHash = "new-hash-value";
    (void)applyCommandForTest(engine, cmd::encodeCreateWebUser(
                                          strUserId, strUsername, strUsername, strOldHash,
                                          strUsername, 1000, /*bAdmin=*/false));
    const sp::Json jsUpgrade = sp::parseJsonStrict(
        applyCommandForTest(
            engine, cmd::encodeUpdateWebPasswordHash(strUserId, strNewHash, strOldHash)),
        "update_web_password_hash");
    check(jsUpgrade.value("ok", false), "口令重哈希：CAS 命中后 apply 成功");

    const auto optIdRaw = pMeta->getGeneric(MetaState::cfMeta(), keyUser(strUserId));
    const auto optNameRaw = pMeta->getGeneric(MetaState::cfMeta(), keyUserName(strUsername));
    check(optIdRaw.has_value() && optNameRaw.has_value(),
          "口令重哈希：user/id 与 user/name 两键都在");
    check(optIdRaw.value_or(std::string()).find(strNewHash) != std::string::npos,
          "口令重哈希：user/id 已写新哈希");
    check(optNameRaw.value_or(std::string()) == optIdRaw.value_or(std::string()),
          "口令重哈希：user/name 副本与 user/id 同批同值");

    // 失败计数路径按 name 键副本比对摘要：现在必须真的计数（修复前静默无操作）。
    (void)applyCommandForTest(
        engine, cmd::encodeRecordLoginFailureV2(strUsername, 2000, strUserId,
                                                sp::sha256Hex(strNewHash),
                                                /*bPasswordVerified=*/false, 5, 60));
    const auto optNameAfter = pMeta->getGeneric(MetaState::cfMeta(), keyUserName(strUsername));
    const auto optRec = decodeWebUser(optNameAfter.value_or(std::string()));
    check(optRec.has_value() && optRec->m_nFailedAttempts == 1,
          "口令重哈希：按姓名副本比对的登录失败计数生效（1 次）");
    engine.stop();
}

// 审计回收的截断时刻必须与携带的保留期自洽（±1 天）：只校验 cutoff < now 时，一条携带
// "很久以前"截断时刻的命令能删掉保留期内的审计。
// 判别性：去掉关系校验 → "与保留期不符被拒"断言失败（旧行为是照删）。
void testPruneAuditCutoffMustMatchRetention(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathAudit = pathRoot / "prune-audit-retention";
    fs::remove_all(pathAudit);
    DistributedEngine engine(unitNodeConfig(pathAudit));
    check(engine.start(), "审计回收：引擎启动");
    waitEngineLeader(engine, "审计回收");

    // 用真实量级的时间戳（毫秒 epoch），使"很久以前"的截断时刻仍为正数。
    const int64_t i64Now = 1700000000000LL;
    constexpr int64_t kDayMs = 86400000LL;
    const sp::Json jsMismatch = sp::parseJsonStrict(
        applyCommandForTest(engine,
                            cmd::encodePruneAdminAudit({"op-audit-missing"},
                                                       i64Now - 90 * kDayMs, 1, i64Now)),
        "prune mismatch");
    check(!jsMismatch.value("ok", true) &&
              jsMismatch.value("code", std::string()) == "invalid_request" &&
              jsMismatch.value("message", std::string()).find("保留期") != std::string::npos,
          "审计回收：截断时刻与保留期不符 -> invalid_request");
    const sp::Json jsMatch = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodePruneAdminAudit({"op-audit-missing"},
                                                               i64Now - kDayMs, 1, i64Now)),
        "prune match");
    check(!jsMatch.contains("code") && jsMatch.value("deleted", int64_t{0}) == 0 &&
              jsMatch.value("kept", int64_t{0}) == 1,
          "审计回收：截断时刻与保留期一致时照常执行（条目不存在 -> 保留）");
    engine.stop();
}

int runEngineCredentialUnitTests(const fs::path &pathRoot) {
    // batch4 §7：以 Raft 顺序定义批量撤销（R05）。逐条对应 §7.1/§7.2 与 §4 矩阵 R05 行。
    testCredentialOrderR05RevokeBeforeIssue(pathRoot);
    testCredentialOrderSequenceSemantics(pathRoot);
    testCredentialOrderIdempotentIssueKeepsIndex(pathRoot);
    testCredentialOrderDisableDoesNotRevive(pathRoot);
    testCredentialOrderLegacyMigration(pathRoot);
    testCredentialOrderSnapshotAndReplay(pathRoot);
    testCredentialOrderRevokeIsO1(pathRoot);
    testCredentialOrderImpactReport(pathRoot);
    testCredentialOrderIndexOnEveryIssuePath(pathRoot);
    // 全量评审剩余修复：令牌形状、索引读失败、块布局、口令重哈希双键、租约上界、审计回收。
    testTokenIssueRequiresLowerHex64(pathRoot);
    testListIndexPageScanErrorIsNotEndOfList(pathRoot);
    testPasswordRehashWritesBothUserKeys(pathRoot);
    testPruneAuditCutoffMustMatchRetention(pathRoot);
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
    return runEngineCredentialUnitTests(pathRoot) == 0 ? 0 : 1;
}
