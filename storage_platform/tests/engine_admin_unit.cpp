// 管理命令在线化：幂等、审计、鉴权、结果缓存与功能开关（引擎单测，P0-6 按域拆分，纯机械搬移）。
// 测试函数体逐字未改；共享 fixture 见 tests/support/（offline_fixtures 依次包含
// support 与 fixtures）。
#include "support/engine_unit_offline_fixtures.h"
#include "support/engine_unit_entrypoints.h"
#include "engine/workflow.h"


// §5.9.2：create_project 写 project/<seg>，幂等（重复建项目成功且不改名）；
// revoke_user_project 真删键（非置 can_write=false）。
// 判别性：revoke_user_project 改成置 can_write=false → "键已删除"断言失败。
void testAdminCommandsApply(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "admin-apply");
    sp::Config config = makeEngineConfig(pathRoot / "admin-apply");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "管理命令：引擎启动");
    waitEngineLeader(engine, "管理命令");

    const int64_t i64Now = 1000000;
    auto [strAdmin, strSession] =
        seedAdminAndSession(engine, "admin-1", "admin-one", i64Now, i64Now + 3600000);

    // create_project：写 project/<seg>。
    const std::string strProject = "proj-admin-1";
    const std::string strCreate = applyCommandForTest(
        engine, cmd::encodeCreateProject(strProject, "项目甲",
                                         onlineEnv("op-create-1", strAdmin, strSession, i64Now)));
    check(sp::parseJsonStrict(strCreate, "create_project").value("ok", false),
          "管理命令：create_project 成功");
    check(metaStateForTest(engine)->getProjectRecord(strProject).has_value(),
          "管理命令：create_project 写入 project/<seg>");
    // 幂等：重复同键同指纹 → 返回缓存且 existed=true。
    const std::string strCreateReplay = applyCommandForTest(
        engine, cmd::encodeCreateProject(strProject, "项目甲",
                                         onlineEnv("op-create-1", strAdmin, strSession, i64Now)));
    check(sp::parseJsonStrict(strCreateReplay, "create_project replay").value("ok", false),
          "管理命令：create_project 同键同指纹回放成功");
    check(strCreateReplay == strCreate,
          "管理命令：create_project 同键同指纹回放返回同一缓存结果");
    // 幂等：不同 admin_op_id 重复建项目 → 成功且 existed=true（不改名）。
    const std::string strCreateOther = applyCommandForTest(
        engine, cmd::encodeCreateProject(strProject, "改名尝试",
                                         onlineEnv("op-create-2", strAdmin, strSession, i64Now)));
    check(sp::parseJsonStrict(strCreateOther, "create_project other").value("ok", false),
          "管理命令：create_project 重复建项目幂等成功");
    check(metaStateForTest(engine)->getProjectRecord(strProject)->find("改名尝试") ==
              std::string::npos,
          "管理命令：create_project 已存在时不改名");

    // set_web_user_project（管理封装）：给目标用户授权项目，前置条件校验存在性。
    const std::string strTarget = "user-target";
    (void)applyCommandForTest(engine, cmd::encodeCreateWebUser(
        strTarget, "target-user", "target-user", "unused-hash", "Target", i64Now));
    const std::string strGrant = applyCommandForTest(
        engine,
        cmd::encodeSetWebUserProjectAdmin(strTarget, strProject, true,
                                          onlineEnv("op-grant-1", strAdmin, strSession, i64Now)));
    check(sp::parseJsonStrict(strGrant, "grant").value("ok", false),
          "管理命令：admin_set_web_user_project 授权成功");
    check(metaStateForTest(engine)
              ->getGeneric(MetaState::cfMeta(), keyUserProject(strTarget, strProject))
              .has_value(),
          "管理命令：授权键已写入");

    // revoke_user_project：**删除**键（非置 can_write=false）。
    const std::string strRevoke = applyCommandForTest(
        engine,
        cmd::encodeRevokeUserProject(strTarget, strProject,
                                     onlineEnv("op-revoke-1", strAdmin, strSession, i64Now)));
    check(sp::parseJsonStrict(strRevoke, "revoke_project").value("ok", false),
          "管理命令：revoke_user_project 成功");
    check(!metaStateForTest(engine)
               ->getGeneric(MetaState::cfMeta(), keyUserProject(strTarget, strProject))
               .has_value(),
          "管理命令：revoke_user_project 真删授权键（非置 can_write=false）");

    // revoke_token：单令牌吊销幂等（记录不存在也算成功）。
    const std::string strDigest = sp::sha256Hex("token-a");
    (void)applyCommandForTest(engine, cmd::encodePutTokenAdmin(
        strDigest, sp::dumpJson({{"project_id", strProject}, {"can_write", 1},
                                 {"issued_at", i64Now}}),
        onlineEnv("op-token-1", strAdmin, strSession, i64Now)));
    const std::string strRevokeMissing = applyCommandForTest(
        engine, cmd::encodeRevokeToken(sp::sha256Hex("no-such-token"),
                                       onlineEnv("op-revoke-missing", strAdmin, strSession, i64Now)));
    check(sp::parseJsonStrict(strRevokeMissing, "revoke missing").value("ok", false),
          "管理命令：revoke_token 对不存在记录幂等成功");
    const std::string strRevokeOne = applyCommandForTest(
        engine, cmd::encodeRevokeToken(strDigest,
                                       onlineEnv("op-revoke-one", strAdmin, strSession, i64Now)));
    check(sp::parseJsonStrict(strRevokeOne, "revoke one").value("ok", false),
          "管理命令：revoke_token 成功");
    check(tokenForTest(engine, strDigest)->find("revoked_at") != std::string::npos,
          "管理命令：revoke_token 写入 revoked_at（摘要存储，无明文）");
    // 令牌明文绝不进状态机：值里不含任何"明文"痕迹（这里钉住"只存摘要与元数据"）。
    check(tokenForTest(engine, strDigest)->find("token") == std::string::npos,
          "管理命令：令牌记录不含明文令牌字段");

    engine.stop();
}

// §5.9.2：revoke_all_tokens 用项目级撤销水位生效——水位前（issued_at <= 水位）令牌被拒，
// 水位后（issued_at > 水位）令牌可用；并断言**没有对令牌集的全量扫描**（迭代计数测试缝）。
// 判别性：把 revoke_all_tokens 改成扫描重写令牌集 → "无全量扫描"断言失败。
void testAdminRevokeAllTokensUsesWatermark(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "admin-revokeall");
    sp::Config config = makeEngineConfig(pathRoot / "admin-revokeall");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "撤销水位：引擎启动");
    waitEngineLeader(engine, "撤销水位");

    const int64_t i64Now = 2000000;
    auto [strAdmin, strSession] =
        seedAdminAndSession(engine, "admin-rw", "admin-rw", i64Now, i64Now + 3600000);
    const std::string strProject = "proj-rw";
    (void)applyCommandForTest(
        engine, cmd::encodeCreateProject(strProject, "水位项目",
                                         onlineEnv("op-rw-create", strAdmin, strSession, i64Now)));
    // 写入旧令牌（issued_at 早于水位）与"未来"令牌（issued_at 晚于水位）。
    // 令牌按**明文**鉴权：authenticate 对入参取 SHA-256 摘要，因此状态机里的键必须是
    // tokenDigest(明文)。明文本身不进状态机（只存摘要与元数据）。
    const std::string strOldPlain = "rw-old-token-plain";
    const std::string strOldDigest = sp::tokenDigest(strOldPlain);
    (void)applyCommandForTest(engine, cmd::encodePutTokenAdmin(
        strOldDigest, sp::dumpJson({{"project_id", strProject}, {"can_write", 1},
                                    {"issued_at", i64Now - 1000}}),
        onlineEnv("op-rw-tok-old", strAdmin, strSession, i64Now)));
    // 再灌入若干同项目令牌：全集吊销若退化为"扫描重写令牌集"，迭代计数会随令牌数线性
    // 增长，下面的 scanCounter 上界断言（<=2）就会失败（判别性）。
    for (int nIndex = 0; nIndex < 24; ++nIndex) {
        (void)applyCommandForTest(engine, cmd::encodePutTokenAdmin(
            sp::tokenDigest("rw-bulk-" + std::to_string(nIndex)),
            sp::dumpJson({{"project_id", strProject}, {"can_write", 0},
                          {"issued_at", i64Now - 500}}),
            onlineEnv("op-rw-bulk-" + std::to_string(nIndex), strAdmin, strSession, i64Now)));
    }

    // 全量吊销：写项目级撤销水位（不扫描令牌集）。
    metaStateForTest(engine)->resetScanCounter();
    const std::string strRevokeAll = applyCommandForTest(
        engine, cmd::encodeRevokeAllTokens(
                    strProject, onlineEnv("op-rw-revokeall", strAdmin, strSession, i64Now)));
    check(sp::parseJsonStrict(strRevokeAll, "revoke_all").value("ok", false),
          "撤销水位：revoke_all_tokens 成功");
    const uint64_t u64Scans = metaStateForTest(engine)->scanCounter();
    check(u64Scans <= 2,
          "撤销水位：revoke_all_tokens 不做令牌集全量扫描（迭代计数=" +
              std::to_string(u64Scans) + "）");
    check(tokenRevokeWaterForTest(engine, strProject) == i64Now,
          "撤销水位：项目级撤销水位已推进");
    // 旧令牌记录**原样保留**（未重写）：这正是"有界命令、不扫描无界令牌集"。
    check(tokenForTest(engine, strOldDigest)->find("revoked_at") == std::string::npos,
          "撤销水位：旧令牌记录未被重写（水位而非逐条吊销）");

    // 鉴权点：水位前令牌被拒（401）、水位后新令牌可用（200）。
    EngineResult resOld = engine.authenticate(strOldPlain, false);
    check(resOld.m_nStatus == 401, "撤销水位：水位前令牌被拒（401）");
    // 用"未来签发时间"的令牌：直接投喂一条 issued_at 晚于水位的令牌记录。
    const std::string strNewPlain = "rw-new-token-plain";
    const std::string strNewDigest = sp::tokenDigest(strNewPlain);
    (void)applyCommandForTest(engine, cmd::encodePutTokenAdmin(
        strNewDigest, sp::dumpJson({{"project_id", strProject}, {"can_write", 1},
                                    {"issued_at", i64Now + 1000}}),
        onlineEnv("op-rw-tok-new", strAdmin, strSession, i64Now + 1000)));
    EngineResult resNew = engine.authenticate(strNewPlain, false);
    check(resNew.m_nStatus == 200, "撤销水位：水位后签发的令牌可用（200）");

    engine.stop();
}

// §5.9.2：set_web_user_disabled 禁用时**同批**推进会话撤销水位——禁用后既有会话立即失效；
// revoke_user_sessions 亦以水位原子失效（同样不扫描会话集）。
// 判别性：禁用不推进水位 → "既有会话立即失效"断言失败。
void testAdminDisableAndRevokeSessionsUseWatermark(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "admin-disable");
    sp::Config config = makeEngineConfig(pathRoot / "admin-disable");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "禁用/撤销会话：引擎启动");
    waitEngineLeader(engine, "禁用/撤销会话");

    // webSession 用真实时钟判定会话有效期，本用例必须用真实毫秒时间戳（否则会话被
    // 判为早已过期，无法区分"水位失效"与"自然过期"）。
    const int64_t i64Now = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
    auto [strAdmin, strSession] =
        seedAdminAndSession(engine, "admin-sd", "admin-sd", i64Now, i64Now + 3600000);
    // 目标用户 + 其既有会话（创建时间早于禁用时刻）。
    const std::string strTarget = "user-sd";
    auto [strTargetId, strTargetSession] =
        seedAdminAndSession(engine, strTarget, "user-sd", i64Now - 1000, i64Now + 3600000);
    (void)strTargetId;
    // 撤销前：目标会话有效。
    check(engine.webSession(strTargetSession).m_nStatus == 200,
          "禁用/撤销会话：撤销前目标会话有效");

    // 禁用（管理员操作）：同批推进该用户会话撤销水位。
    metaStateForTest(engine)->resetScanCounter();
    const std::string strDisable = applyCommandForTest(
        engine, cmd::encodeSetWebUserDisabled(
                    strTarget, true, onlineEnv("op-disable-1", strAdmin, strSession, i64Now)));
    check(sp::parseJsonStrict(strDisable, "disable").value("ok", false),
          "禁用/撤销会话：set_web_user_disabled 成功");
    check(userSessionRevokeWaterForTest(engine, strTarget) == i64Now,
          "禁用/撤销会话：禁用同批推进会话撤销水位");
    check(metaStateForTest(engine)->scanCounter() <= 2,
          "禁用/撤销会话：禁用不扫描会话集（会话撤销水位，有界）");
    // 既有会话立即失效（水位生效）。
    check(engine.webSession(strTargetSession).m_nStatus == 401,
          "禁用/撤销会话：禁用后既有会话立即失效（401）");

    // revoke_user_sessions：对另一用户，一条命令原子失效。
    const std::string strOther = "user-sd-2";
    auto [strOtherId, strOtherSession] =
        seedAdminAndSession(engine, strOther, "user-sd-2", i64Now - 500, i64Now + 3600000);
    (void)strOtherId;
    check(engine.webSession(strOtherSession).m_nStatus == 200,
          "禁用/撤销会话：撤销会话前目标会话有效");
    metaStateForTest(engine)->resetScanCounter();
    const std::string strRevokeSessions = applyCommandForTest(
        engine, cmd::encodeRevokeUserSessions(
                    strOther, onlineEnv("op-revoke-sess-1", strAdmin, strSession, i64Now)));
    check(sp::parseJsonStrict(strRevokeSessions, "revoke sessions").value("ok", false),
          "禁用/撤销会话：revoke_user_sessions 成功");
    check(userSessionRevokeWaterForTest(engine, strOther) == i64Now,
          "禁用/撤销会话：会话撤销水位已推进");
    check(metaStateForTest(engine)->scanCounter() <= 2,
          "禁用/撤销会话：revoke_user_sessions 不扫描会话集（有界）");
    check(engine.webSession(strOtherSession).m_nStatus == 401,
          "禁用/撤销会话：既有会话立即失效（401）");

    engine.stop();
}

// §5.9.4：adminop/ 去重——同键同指纹回放缓存结果（不二次施加）；同键异指纹 409。
// 判别性：去掉指纹比对 → "异指纹冲突"断言失败；去掉去重 → "回放不二次施加"断言失败。
void testAdminOpIdempotencyAndAudit(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "admin-idem");
    sp::Config config = makeEngineConfig(pathRoot / "admin-idem");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "adminop 去重：引擎启动");
    waitEngineLeader(engine, "adminop 去重");

    const int64_t i64Now = 4000000;
    auto [strAdmin, strSession] =
        seedAdminAndSession(engine, "admin-idem", "admin-idem", i64Now, i64Now + 3600000);
    const std::string strProjectA = "proj-idem-a";
    const std::string strProjectB = "proj-idem-b";

    // 首次执行：建项目 A。
    const std::string strFirst = applyCommandForTest(
        engine, cmd::encodeCreateProject(strProjectA, "幂等项目A",
                                         onlineEnv("op-idem-1", strAdmin, strSession, i64Now)));
    check(sp::parseJsonStrict(strFirst, "idem first").value("ok", false),
          "adminop 去重：首次执行成功");
    check(adminOpForTest(engine, "op-idem-1").has_value(),
          "adminop 去重：adminop/ 记录已写入");
    // 审计存在且不含敏感信息（只有操作者/来源/动作/目标/结果码）。
    const auto optAudit = metaStateForTest(engine)->getGeneric(
        MetaState::cfMeta(), keyAdminAudit("op-idem-1"));
    check(optAudit.has_value(), "adminop 去重：admin_audit/ 记录已写入");
    check(optAudit->find(strSession) == std::string::npos,
          "adminop 去重：审计不含会话摘要明文");

    // 同键同指纹回放：返回同一缓存结果，且**不二次施加业务更新**（项目 B 不会被建）。
    const std::string strReplay = applyCommandForTest(
        engine, cmd::encodeCreateProject(strProjectA, "幂等项目A",
                                         onlineEnv("op-idem-1", strAdmin, strSession, i64Now)));
    check(sp::parseJsonStrict(strReplay, "idem replay").value("ok", false),
          "adminop 去重：同键同指纹回放成功");
    // 同键异指纹（不同业务体：换成项目 B）→ 409 idempotency_conflict。
    const std::string strConflict = applyCommandForTest(
        engine, cmd::encodeCreateProject(strProjectB, "幂等项目B",
                                         onlineEnv("op-idem-1", strAdmin, strSession, i64Now)));
    const sp::Json jsConflict = sp::parseJsonStrict(strConflict, "idem conflict");
    check(!jsConflict.value("ok", true) &&
              jsConflict.value("code", "") == "idempotency_conflict",
          "adminop 去重：同键异指纹返回 idempotency_conflict");
    check(!metaStateForTest(engine)->getProjectRecord(strProjectB).has_value(),
          "adminop 去重：冲突请求不改状态（项目 B 未创建）");

    engine.stop();
}

// §5.9.3：权限复核——非管理员 / 已禁用 / 会话已撤销的操作者在 apply 被拒。
// 判别性：去掉 verifyAdminOperator 的任一分支 → 对应拒绝断言失败。
void testAdminOperatorAuthorization(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "admin-authz");
    sp::Config config = makeEngineConfig(pathRoot / "admin-authz");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "管理权限：引擎启动");
    waitEngineLeader(engine, "管理权限");

    const int64_t i64Now = 5000000;
    auto [strAdmin, strAdminSession] =
        seedAdminAndSession(engine, "admin-authz", "admin-authz", i64Now, i64Now + 3600000);
    // 非管理员用户 + 会话。
    const std::string strPlain = "user-plain";
    (void)applyCommandForTest(engine, cmd::encodeCreateWebUser(
        strPlain, "plain-user", "plain-user", "unused-hash", "Plain", i64Now,
        /*bAdmin=*/false));
    const std::string strPlainSession = sp::sha256Hex("ws-" + strPlain);
    (void)applyCommandForTest(engine, cmd::encodeCreateWebSession(
        strPlainSession, strPlain, "", "browser", "metadata", i64Now, i64Now + 3600000,
        sp::sha256Hex("csrf-plain")));

    // 非管理员被拒（forbidden）。
    const std::string strNonAdmin = applyCommandForTest(
        engine, cmd::encodeCreateProject("proj-nonadmin", "非管理员",
                                         onlineEnv("op-authz-nonadmin", strPlain,
                                                   strPlainSession, i64Now)));
    check(sp::parseJsonStrict(strNonAdmin, "nonadmin").value("code", "") == "forbidden",
          "管理权限：非管理员操作者在 apply 被拒（forbidden）");
    check(!metaStateForTest(engine)->getProjectRecord("proj-nonadmin").has_value(),
          "管理权限：被拒请求不改状态");

    // 会话未撤销但会话摘要不匹配（换一个 digest）→ unauthorized。
    const std::string strWrongSession = applyCommandForTest(
        engine, cmd::encodeCreateProject("proj-wrongsess", "错会话",
                                         onlineEnv("op-authz-wrongsess", strAdmin,
                                                   sp::sha256Hex("ws-does-not-exist"), i64Now)));
    check(sp::parseJsonStrict(strWrongSession, "wrongsess").value("code", "") == "unauthorized",
          "管理权限：会话无效的操作者被拒（unauthorized）");

    // 会话已撤销（用 revoke_web_session 直接吊销该会话）→ unauthorized。
    (void)applyCommandForTest(engine, cmd::encodeRevokeWebSession(strAdminSession));
    const std::string strRevokedSession = applyCommandForTest(
        engine, cmd::encodeCreateProject("proj-revsess", "撤销会话",
                                         onlineEnv("op-authz-revsess", strAdmin,
                                                   strAdminSession, i64Now)));
    check(sp::parseJsonStrict(strRevokedSession, "revsess").value("code", "") == "unauthorized",
          "管理权限：会话已撤销的操作者被拒（unauthorized）");

    // 操作者被禁用 → 用另一会话 + 先把该用户禁用（经离线来源避免自锁），再被拒。
    // 这里直接改状态机用户记录的 disabled（模拟"另一管理员已禁用他"）。
    const std::string strDisabledUser = "admin-disabled";
    auto [strDisabledId, strDisabledSession] =
        seedAdminAndSession(engine, strDisabledUser, "admin-disabled", i64Now, i64Now + 3600000);
    {
        // 走离线来源的管理命令把自己禁用（离线来源不做会话核验，模拟"别的管理员禁用"）。
        cmd::AdminEnvelope envOffline;
        envOffline.m_strAdminOpId = "op-disable-other";
        envOffline.m_strOperatorUserId = "offline-queue";
        envOffline.m_strSource = cmd::kAdminSourceOfflineQueue;
        envOffline.m_i64NowMs = i64Now;
        (void)applyCommandForTest(
            engine, cmd::encodeSetWebUserDisabled(strDisabledId, true, envOffline));
    }
    const std::string strDisabledOp = applyCommandForTest(
        engine, cmd::encodeCreateProject("proj-disabledop", "禁用操作者",
                                         onlineEnv("op-authz-disabled", strDisabledId,
                                                   strDisabledSession, i64Now)));
    check(sp::parseJsonStrict(strDisabledOp, "disabledop").value("code", "") == "forbidden",
          "管理权限：已禁用操作者在 apply 被拒（forbidden）");

    engine.stop();
}

// 在线管理 HTTP 入口（2026-10-14 裁决）。
// 本组覆盖网关/引擎在此波次新增的可在 C++ 侧确定性验证的部分：
//   1) admin_op_id 由（作用域, 幂等键）确定性生成（同输入同键、异输入异键）；
//   2) 在线信封来源固定为 online（构造侧无法产生 offline_queue）；
//   3) 管理端点权限初判（无会话 401、非管理员 403）；
//   4) 引擎 admin* 封装：在线来源命令 E2E 生效 + 同键同请求回放 + 同键异请求 409；
//   5) 禁用自己最后一个管理员被拒（cannot_disable_last_admin）。
// 判别性：任一断言在其对应修复被回退时会失败（见各处注释）。
// ============================================================================

// 管理端点权限初判（requireAdminSession，纯判据，无副作用）。断言不抛异常/抛 401/403。
void testAdminSessionGate() {
    // 无会话（旧项目令牌也不是用户会话）→ 401。
    {
        sp::RequestContext ctxRequest;
        bool bThrew = false;
        try {
            sp::requireAdminSession(ctxRequest);
        } catch (const sp::Error &errorGate) {
            bThrew = errorGate.m_nStatus == 401;
        }
        check(bThrew, "管理初判：无会话返回 401");
    }
    // 有普通用户会话（非管理员）→ 403。
    {
        sp::RequestContext ctxRequest;
        ctxRequest.m_bWebSession = true;
        ctxRequest.m_infoSession.m_strUserId = "u-plain";
        ctxRequest.m_infoSession.m_bAdmin = false;
        bool bThrew = false;
        try {
            sp::requireAdminSession(ctxRequest);
        } catch (const sp::Error &errorGate) {
            bThrew = errorGate.m_nStatus == 403;
        }
        check(bThrew, "管理初判：非管理员会话返回 403");
    }
    // 管理员会话 → 放行（不抛）。
    {
        sp::RequestContext ctxRequest;
        ctxRequest.m_bWebSession = true;
        ctxRequest.m_infoSession.m_strUserId = "u-admin";
        ctxRequest.m_infoSession.m_bAdmin = true;
        bool bAllowed = true;
        try {
            sp::requireAdminSession(ctxRequest);
        } catch (const sp::Error &) {
            bAllowed = false;
        }
        check(bAllowed, "管理初判：管理员会话放行");
    }
}

// admin_op_id 确定性生成：同（操作者, 方法, 资源, 键）恒得同一 ID；任一分量变化即变。
// 判别性：把 adminOpIdForOnline 改成引入随机数/时间 → "同输入同键" 断言失败。
void testAdminOpIdDeterminism() {
    using namespace sp::engine::cmd;
    const std::string strIdA = adminOpIdForOnline("user-1", "POST", "projects", "key-1");
    const std::string strIdA2 = adminOpIdForOnline("user-1", "POST", "projects", "key-1");
    check(strIdA == strIdA2, "admin_op_id：同（作用域,键）恒得同一 ID（重试幂等的前提）");
    check(strIdA.size() == 32, "admin_op_id：32 位十六进制");
    // 任一分量不同 → 不同 ID（作用域隔离：不同操作者/方法/资源/键互不串扰）。
    check(adminOpIdForOnline("user-2", "POST", "projects", "key-1") != strIdA,
          "admin_op_id：不同操作者得不同 ID");
    check(adminOpIdForOnline("user-1", "PATCH", "projects", "key-1") != strIdA,
          "admin_op_id：不同方法得不同 ID");
    check(adminOpIdForOnline("user-1", "POST", "tokens", "key-1") != strIdA,
          "admin_op_id：不同资源得不同 ID");
    check(adminOpIdForOnline("user-1", "POST", "projects", "key-2") != strIdA,
          "admin_op_id：不同幂等键得不同 ID");
    // 资源 ID 由 admin_op_id 派生：同键重试稳定，不同操作不同。
    check(deriveAdminResourceId(strIdA, "project") == deriveAdminResourceId(strIdA, "project"),
          "派生资源 ID：同 admin_op_id 同用途稳定");
    check(deriveAdminResourceId(strIdA, "project") != deriveAdminResourceId(strIdA, "user"),
          "派生资源 ID：不同用途不同");
}

// 引擎 admin* 封装端到端：在线命令生效、同键同请求回放同一结果、同键异请求 409。
// 判别性：去掉 admin_op_id 派生（每次随机）→ "同键回放" 断言失败；去掉去重 → 也失败。
void testAdminOnlineEndToEnd(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "admin-online");
    sp::Config config = makeEngineConfig(pathRoot / "admin-online");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "在线管理：引擎启动");
    waitEngineLeader(engine, "在线管理");

    // 直接投喂一个管理员用户 + 会话（模拟首管引导 + 登录）：admin* 封装信任入参里的
    // 操作者/会话摘要，apply 的 verifyAdminOperator 凭状态机里的用户/会话裁决。
    const int64_t i64Now = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
    auto [strAdmin, strSession] =
        seedAdminAndSession(engine, "admin-online-1", "admin-online", i64Now, i64Now + 3600000);

    // 建项目（ID 由 admin_op_id 派生，同键重试稳定）。
    const std::string strOpId =
        cmd::adminOpIdForOnline(strAdmin, "POST", "projects", "idem-online-1");
    EngineResult resCreate = engine.adminCreateProject(strAdmin, strSession, strOpId, "在线项目", "");
    check(resCreate.m_nStatus == 201, "在线管理：创建项目 201");
    const std::string strProject = resCreate.m_jsBody.value("project_id", "");
    check(!strProject.empty(), "在线管理：创建项目返回派生 project_id");
    check(metaStateForTest(engine)->getProjectRecord(strProject).has_value(),
          "在线管理：项目经 Raft 落盘");

    // 同键同请求重放：返回同一结果（缓存），不二次施加。
    EngineResult resReplay =
        engine.adminCreateProject(strAdmin, strSession, strOpId, "在线项目", "");
    check(resReplay.m_nStatus == 201, "在线管理：同键同请求回放 201");
    check(resReplay.m_jsBody.value("project_id", "") == strProject,
          "在线管理：同键同请求回放返回同一 project_id");

    // 同键异请求（不同项目名）→ 409 idempotency_conflict。
    EngineResult resConflict = engine.adminCreateProject(strAdmin, strSession, strOpId, "改名", "");
    check(resConflict.m_nStatus == 409 &&
              resConflict.m_jsBody["error"].value("code", "") == "idempotency_conflict",
          "在线管理：同键异请求 409 idempotency_conflict");

    // 签发令牌：明文进内存、摘要进状态机、响应只回摘要。明文必须是 64 位小写十六进制
    //（与 randomToken() 同形；接入层只放行 0-9a-f），非 hex 明文由
    // testTokenIssueRequiresLowerHex64 覆盖。
    const std::string strTokenPlain(64, 'a');
    const std::string strOpToken =
        cmd::adminOpIdForOnline(strAdmin, "POST", "tokens/" + strProject, "idem-online-token");
    EngineResult resToken =
        engine.adminIssueToken(strAdmin, strSession, strOpToken, strProject, true, strTokenPlain);
    check(resToken.m_nStatus == 201, "在线管理：签发令牌 201");
    check(resToken.m_jsBody.value("digest", "") == sp::tokenDigest(strTokenPlain),
          "在线管理：签发令牌响应返回摘要");
    check(resToken.m_jsBody.dump().find(strTokenPlain) == std::string::npos,
          "在线管理：响应不含令牌明文");
    const auto optTokenRaw = tokenForTest(engine, sp::tokenDigest(strTokenPlain));
    check(optTokenRaw.has_value() && optTokenRaw->find(strTokenPlain) == std::string::npos,
          "在线管理：状态机不存令牌明文（只存摘要与元数据）");
    // 令牌可用（明文鉴权）。
    check(engine.authenticate(strTokenPlain, false).m_nStatus == 200,
          "在线管理：签发令牌可鉴权（200）");

    // 吊销令牌：在线吊销后读路径立即拒绝（鉴权点查状态机最新摘要/水位）。
    const std::string strOpRevoke = cmd::adminOpIdForOnline(
        strAdmin, "DELETE", "tokens/" + sp::tokenDigest(strTokenPlain), "idem-online-revoke");
    EngineResult resRevoke = engine.adminRevokeToken(strAdmin, strSession, strOpRevoke,
                                                     sp::tokenDigest(strTokenPlain));
    check(resRevoke.m_nStatus == 200, "在线管理：吊销令牌 200");
    check(engine.authenticate(strTokenPlain, false).m_nStatus == 401,
          "在线管理：在线吊销后读路径立即拒绝（401）");

    // 建用户 + 授权 + 撤权。
    const std::string strOpUser =
        cmd::adminOpIdForOnline(strAdmin, "POST", "users", "idem-online-user");
    EngineResult resUser = engine.adminCreateUser(strAdmin, strSession, strOpUser, "onlineuser",
                                                  "onlineuser-pass-123", "Online User", false);
    check(resUser.m_nStatus == 201, "在线管理：创建用户 201");
    const std::string strUserId = resUser.m_jsBody.value("user_id", "");
    check(!strUserId.empty(), "在线管理：创建用户返回派生 user_id");
    const std::string strOpGrant = cmd::adminOpIdForOnline(
        strAdmin, "PUT", "users/" + strUserId + "/projects/" + strProject, "idem-online-grant");
    EngineResult resGrant = engine.adminSetUserProject(strAdmin, strSession, strOpGrant,
                                                       strUserId, strProject, true);
    check(resGrant.m_nStatus == 200, "在线管理：授权 200");
    check(metaStateForTest(engine)
              ->getGeneric(MetaState::cfMeta(), keyUserProject(strUserId, strProject))
              .has_value(),
          "在线管理：授权键已写");
    const std::string strOpRevokeGrant = cmd::adminOpIdForOnline(
        strAdmin, "DELETE", "users/" + strUserId + "/projects/" + strProject,
        "idem-online-revoke-grant");
    EngineResult resRevokeGrant = engine.adminRevokeUserProject(
        strAdmin, strSession, strOpRevokeGrant, strUserId, strProject);
    check(resRevokeGrant.m_nStatus == 200, "在线管理：撤权 200");
    check(!metaStateForTest(engine)
               ->getGeneric(MetaState::cfMeta(), keyUserProject(strUserId, strProject))
               .has_value(),
          "在线管理：撤权真删授权键（读权限一并消失）");

    // 非管理员操作者：初判放行也会在 apply 被拒（403）。
    const std::string strNonAdmin = "nonadmin-online";
    (void)applyCommandForTest(engine, cmd::encodeCreateWebUser(
        strNonAdmin, "nonadmin-online", "nonadmin-online", "unused-hash", "NonAdmin", i64Now,
        /*bAdmin=*/false));
    const std::string strNonAdminSession = sp::sha256Hex("ws-" + strNonAdmin);
    (void)applyCommandForTest(engine, cmd::encodeCreateWebSession(
        strNonAdminSession, strNonAdmin, "", "browser", "metadata", i64Now, i64Now + 3600000,
        sp::sha256Hex("csrf-nonadmin")));
    const std::string strOpNonAdmin =
        cmd::adminOpIdForOnline(strNonAdmin, "POST", "projects", "idem-nonadmin");
    EngineResult resNonAdmin = engine.adminCreateProject(strNonAdmin, strNonAdminSession,
                                                         strOpNonAdmin, "非管理员项目", "");
    check(resNonAdmin.m_nStatus == 403, "在线管理：非管理员操作者在 apply 被拒（403）");

    // 禁用自己最后一个管理员：apply 明确拒绝（cannot_disable_last_admin，409）。
    const std::string strOpSelfDisable = cmd::adminOpIdForOnline(
        strAdmin, "PATCH", "users/" + strAdmin, "idem-self-disable");
    EngineResult resSelfDisable =
        engine.adminSetUserDisabled(strAdmin, strSession, strOpSelfDisable, strAdmin, true);
    check(resSelfDisable.m_nStatus == 409 &&
              resSelfDisable.m_jsBody["error"].value("code", "") == "cannot_disable_last_admin",
          "在线管理：禁用自己最后一个管理员被拒（409 cannot_disable_last_admin）");

    engine.stop();
}

// ================== 「功能标记的管理命令层启用入口」==================
// §4「已决（2026-10-15）」+ §5.3：feature/safe_blob_gc 与 feature/chunkref_index
// 此前只有引擎方法/编码器，**没有任何管理命令层入口**——Manifest/发布复核与
// chunkrefs 索引的启用与回填因此永远不会开始。本用例钉住入口的全部可观察约束：
//   ① 启用经 applyAdminCommand 施加：标记、adminop/ 去重记录与 admin_audit/ 审计在**同一
//      WriteBatch** 落盘；审计只记操作者/来源/动作/结果，不含会话摘要等凭据；
//   ② 幂等重放（同 admin_op_id 同指纹回同一缓存结果）；同键异指纹 → idempotency_conflict；
//   ③ apply 内按操作者复核**当前**权限：非管理员 forbidden、会话无效 unauthorized，且
//      拒绝路径**不写任何状态**；
//   ④ 只允许启用（撤销 = 回滚流程，不在本入口）；重复启用不得把 chunkref 的回填完成标志
//      抹回 false；
//   ⑤ 提交侧 cv 门控照旧：启用命令按登记表注入版本，凑不齐多数派时 cluster_version_too_old；
//   ⑥ 两个标记随快照往返（旧快照缺键 = 未启用，保守方向）。
// 判别性：删掉 applyCommandBody 里两名 op 到 applyAdminCommand 的分派（或让启用分支绕过
// adminop/ 直接写标记）→"启用成功/标记已启用/审计已落盘"断言失败；把登记表里
// admin_enable_safe_blob_gc 改回未登记（基线）→ 门控断言失败。
void testAdminFeatureFlagEnable(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "admin-feature");
    sp::Config config = makeEngineConfig(pathRoot / "admin-feature");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "功能标记启用：引擎启动");
    waitEngineLeader(engine, "功能标记启用");

    constexpr int64_t kNow = 1000000;
    auto [strAdmin, strSession] =
        seedAdminAndSession(engine, "admin-flag", "admin-flag", kNow, kNow + 3600000);
    // 非管理员用户 + 有效会话：验证 apply 内的操作者权限复核（网关初判不能代替它）。
    (void)applyCommandForTest(engine, cmd::encodeCreateWebUser(
        "user-plain", "user-plain", "user-plain", "unused-hash", "Plain", kNow,
        /*bAdmin=*/false));
    const std::string strPlainSession = sp::sha256Hex("ws-user-plain");
    (void)applyCommandForTest(engine, cmd::encodeCreateWebSession(
        strPlainSession, "user-plain", "", "browser", "metadata", kNow, kNow + 3600000,
        sp::sha256Hex("csrf-plain")));

    // 命令 JSON 手写：本用例断言的就是**命令字段契约**（op / admin_op_id / operator_user_id /
    // session_digest / source / now_ms / enabled），字段改名必须让它失败。
    auto buildFlag = [kNow](const std::string &strOp, const std::string &strOpId,
                                const std::string &strOperator, const std::string &strSessionId,
                                bool bEnabled) {
        return sp::dumpJson({{"op", strOp},
                             {"enabled", bEnabled},
                             {"admin_op_id", strOpId},
                             {"operator_user_id", strOperator},
                             {"session_digest", strSessionId},
                             {"source", "online"},
                             {"now_ms", kNow}});
    };

    check(!engine.safeBlobGcEnabled(), "功能标记启用：safe_blob_gc 初始未启用");
    const std::string strEnableSafe =
        buildFlag("admin_enable_safe_blob_gc", "op-flag-safe", strAdmin, strSession, true);
    const std::string strSafeRes = applyCommandForTest(engine, strEnableSafe);
    check(sp::parseJsonStrict(strSafeRes, "admin_enable_safe_blob_gc").value("ok", false),
          "功能标记启用：管理命令层启用 safe_blob_gc 成功");
    check(engine.safeBlobGcEnabled(), "功能标记启用：safe_blob_gc 标记已写入 meta CF");
    check(adminOpForTest(engine, "op-flag-safe").has_value(),
          "功能标记启用：adminop/ 去重记录与标记同批落盘");
    const auto optAudit = metaStateForTest(engine)->getGeneric(MetaState::cfMeta(),
                                                               keyAdminAudit("op-flag-safe"));
    check(optAudit.has_value(), "功能标记启用：admin_audit/ 审计与标记同批落盘");
    if (optAudit.has_value()) {
        check(optAudit->find("session_digest") == std::string::npos &&
                  optAudit->find(strSession) == std::string::npos,
              "功能标记启用：审计不含会话摘要等凭据");
        check(sp::parseJsonStrict(*optAudit, "audit").value("action", std::string()) ==
                  "admin_enable_safe_blob_gc",
              "功能标记启用：审计记录动作名");
    }
    // 幂等重放：同 admin_op_id 同载荷 → 同一缓存结果（不重复施加）。
    check(applyCommandForTest(engine, strEnableSafe) == strSafeRes,
          "功能标记启用：同键同载荷重放返回同一缓存结果");
    // 同键**异业务载荷** → 409 idempotency_conflict（信封字段如 now_ms 不计入指纹，
    // 业务字段 enabled 计入；重试不得改写键，新载荷必须换新 admin_op_id）。
    const std::string strConflict = applyCommandForTest(
        engine, sp::dumpJson({{"op", "admin_enable_safe_blob_gc"},
                              {"enabled", false},
                              {"admin_op_id", "op-flag-safe"},
                              {"operator_user_id", strAdmin},
                              {"session_digest", strSession},
                              {"source", "online"},
                              {"now_ms", kNow}}));
    check(sp::parseJsonStrict(strConflict, "conflict").value("code", std::string()) ==
              "idempotency_conflict",
          "功能标记启用：同 admin_op_id 异指纹返回 idempotency_conflict");

    // ③ 非管理员 → forbidden，且绝不写标记（"拒绝路径不写状态"）。
    const std::string strPlainTry = applyCommandForTest(
        engine, buildFlag("admin_enable_chunkref_index", "op-plain-1", "user-plain",
                          strPlainSession, true));
    check(sp::parseJsonStrict(strPlainTry, "plain").value("code", std::string()) == "forbidden",
          "功能标记启用：apply 内按操作者复核拒绝非管理员（forbidden）");
    check(!metaStateForTest(engine)->chunkRefIndexEnabled(),
          "功能标记启用：非管理员被拒后 chunkref 标记仍未启用");
    // 会话无效（摘要不存在）→ unauthorized。
    const std::string strBadSession = applyCommandForTest(
        engine, buildFlag("admin_enable_chunkref_index", "op-badsess-1", strAdmin,
                          sp::sha256Hex("no-such-session"), true));
    check(sp::parseJsonStrict(strBadSession, "badsession").value("code", std::string()) ==
              "unauthorized",
          "功能标记启用：会话无效时 apply 拒绝（unauthorized）");
    check(!metaStateForTest(engine)->chunkRefIndexEnabled(),
          "功能标记启用：无效会话被拒后 chunkref 标记仍未启用");

    // chunkref 索引启用（cv=2 管理命令）：只置 enabled，不碰回填完成标志。
    const std::string strEnableRef = applyCommandForTest(
        engine, buildFlag("admin_enable_chunkref_index", "op-flag-ref", strAdmin, strSession,
                          true));
    check(sp::parseJsonStrict(strEnableRef, "admin_enable_chunkref_index").value("ok", false),
          "功能标记启用：管理命令层启用 chunkref_index 成功");
    check(metaStateForTest(engine)->chunkRefIndexEnabled(),
          "功能标记启用：chunkref_index 标记已启用");
    check(!metaStateForTest(engine)->chunkRefIndexBackfillComplete(),
          "功能标记启用：启用动作不越权把回填标志置为完成（回填只由回填任务推进）");
    // 回填完成（既有 op，由回填任务发起）后重复"启用"不得抹掉完成标志。
    (void)applyCommandForTest(engine, cmd::encodeSetChunkRefIndexEnabled(true, true));
    check(metaStateForTest(engine)->chunkRefIndexBackfillComplete(),
          "功能标记启用：回填完成后 chunkRefIndexReady 前提成立");
    const std::string strReEnableRef = applyCommandForTest(
        engine, buildFlag("admin_enable_chunkref_index", "op-flag-ref-2", strAdmin, strSession,
                          true));
    check(sp::parseJsonStrict(strReEnableRef, "re-enable").value("ok", false) &&
              metaStateForTest(engine)->chunkRefIndexBackfillComplete(),
          "功能标记启用：重复启用是幂等的，不回退回填完成标志");

    // ⑥ 两个标记随快照往返。
    const std::string strSnapshot = metaStateForTest(engine)->snapshotJson();
    engine.stop();
    fs::remove_all(pathRoot / "admin-feature-restore");
    MetaState metaRestore(makeEngineConfig(pathRoot / "admin-feature-restore"), "node-2");
    metaRestore.open();
    check(metaRestore.restoreSnapshotJson(strSnapshot), "功能标记启用：恢复快照成功");
    check(metaRestore.safeBlobGcEnabled() && metaRestore.chunkRefIndexEnabled() &&
              metaRestore.chunkRefIndexBackfillComplete(),
          "功能标记启用：两个标记都随快照保存与恢复");
    metaRestore.close();

    // ⑤ 提交侧 cv 门控：命令**不带 cv 字段**，由登记表注入（判别性：未登记则按基线短路放行）。
    sp::Config configGate = makeEngineConfig(pathRoot / "admin-feature-gate");
    configGate.m_strNodeId = "node-1";
    configGate.m_vClusterNodes = {"node-1", "node-2", "node-3"};
    DistributedEngine gateEngine(configGate, manualMetricsComponentsForTest());
    const std::string strGateCmd = sp::dumpJson({{"op", "admin_enable_safe_blob_gc"},
                                                 {"enabled", true},
                                                 {"admin_op_id", "op-gate-1"},
                                                 {"operator_user_id", strAdmin},
                                                 {"session_digest", strSession},
                                                 {"source", "online"},
                                                 {"now_ms", kNow}});
    // 3 投票成员（quorum=2）：自己(cv=3) + node-2(cv=3) → 多数 → 门控放行
    // （无 Raft 时返回 nullopt，但只要不是 cluster_version_too_old 即表示门控已放行）。
    setPeerCommandVersionForTest(gateEngine, "node-2", cmd::kCurrentCommandVersion);
    const auto optPassed = commitForTest(gateEngine, strGateCmd);
    check(!optPassed.has_value() ||
              sp::parseJsonStrict(*optPassed, "gate-pass").value("code", std::string()) !=
                  "cluster_version_too_old",
          "功能标记启用：cv=3 启用命令在多数派支持时通过提交门控");
    // node-2 只上报 2 → 只有自己 1 票 → 1 < 2 → fail-closed。
    setPeerCommandVersionForTest(gateEngine, "node-2", 2);
    const auto optRejected = commitForTest(gateEngine, strGateCmd);
    check(optRejected.has_value() &&
              sp::parseJsonStrict(*optRejected, "gate-reject").value("code", std::string()) ==
                  "cluster_version_too_old",
          "功能标记启用：凑不齐多数派时 cv=3 启用命令被拒为 cluster_version_too_old");
    // chunkref 启用登记为 cv=2（§5.3：全集群具备 cv=2 能力才可提交该标记）。
    check(cmd::minimumCommandVersionForOp("admin_enable_chunkref_index") ==
                  cmd::kAdminIndexCommandVersion &&
              cmd::minimumCommandVersionForOp("admin_enable_safe_blob_gc") ==
                  cmd::kBlobGcCommandVersion,
          "功能标记启用：启用命令按登记表标 cv（chunkref=2、safe_blob_gc=3）");

    // 混跑测试缝（内存版；多进程 smoke 用编译期门控的同语义环境变量）：只**下调**上报的
    // 命令版本，且本节点的自票与
    // 上报口径一致（fail-closed 方向）。判别性：把自票改回 kCurrentCommandVersion →
    // "覆盖为 2 后凑不齐多数"这条断言失败（自己仍按 3 计票 → 恰好 2 票 → 放行）。
    {
        DistributedEngine seamBase(configGate, manualMetricsComponentsForTest());
        setPeerCommandVersionForTest(seamBase, "node-2", cmd::kCurrentCommandVersion);
        const auto optNoOverride = commitForTest(seamBase, strGateCmd);
        check(!optNoOverride.has_value() ||
                  sp::parseJsonStrict(*optNoOverride, "no-override").value("code", std::string()) !=
                      "cluster_version_too_old",
              "功能标记启用：未覆盖上报版本时自己+node-2 恰为多数（门控放行）");
    }
    {
        DistributedEngine seamOld(configGate, manualMetricsComponentsForTest());
        setCommandVersionReportForTest(seamOld, 2);
        setPeerCommandVersionForTest(seamOld, "node-2", cmd::kCurrentCommandVersion);
        const auto optOverride = commitForTest(seamOld, strGateCmd);
        check(optOverride.has_value() &&
                  sp::parseJsonStrict(*optOverride, "override").value("code", std::string()) ==
                      "cluster_version_too_old",
              "功能标记启用：上报版本下调为 2 时自票同步下调，只剩 1 票 → 拒绝");
    }
}

// 第三个标记：conversion_cancel_resolution 的**管理命令层启用入口**（
// §3.1 第 1/3 条 / §9）。标记本身、无信封 op（enable_conversion_cancel_resolution，cv=3）、
// metastate 访问器与状态机内的裁决分支已由落地；本用例钉住新增的管理入口与它
// 必须继承的既有契约：
//   ① 管理 op 的 cv 是**字面 3**：登记值与编码器写进命令的 cv 一致，且都不是"未登记→
//      基线"的默认值——未登记会让提交侧门控按 cv=1 放行，混跑窗口里旧成员会静默接受
//      带信封的管理命令（绕过去重/审计/操作者复核）；
//   ② 经 applyAdminCommand 施加：标记、adminop/ 去重记录与 admin_audit/ 审计在**同一
//      WriteBatch**；审计只记操作者/来源/动作/结果，不含会话摘要等凭据；
//   ③ 幂等重放（同 admin_op_id 同载荷回同一缓存结果），同键异业务载荷 → 409
//      idempotency_conflict；
//   ④ apply 内按操作者复核**当前**权限：非管理员 forbidden、会话无效 unauthorized，
//      且拒绝路径不写任何状态；
//   ⑤ 启用是**纯边界命令**：只写 feature/conversion_cancel_resolution = {"enabled":true}，
//      不改任何任务记录（值里不得出现 enabled 以外的字段）；
//   ⑥ 标记随快照往返；旧快照缺键 = 未启用（保守方向）。
// 判别性：摘掉 applyCommandBody 里该 op 到 applyAdminCommand 的分派 → 落链尾 fail-stop
//（结果 {"apply_halted":true}），"启用成功/标记已写入"断言立即失败；把登记表里的该行删掉
// → ① 的 cv 断言与门控断言失败。
void testAdminConversionCancelResolutionFlagEnable(const fs::path &pathRoot) {
    using namespace sp::engine;

    // ① 字面 cv 登记（与命令二进制版本常量解耦；此处只对比登记值与编码值）。
    check(cmd::minimumCommandVersionForOp("admin_enable_conversion_cancel_resolution") ==
              cmd::kCancelResolutionCommandVersion &&
              cmd::kCancelResolutionCommandVersion == 3ULL,
          "第三标记启用：管理 op 按字面常量登记为 cv=3");
    check(cmd::minimumCommandVersionForOp("admin_enable_conversion_cancel_resolution") !=
              cmd::kCommandVersionBaseline,
          "第三标记启用：管理 op 已登记，不是'未登记→基线'的默认值");
    {
        // 编码器写进命令的 cv 必须与登记值一致：两者漂移会让提交侧门控按错版本裁决。
        cmd::AdminEnvelope env;
        env.m_strAdminOpId = "op-cv-probe";
        env.m_strOperatorUserId = "probe-operator";
        env.m_strSource = cmd::kAdminSourceOnline;
        env.m_i64NowMs = 1;
        const sp::Json jsEncoded = sp::parseJsonStrict(
            cmd::encodeAdminEnableConversionCancelResolution(env), "cv probe");
        check(jsEncoded.value("op", std::string()) == "admin_enable_conversion_cancel_resolution" &&
                  jsEncoded.value("cv", 0ULL) ==
                      cmd::minimumCommandVersionForOp("admin_enable_conversion_cancel_resolution"),
              "第三标记启用：编码器写入的 cv 与登记值一致");
    }

    fs::remove_all(pathRoot / "admin-cancel-flag");
    sp::Config config = makeEngineConfig(pathRoot / "admin-cancel-flag");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "第三标记启用：引擎启动");
    waitEngineLeader(engine, "第三标记启用");

    constexpr int64_t kNow = 1000000;
    auto [strAdmin, strSession] =
        seedAdminAndSession(engine, "admin-cancel", "admin-cancel", kNow, kNow + 3600000);
    // 非管理员 + 有效会话：验证 apply 内的操作者权限复核（网关初判不能代替它）。
    (void)applyCommandForTest(engine, cmd::encodeCreateWebUser(
                                           "user-plain", "user-plain", "user-plain",
                                           "unused-hash", "Plain", kNow, /*bAdmin=*/false));
    const std::string strPlainSession = sp::sha256Hex("ws-user-plain");
    (void)applyCommandForTest(engine, cmd::encodeCreateWebSession(
                                           strPlainSession, "user-plain", "", "browser",
                                           "metadata", kNow, kNow + 3600000,
                                           sp::sha256Hex("csrf-plain")));

    // 命令 JSON 手写：本用例断言的就是**命令字段契约**（op / admin_op_id / operator_user_id /
    // session_digest / source / now_ms / enabled），字段改名必须让它失败。
    auto buildFlag = [kNow](const std::string &strOpId, const std::string &strOperator,
                                const std::string &strSessionId, bool bEnabled) {
        return sp::dumpJson({{"op", "admin_enable_conversion_cancel_resolution"},
                             {"enabled", bEnabled},
                             {"admin_op_id", strOpId},
                             {"operator_user_id", strOperator},
                             {"session_digest", strSessionId},
                             {"source", "online"},
                             {"now_ms", kNow}});
    };

    check(!engine.conversionCancelResolutionEnabled(),
          "第三标记启用：conversion_cancel_resolution 初始未启用（键缺失 = 未启用）");

    // ② 启用成功：标记、adminop/ 与 admin_audit/ 同批落盘。
    const std::string strEnable =
        buildFlag("op-flag-cancel", strAdmin, strSession, true);
    const std::string strEnableRes = applyCommandForTest(engine, strEnable);
    const sp::Json jsEnable = sp::parseJsonStrict(strEnableRes, "admin_enable_cancel");
    check(jsEnable.value("ok", false) && !jsEnable.value("apply_halted", false),
          "第三标记启用：管理命令层启用 conversion_cancel_resolution 成功");
    check(engine.conversionCancelResolutionEnabled(),
          "第三标记启用：标记已写入 meta CF");
    check(adminOpForTest(engine, "op-flag-cancel").has_value(),
          "第三标记启用：adminop/ 去重记录与标记同批落盘");
    const auto optAudit =
        metaStateForTest(engine)->getGeneric(MetaState::cfMeta(), keyAdminAudit("op-flag-cancel"));
    check(optAudit.has_value(), "第三标记启用：admin_audit/ 审计与标记同批落盘");
    if (optAudit.has_value()) {
        const sp::Json jsAudit = sp::parseJsonStrict(*optAudit, "audit");
        check(optAudit->find("session_digest") == std::string::npos &&
                  optAudit->find(strSession) == std::string::npos,
              "第三标记启用：审计不含会话摘要等凭据");
        check(jsAudit.value("action", std::string()) ==
                      "admin_enable_conversion_cancel_resolution" &&
                  jsAudit.value("target", std::string()) ==
                      "feature/conversion_cancel_resolution",
              "第三标记启用：审计记录动作名与目标标记键");
    }

    // ⑤ 纯边界命令：标记值只有 enabled（不得顺手写任何别的东西）。
    {
        const auto optRaw = metaStateForTest(engine)->getGeneric(
            MetaState::cfMeta(), keyConversionCancelResolutionFeature());
        check(optRaw.has_value(), "第三标记启用：标记键存在");
        if (optRaw.has_value()) {
            const sp::Json jsFlag = sp::parseJsonStrict(*optRaw, "cancel flag");
            check(jsFlag.value("enabled", false) && jsFlag.size() == 1,
                  "第三标记启用：标记值只有 enabled（纯边界命令，不改任务记录）");
        }
    }

    // ③ 幂等：同键同载荷 → 同一缓存结果；同键异载荷 → idempotency_conflict。
    check(applyCommandForTest(engine, strEnable) == strEnableRes,
          "第三标记启用：同键同载荷重放返回同一缓存结果");
    const std::string strConflict =
        applyCommandForTest(engine, buildFlag("op-flag-cancel", strAdmin, strSession, false));
    check(sp::parseJsonStrict(strConflict, "conflict").value("code", std::string()) ==
              "idempotency_conflict",
          "第三标记启用：同 admin_op_id 异载荷返回 idempotency_conflict");
    // 冲突不得改写标记（未启用方向也一样：这里是拒绝而非降级）。
    check(engine.conversionCancelResolutionEnabled(),
          "第三标记启用：异载荷冲突不改变已写入的标记");

    // ④ apply 内按操作者复核当前权限，拒绝路径不写状态（换一个尚未启用的标记键验证）。
    fs::remove_all(pathRoot / "admin-cancel-flag-auth");
    {
        sp::Config configAuth = makeEngineConfig(pathRoot / "admin-cancel-flag-auth");
        configAuth.m_strNodeId = "node-1";
        configAuth.m_vClusterNodes = {"node-1"};
        DistributedEngine engineAuth(configAuth, manualMetricsComponentsForTest());
        check(engineAuth.start(), "第三标记启用：权限复核用引擎启动");
        waitEngineLeader(engineAuth, "第三标记启用权限复核");
        auto [strAdminA, strSessionA] = seedAdminAndSession(engineAuth, "admin-cancel-a",
                                                            "admin-cancel-a", kNow,
                                                            kNow + 3600000);
        (void)applyCommandForTest(engineAuth, cmd::encodeCreateWebUser(
                                                  "user-plain", "user-plain", "user-plain",
                                                  "unused-hash", "Plain", kNow,
                                                  /*bAdmin=*/false));
        const std::string strPlainSessionA = sp::sha256Hex("ws-user-plain");
        (void)applyCommandForTest(engineAuth, cmd::encodeCreateWebSession(
                                                  strPlainSessionA, "user-plain", "", "browser",
                                                  "metadata", kNow, kNow + 3600000,
                                                  sp::sha256Hex("csrf-plain")));
        auto buildAuthFlag = [kNow](const std::string &strOpId, const std::string &strOperator,
                                        const std::string &strSessionId) {
            return sp::dumpJson({{"op", "admin_enable_conversion_cancel_resolution"},
                                 {"enabled", true},
                                 {"admin_op_id", strOpId},
                                 {"operator_user_id", strOperator},
                                 {"session_digest", strSessionId},
                                 {"source", "online"},
                                 {"now_ms", kNow}});
        };
        const std::string strPlainTry = applyCommandForTest(
            engineAuth, buildAuthFlag("op-plain-cancel", "user-plain", strPlainSessionA));
        check(sp::parseJsonStrict(strPlainTry, "plain").value("code", std::string()) == "forbidden",
              "第三标记启用：apply 内复核拒绝非管理员（forbidden）");
        check(!engineAuth.conversionCancelResolutionEnabled(),
              "第三标记启用：非管理员被拒后标记仍未启用");
        const std::string strBadSession = applyCommandForTest(
            engineAuth, buildAuthFlag("op-badsess-cancel", strAdminA,
                                      sp::sha256Hex("no-such-session")));
        check(sp::parseJsonStrict(strBadSession, "badsession").value("code", std::string()) ==
                  "unauthorized",
              "第三标记启用：会话无效时 apply 拒绝（unauthorized）");
        check(!engineAuth.conversionCancelResolutionEnabled(),
              "第三标记启用：无效会话被拒后标记仍未启用");
        engineAuth.stop();
    }

    // ⑥ 标记随快照往返（v2/format:3 全量快照）。
    const std::string strSnapshot = metaStateForTest(engine)->snapshotJson();
    engine.stop();
    fs::remove_all(pathRoot / "admin-cancel-flag-restore");
    MetaState metaRestore(makeEngineConfig(pathRoot / "admin-cancel-flag-restore"), "node-2");
    metaRestore.open();
    check(metaRestore.restoreSnapshotJson(strSnapshot), "第三标记启用：恢复快照成功");
    check(metaRestore.conversionCancelResolutionEnabled(),
          "第三标记启用：标记随快照保存与恢复");
    metaRestore.close();

    // ⑦ 提交侧 cv=3 门控照旧：启用命令按登记表注入版本，凑不齐多数派时
    // cluster_version_too_old（判别性：该 op 未登记 → 基线 cv=1 → 门控放行，断言失败）。
    sp::Config configGate = makeEngineConfig(pathRoot / "admin-cancel-flag-gate");
    configGate.m_strNodeId = "node-1";
    configGate.m_vClusterNodes = {"node-1", "node-2", "node-3"};
    DistributedEngine gateEngine(configGate, manualMetricsComponentsForTest());
    const std::string strGateCmd = sp::dumpJson({{"op", "admin_enable_conversion_cancel_resolution"},
                                                 {"enabled", true},
                                                 {"admin_op_id", "op-gate-cancel"},
                                                 {"operator_user_id", strAdmin},
                                                 {"session_digest", strSession},
                                                 {"source", "online"},
                                                 {"now_ms", kNow}});
    // 3 投票成员（quorum=2）：自己(cv=3) + node-2(cv=3) → 多数 → 门控放行。
    setPeerCommandVersionForTest(gateEngine, "node-2", cmd::kCurrentCommandVersion);
    const auto optPassed = commitForTest(gateEngine, strGateCmd);
    check(!optPassed.has_value() ||
              sp::parseJsonStrict(*optPassed, "gate-pass").value("code", std::string()) !=
                  "cluster_version_too_old",
          "第三标记启用：cv=3 启用命令在多数派支持时通过提交门控");
    // node-2 只上报 2 → 只有自己 1 票 → 1 < 2 → fail-closed。
    setPeerCommandVersionForTest(gateEngine, "node-2", 2);
    const auto optRejected = commitForTest(gateEngine, strGateCmd);
    check(optRejected.has_value() &&
              sp::parseJsonStrict(*optRejected, "gate-reject").value("code", std::string()) ==
                  "cluster_version_too_old",
          "第三标记启用：凑不齐多数派时 cv=3 启用命令被拒为 cluster_version_too_old");
}

// §9 第 1/2/3/9 条：确定性失败的首结果不可变。
void testAdminDeterministicFailureFirstResult(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "admin-result-first");
    sp::Config config = makeEngineConfig(pathRoot / "admin-result-first");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "失败首结果：引擎启动");
    waitEngineLeader(engine, "失败首结果");
    MetaState *pMeta = metaStateForTest(engine);

    constexpr int64_t kNow = 7100000;
    auto [strAdmin, strSession] =
        seedAdminAndSession(engine, "admin-r07f", "admin-r07f", kNow, kNow + 3600000);
    const std::string strLateUser = "user-r07f-late";
    const std::string strCorruptUser = "user-r07f-corrupt";
    // 不可解析的用户记录：apply 只能确定性地判 invalid_state（不得静默当不存在）。
    check(pMeta->putGeneric(MetaState::cfMeta(), keyUser(strCorruptUser), "{not-json"),
          "失败首结果：预置不可解析的用户记录");
    // 复制边界：先建立边界，其后的确定性失败才应落盘首结果（边界之前的用例见标记用例）。
    check(seedAdminResultBoundaryForTest(engine, kNow),
          "失败首结果：置位 feature/admin_result_v1 边界");

    // 命令手写：本组用例断言的就是命令字段契约（op / 信封字段 / 业务字段）。
    auto fnCmd = [&](const std::string &strOp, const std::string &strOpId, sp::Json jsBody) {
        jsBody["op"] = strOp;
        jsBody["admin_op_id"] = strOpId;
        jsBody["operator_user_id"] = strAdmin;
        jsBody["session_digest"] = strSession;
        jsBody["source"] = "online";
        jsBody["now_ms"] = kNow;
        return sp::dumpJson(jsBody);
    };

    // ---- ① 不存在项目：失败也留下首结果与审计，且不施加业务写入 ----
    const std::string strProj = "proj-r07f-late";
    const std::string strGrantCmd = fnCmd(
        "admin_set_web_user_project", "op-r07f-grant-1",
        sp::Json{{"user_id", strAdmin}, {"project_id", strProj}, {"can_write", true}});
    const int64_t nAuditBefore = adminAuditCountForTest(engine);
    const sp::Json jsFail1 =
        sp::parseJsonStrict(applyCommandForTest(engine, strGrantCmd), "r07f-grant-1");
    check(!jsFail1.value("ok", true) && jsFail1.value("code", std::string()) == "not_found",
          "失败首结果：项目不存在是确定性失败（not_found）");
    const auto optOp1 = adminOpForTest(engine, "op-r07f-grant-1");
    check(optOp1.has_value(), "失败首结果：确定性失败也写入 adminop/ 首结果缓存");
    if (optOp1.has_value()) {
        const sp::Json jsCached = sp::parseJsonStrict(*optOp1, "r07f adminop");
        check(jsCached.value("result", sp::Json::object()).value("code", std::string()) == "not_found",
              "失败首结果：缓存记录的是失败结果码");
        check(!jsCached.value("fingerprint", std::string()).empty(),
              "失败首结果：缓存记录请求指纹（同键异指纹据此判冲突）");
    }
    check(adminAuditCountForTest(engine) == nAuditBefore + 1,
          "失败首结果：确定性失败产生且只产生一条审计");
    const auto optAudit1 = pMeta->getGeneric(MetaState::cfMeta(), keyAdminAudit("op-r07f-grant-1"));
    check(optAudit1.has_value(), "失败首结果：确定性失败也留下 admin_audit/ 审计");
    const std::string strAudit1 = optAudit1.value_or(std::string());
    if (optAudit1.has_value()) {
        const sp::Json jsAudit1 = sp::parseJsonStrict(*optAudit1, "r07f audit");
        check(jsAudit1.value("action", std::string()) == "admin_set_web_user_project" &&
                  jsAudit1.value("target", std::string()) == strAdmin + "/" + strProj &&
                  jsAudit1.value("result_code", std::string()) == "not_found" &&
                  jsAudit1.value("ok", true) == false,
              "失败首结果：审计记录动作/目标/失败结果码");
        check(optAudit1->find(strSession) == std::string::npos,
              "失败首结果：审计不含会话摘要等凭据");
    }
    check(!pMeta->getGeneric(MetaState::cfMeta(), keyUserProject(strAdmin, strProj)).has_value(),
          "失败首结果：失败不施加业务写入（无授权键）");

    // ---- ② 修复前置条件（项目后来创建）→ 同键重试仍返回首失败 ----
    const sp::Json jsCreate = sp::parseJsonStrict(
        applyCommandForTest(engine, fnCmd("create_project", "op-r07f-proj",
                                          sp::Json{{"project_id", strProj},
                                                   {"project_name", "r07f"}})),
        "r07f create-proj");
    check(jsCreate.value("ok", false), "失败首结果：修复前置条件——项目创建成功");
    const sp::Json jsFail2 =
        sp::parseJsonStrict(applyCommandForTest(engine, strGrantCmd), "r07f-grant-1-replay");
    check(!jsFail2.value("ok", true) && jsFail2.value("code", std::string()) == "not_found",
          "失败首结果：目标后来创建也不改写首失败（同键重试仍 not_found）");
    check(!pMeta->getGeneric(MetaState::cfMeta(), keyUserProject(strAdmin, strProj)).has_value(),
          "失败首结果：同键重试不施加此前失败的业务写入");
    if (!strAudit1.empty()) {
        const auto optAuditAgain =
            pMeta->getGeneric(MetaState::cfMeta(), keyAdminAudit("op-r07f-grant-1"));
        check(optAuditAgain.has_value() && *optAuditAgain == strAudit1,
              "失败首结果：重放不改写既有审计记录（每个首结果只有一条）");
    }

    // ---- ③ 业务条件修正后必须换新 admin_op_id：新键成功并真正写授权键 ----
    const sp::Json jsOk = sp::parseJsonStrict(
        applyCommandForTest(engine, fnCmd("admin_set_web_user_project", "op-r07f-grant-2",
                                          sp::Json{{"user_id", strAdmin},
                                                   {"project_id", strProj},
                                                   {"can_write", true}})),
        "r07f-grant-2");
    check(jsOk.value("ok", false), "失败首结果：换新 admin_op_id 后同一业务条件成功");
    check(pMeta->getGeneric(MetaState::cfMeta(), keyUserProject(strAdmin, strProj)).has_value(),
          "失败首结果：新键才真正写授权键");

    // ---- ④ 同键异指纹 → 409，且不改写既有首结果 ----
    const sp::Json jsConflict = sp::parseJsonStrict(
        applyCommandForTest(engine, fnCmd("admin_set_web_user_project", "op-r07f-grant-1",
                                          sp::Json{{"user_id", strAdmin},
                                                   {"project_id", strProj},
                                                   {"can_write", false}})),
        "r07f-conflict");
    check(jsConflict.value("code", std::string()) == "idempotency_conflict",
          "失败首结果：同键异指纹仍是 409 idempotency_conflict");
    if (optOp1.has_value()) {
        const auto optOpAfter = adminOpForTest(engine, "op-r07f-grant-1");
        check(optOpAfter.has_value() && *optOpAfter == *optOp1,
              "失败首结果：异指纹冲突不改写既有首结果缓存");
    }

    // ---- ⑤ 不存在用户：与"不存在项目"同构（先失败，用户后来创建仍返回首失败） ----
    const std::string strGrantUserCmd = fnCmd(
        "admin_set_web_user_project", "op-r07f-grantuser-1",
        sp::Json{{"user_id", strLateUser}, {"project_id", strProj}, {"can_write", true}});
    const sp::Json jsUserFail =
        sp::parseJsonStrict(applyCommandForTest(engine, strGrantUserCmd), "r07f-grantuser-1");
    check(jsUserFail.value("code", std::string()) == "not_found" &&
              adminOpForTest(engine, "op-r07f-grantuser-1").has_value(),
          "失败首结果：目标用户不存在同样是留下首结果的确定性失败");
    (void)applyCommandForTest(engine, cmd::encodeCreateWebUser(
        strLateUser, "r07f-late", "r07f-late", "unused-hash", "Late", kNow,
        /*bAdmin=*/false));
    const sp::Json jsUserReplay =
        sp::parseJsonStrict(applyCommandForTest(engine, strGrantUserCmd), "r07f-grantuser-replay");
    check(jsUserReplay.value("code", std::string()) == "not_found" &&
              !pMeta->getGeneric(MetaState::cfMeta(),
                                 keyUserProject(strLateUser, strProj)).has_value(),
          "失败首结果：用户后来创建也不改写首失败，且不写授权键");
    const sp::Json jsUserOk = sp::parseJsonStrict(
        applyCommandForTest(engine, fnCmd("admin_set_web_user_project", "op-r07f-grantuser-2",
                                          sp::Json{{"user_id", strLateUser},
                                                   {"project_id", strProj},
                                                   {"can_write", true}})),
        "r07f-grantuser-2");
    check(jsUserOk.value("ok", false) &&
              pMeta->getGeneric(MetaState::cfMeta(),
                                keyUserProject(strLateUser, strProj)).has_value(),
          "失败首结果：换新键后用户授权成功");

    // ---- ⑥ 最后管理员保护：cannot_disable_last_admin 也必须留下首结果 ----
    const std::string strLastAdminCmd = fnCmd("set_web_user_disabled", "op-r07f-lastadmin",
                                              sp::Json{{"user_id", strAdmin},
                                                       {"disabled", true}});
    const sp::Json jsLastAdmin =
        sp::parseJsonStrict(applyCommandForTest(engine, strLastAdminCmd), "r07f-lastadmin");
    check(jsLastAdmin.value("code", std::string()) == "cannot_disable_last_admin" &&
              adminOpForTest(engine, "op-r07f-lastadmin").has_value(),
          "失败首结果：最后管理员保护留下首结果缓存");
    const auto optAdminUser = pMeta->getGeneric(MetaState::cfMeta(), keyUser(strAdmin));
    check(optAdminUser.has_value() && decodeWebUser(*optAdminUser).has_value() &&
              !decodeWebUser(*optAdminUser)->m_bDisabled,
          "失败首结果：被拒的禁用不改写用户记录");
    const sp::Json jsLastAdminReplay =
        sp::parseJsonStrict(applyCommandForTest(engine, strLastAdminCmd), "r07f-lastadmin-replay");
    check(jsLastAdminReplay.value("code", std::string()) == "cannot_disable_last_admin",
          "失败首结果：同键重放仍返回首个 last-admin 拒绝");
    const auto optLastAudit =
        pMeta->getGeneric(MetaState::cfMeta(), keyAdminAudit("op-r07f-lastadmin"));
    check(optLastAudit.has_value() &&
              sp::parseJsonStrict(*optLastAudit, "r07f last audit").value("result_code", std::string()) ==
                  "cannot_disable_last_admin",
          "失败首结果：last-admin 拒绝的审计记录结果码");

    // ---- ⑦ 无效状态（用户记录不可解析）：invalid_state 同样留首结果 ----
    const sp::Json jsInvalid = sp::parseJsonStrict(
        applyCommandForTest(engine, fnCmd("set_web_user_disabled", "op-r07f-invalid",
                                          sp::Json{{"user_id", strCorruptUser},
                                                   {"disabled", true}})),
        "r07f-invalid");
    check(jsInvalid.value("code", std::string()) == "invalid_state" &&
              adminOpForTest(engine, "op-r07f-invalid").has_value(),
          "失败首结果：无效状态（记录不可解析）留下首结果缓存");
    const auto optInvalidAudit =
        pMeta->getGeneric(MetaState::cfMeta(), keyAdminAudit("op-r07f-invalid"));
    check(optInvalidAudit.has_value() &&
              sp::parseJsonStrict(*optInvalidAudit, "r07f invalid audit")
                      .value("result_code", std::string()) == "invalid_state",
          "失败首结果：无效状态的审计记录结果码与拒绝一致");
    check(!jsInvalid.value("ok", true), "失败首结果：无效状态不是成功");
    engine.stop();
}

// §9 第 5/6 条：当前操作者鉴权必须先于缓存读取；入口解析错误与认证失败保持边界。
// 判别性：把去重读取挪到 verifyAdminOperator 之前 → ④ 的"撤销会话后重放被拒"失败（会返回
// 旧的成功缓存）；把入口解析错误的早退改成落盘 → ⑤ 的"不写管理记录"断言失败。
void testAdminOperatorAuthPrecedesResultCache(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "admin-result-auth");
    sp::Config config = makeEngineConfig(pathRoot / "admin-result-auth");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "鉴权先于缓存：引擎启动");
    waitEngineLeader(engine, "鉴权先于缓存");
    MetaState *pMeta = metaStateForTest(engine);

    constexpr int64_t kNow = 7300000;
    auto [strAdmin, strSession] =
        seedAdminAndSession(engine, "admin-r07a", "admin-r07a", kNow, kNow + 3600000);
    check(seedAdminResultBoundaryForTest(engine, kNow), "鉴权先于缓存：置位边界");

    auto fnCmd = [&](const std::string &strOp, const std::string &strOpId, sp::Json jsBody) {
        jsBody["op"] = strOp;
        jsBody["admin_op_id"] = strOpId;
        jsBody["operator_user_id"] = strAdmin;
        jsBody["session_digest"] = strSession;
        jsBody["source"] = "online";
        jsBody["now_ms"] = kNow;
        return sp::dumpJson(jsBody);
    };

    // 首次成功 → 首结果缓存已写入（后面用它证明"缓存不是通行证"）。
    const std::string strProjCmd = fnCmd("create_project", "op-r07a-cache",
                                         sp::Json{{"project_id", "proj-r07a"},
                                                  {"project_name", "r07a"}});
    const std::string strFirstRes = applyCommandForTest(engine, strProjCmd);
    check(sp::parseJsonStrict(strFirstRes, "r07a-first").value("ok", false),
          "鉴权先于缓存：首次执行成功");
    const auto optCached = adminOpForTest(engine, "op-r07a-cache");
    check(optCached.has_value(), "鉴权先于缓存：成功首结果缓存已落盘");

    // ---- ⑤ 参数校验失败也是确定性业务判断：同样经统一出口写首结果与审计 ----
    //（复制边界之前仍保持历史行为；本处边界已在前面置位）
    const int64_t nAuditBefore = adminAuditCountForTest(engine);
    const std::string strMalformedCmd = fnCmd("create_project", "op-r07a-malformed",
                                              sp::Json{{"project_id", ""},
                                                       {"project_name", "x"}});
    const sp::Json jsMalformed =
        sp::parseJsonStrict(applyCommandForTest(engine, strMalformedCmd), "r07a-malformed");
    check(jsMalformed.value("code", std::string()) == "invalid_request",
          "参数校验失败：缺必填业务字段仍是 invalid_request");
    const auto optMalformedOp = adminOpForTest(engine, "op-r07a-malformed");
    check(optMalformedOp.has_value() &&
              pMeta->getGeneric(MetaState::cfMeta(), keyAdminAudit("op-r07a-malformed"))
                  .has_value(),
          "参数校验失败：也写 adminop/ 首结果与 admin_audit/ 审计（入口早退不得绕过出口）");
    check(adminAuditCountForTest(engine) == nAuditBefore + 1,
          "参数校验失败：一条首结果只产生一条审计");
    bool bMalformedCachedFailure = false;
    try {
        const sp::Json jsCachedOp = sp::parseJsonStrict(*optMalformedOp, "adminop");
        const sp::Json jsCachedResult = jsCachedOp.value("result", sp::Json::object());
        bMalformedCachedFailure = !jsCachedResult.value("ok", true) &&
                                  jsCachedResult.value("code", std::string()) == "invalid_request";
    } catch (const std::exception &) {
        bMalformedCachedFailure = false;
    }
    check(bMalformedCachedFailure, "参数校验失败：首结果缓存里是本次失败（不是成功）");
    const sp::Json jsMalformedReplay =
        sp::parseJsonStrict(applyCommandForTest(engine, strMalformedCmd), "r07a-malformed-2");
    check(jsMalformedReplay.value("code", std::string()) == "invalid_request" &&
              adminAuditCountForTest(engine) == nAuditBefore + 1,
          "参数校验失败：同键重放返回首失败且不新增审计");

    // ---- ⑤ 认证失败保持边界：无效会话 → unauthorized，且不写业务操作缓存 ----
    const int64_t nAuditBeforeUnauth = adminAuditCountForTest(engine);
    const std::string strUnauth = sp::dumpJson(
        {{"op", "create_project"},
         {"project_id", "proj-r07a-unauth"},
         {"project_name", "x"},
         {"admin_op_id", "op-r07a-unauth"},
         {"operator_user_id", strAdmin},
         {"session_digest", sp::sha256Hex("r07a-no-such-session")},
         {"source", "online"},
         {"now_ms", kNow}});
    const sp::Json jsUnauth =
        sp::parseJsonStrict(applyCommandForTest(engine, strUnauth), "r07a-unauth");
    check(jsUnauth.value("code", std::string()) == "unauthorized",
          "鉴权先于缓存：无效会话被拒（unauthorized）");
    check(!adminOpForTest(engine, "op-r07a-unauth").has_value() &&
              !pMeta->getGeneric(MetaState::cfMeta(), keyAdminAudit("op-r07a-unauth")).has_value() &&
              !pMeta->getProjectRecord("proj-r07a-unauth").has_value(),
          "鉴权先于缓存：认证失败不写 adminop/、审计与业务写入");
    check(adminAuditCountForTest(engine) == nAuditBeforeUnauth,
          "鉴权先于缓存：认证失败没有新增审计");

    // ---- ④ 缓存成功后撤销操作者会话：同键重放必须被拒（不得凭旧缓存获授权） ----
    (void)applyCommandForTest(engine, cmd::encodeRevokeWebSession(strSession));
    const std::string strAfterRevoke = applyCommandForTest(engine, strProjCmd);
    const sp::Json jsRevoked = sp::parseJsonStrict(strAfterRevoke, "r07a-revoked");
    check(jsRevoked.value("code", std::string()) == "unauthorized" &&
              !jsRevoked.value("ok", true),
          "鉴权先于缓存：会话被撤销后同键重放被拒（不返回旧的成功缓存）");
    check(optCached.has_value() &&
              adminOpForTest(engine, "op-r07a-cache").value_or(std::string()) == *optCached,
          "鉴权先于缓存：拒绝路径不改写既有首结果缓存");

    // ---- ④ 操作者被禁用（另一管理员经离线来源执行）：同样被拒，不返回旧缓存 ----
    {
        cmd::AdminEnvelope envOffline;
        envOffline.m_strAdminOpId = "op-r07a-disable";
        envOffline.m_strOperatorUserId = "offline-queue";
        envOffline.m_strSource = cmd::kAdminSourceOfflineQueue;
        envOffline.m_i64NowMs = kNow;
        (void)applyCommandForTest(engine,
                                  cmd::encodeSetWebUserDisabled(strAdmin, true, envOffline));
    }
    const sp::Json jsDisabledReplay =
        sp::parseJsonStrict(applyCommandForTest(engine, strProjCmd), "r07a-disabled");
    check(jsDisabledReplay.value("code", std::string()) == "forbidden" &&
              !jsDisabledReplay.value("ok", true),
          "鉴权先于缓存：操作者被禁用后同键重放被拒（forbidden，不返回旧缓存）");
    engine.stop();
}

// §9 第 7 条（故障注入）：整批落盘失败 ⇒ 业务写入、首结果缓存、审计三者都不落；结果必须带
// storage_failure（applyCommand 据此拒绝推进 lastApplied），绝不能冒充"可缓存的业务失败"。
// 判别性：把落盘失败当成业务结果写进缓存 → 重试后首结果里出现 database_unavailable（断言
// 失败）；只写审计不写业务（或反之）→ "三者都不落"断言失败。
void testAdminResultBatchAtomicity(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "admin-result-atomic");
    sp::Config config = makeEngineConfig(pathRoot / "admin-result-atomic");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "原子性：引擎启动");
    waitEngineLeader(engine, "原子性");
    MetaState *pMeta = metaStateForTest(engine);

    constexpr int64_t kNow = 7400000;
    auto [strAdmin, strSession] =
        seedAdminAndSession(engine, "admin-r07x", "admin-r07x", kNow, kNow + 3600000);
    check(seedAdminResultBoundaryForTest(engine, kNow), "原子性：置位边界");
    auto fnCmd = [&](const std::string &strOp, const std::string &strOpId, sp::Json jsBody) {
        jsBody["op"] = strOp;
        jsBody["admin_op_id"] = strOpId;
        jsBody["operator_user_id"] = strAdmin;
        jsBody["session_digest"] = strSession;
        jsBody["source"] = "online";
        jsBody["now_ms"] = kNow;
        return sp::dumpJson(jsBody);
    };

    // ---- 成功路径的整批拒绝：业务、缓存、审计三者都不落 ----
    const std::string strOkCmd = fnCmd("create_project", "op-r07x-ok",
                                       sp::Json{{"project_id", "proj-r07x"},
                                                {"project_name", "r07x"}});
    pMeta->failNextBatchForTest();
    const sp::Json jsBatchFail =
        sp::parseJsonStrict(applyCommandForTest(engine, strOkCmd), "r07x-batch");
    check(jsBatchFail.value("storage_failure", false) &&
              jsBatchFail.value("code", std::string()) == "database_unavailable",
          "原子性：整批落盘失败返回 storage_failure（不冒充业务失败）");
    check(!pMeta->getProjectRecord("proj-r07x").has_value(),
          "原子性：整批失败时业务写入未落盘");
    check(!adminOpForTest(engine, "op-r07x-ok").has_value(),
          "原子性：整批失败时首结果缓存未落盘");
    check(!pMeta->getGeneric(MetaState::cfMeta(), keyAdminAudit("op-r07x-ok")).has_value(),
          "原子性：整批失败时审计未落盘（不写一半审计）");
    // 同一条命令重试（未被半状态污染）：三者同批落盘，缓存里是正常成功结果。
    check(sp::parseJsonStrict(applyCommandForTest(engine, strOkCmd), "r07x-retry")
                  .value("ok", false) &&
              pMeta->getProjectRecord("proj-r07x").has_value(),
          "原子性：重试成功（上一次整批失败没有留下半状态）");
    const auto optOkCached = adminOpForTest(engine, "op-r07x-ok");
    check(optOkCached.has_value() &&
              pMeta->getGeneric(MetaState::cfMeta(), keyAdminAudit("op-r07x-ok")).has_value(),
          "原子性：重试后业务、首结果与审计同批落盘");
    check(optOkCached.has_value() &&
              optOkCached->find("database_unavailable") == std::string::npos,
          "原子性：被拒的那次落盘失败没有成为首结果");

    // ---- 失败路径的整批拒绝：不写一半审计，也不冒充 not_found ----
    const std::string strFailCmd = fnCmd(
        "admin_set_web_user_project", "op-r07x-fail",
        sp::Json{{"user_id", strAdmin}, {"project_id", "proj-r07x-missing"},
                 {"can_write", true}});
    pMeta->failNextBatchForTest();
    const sp::Json jsFailBatch =
        sp::parseJsonStrict(applyCommandForTest(engine, strFailCmd), "r07x-failbatch");
    check(jsFailBatch.value("storage_failure", false) &&
              jsFailBatch.value("code", std::string()) == "database_unavailable",
          "原子性：失败路径的整批落盘失败也返回 storage_failure（不冒充 not_found）");
    check(!adminOpForTest(engine, "op-r07x-fail").has_value() &&
              !pMeta->getGeneric(MetaState::cfMeta(), keyAdminAudit("op-r07x-fail")).has_value(),
          "原子性：失败路径整批失败时不写一半审计");
    // 前置条件仍缺失时重试：这次把**业务失败**作为首结果落盘（不是上一次的落盘失败）。
    const sp::Json jsFailCached =
        sp::parseJsonStrict(applyCommandForTest(engine, strFailCmd), "r07x-failreplay");
    check(jsFailCached.value("code", std::string()) == "not_found",
          "原子性：重试后首结果是业务失败（not_found）");
    const auto optFailCached = adminOpForTest(engine, "op-r07x-fail");
    check(optFailCached.has_value() && optFailCached->find("not_found") != std::string::npos &&
              optFailCached->find("database_unavailable") == std::string::npos,
          "原子性：缓存里是业务失败码，不是落盘失败码");
    check(!pMeta->getGeneric(MetaState::cfMeta(),
                             keyUserProject(strAdmin, "proj-r07x-missing")).has_value(),
          "原子性：失败路径不施加业务写入");
    engine.stop();
}

// §9 第 8 条：复制功能标记 feature/admin_result_v1 与命令 enable_admin_result_v1。
// 判据：① 登记为**字面** cv=3（绝不引用当前最高版本常量）；② 命令经 applyAdminCommand
// 施加——标记、adminop/ 首结果与 admin_audit/ 审计同批；③ 幂等重放同一结果，重复启用不
// 移动边界时刻；④ 激活时显式记录历史缺口（边界之前的确定性失败与审计无法补造，旧失败键
// 不享有首结果保证）；⑤ 撤销标记被拒（且该确定性失败同样留下首结果）；⑥ 标记随快照往返、
// 键缺失 = 未启用（保守方向：边界之前的日志按历史行为重放）。
// 判别性：把登记表里的该行删掉 → ① 的 cv 断言失败（未登记 → 基线，混跑窗口会被误放行）；
// 摘掉 applyCommandBody 里该 op 的派发 → 落链尾 fail-stop（{"apply_halted":true}），"启用
// 成功/标记已写入"断言失败；让重复启用改写 activated_at_ms → ③ 失败；去掉历史缺口字段 → ④ 失败。
void testAdminResultV1FlagBoundary(const fs::path &pathRoot) {
    using namespace sp::engine;

    // ① 字面 cv=3 登记：与"二进制最高支持版本"常量解耦。
    check(cmd::minimumCommandVersionForOp("enable_admin_result_v1") ==
              cmd::kAdminResultCommandVersion &&
              cmd::kAdminResultCommandVersion == 3ULL,
          "边界：enable_admin_result_v1 按字面常量登记为 cv=3");
    check(cmd::minimumCommandVersionForOp("enable_admin_result_v1") !=
              cmd::kCommandVersionBaseline,
          "边界：命令已登记，不是'未登记→基线'的默认值");
    {
        // 编码器写进命令的 cv 必须与登记值一致：两者漂移会让提交侧门控按错版本裁决。
        const cmd::AdminEnvelope env =
            onlineEnv("op-r07b-encoded", "admin-r07b", "session-r07b", 7200000);
        const sp::Json jsEncoded =
            sp::parseJsonStrict(cmd::encodeEnableAdminResultV1(env), "r07b encoded");
        check(jsEncoded.value("op", std::string()) == "enable_admin_result_v1" &&
                  jsEncoded.value("cv", uint64_t{0}) == 3ULL &&
                  jsEncoded.value("cv", uint64_t{0}) == cmd::kAdminResultCommandVersion &&
                  jsEncoded.value("enabled", false) && jsEncoded.contains("admin_op_id") &&
                  jsEncoded.contains("fingerprint") && jsEncoded.contains("session_digest"),
              "边界：编码器写 cv=3（与登记一致）并携带管理信封与指纹");
    }

    fs::remove_all(pathRoot / "admin-result-flag");
    sp::Config config = makeEngineConfig(pathRoot / "admin-result-flag");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "边界：引擎启动");
    waitEngineLeader(engine, "边界");
    MetaState *pMeta = metaStateForTest(engine);

    constexpr int64_t kNow = 7200000;
    auto [strAdmin, strSession] =
        seedAdminAndSession(engine, "admin-r07b", "admin-r07b", kNow, kNow + 3600000);

    // ⑥ 键缺失 = 未启用（保守方向）。
    check(!pMeta->adminResultEnabled(), "边界：初始未启用（键缺失 = 未启用）");

    // ② 经管理命令启用：标记 + adminop/ + admin_audit/ 同一批次。
    const std::string strEnable =
        cmd::encodeEnableAdminResultV1(onlineEnv("op-r07b-enable", strAdmin, strSession, kNow));
    const std::string strEnableRes = applyCommandForTest(engine, strEnable);
    const sp::Json jsEnable = sp::parseJsonStrict(strEnableRes, "r07b enable");
    check(jsEnable.value("ok", false), "边界：管理命令层启用成功");
    check(pMeta->adminResultEnabled(), "边界：feature/admin_result_v1 标记已写入 meta CF");
    const MetaState::AdminResultFlag flagFirst = pMeta->adminResultFlag();
    check(flagFirst.m_bEnabled && flagFirst.m_i64ActivatedAtMs == kNow,
          "边界：边界时刻 = 命令携带的 now_ms（apply 不读本机时钟）");
    check(adminOpForTest(engine, "op-r07b-enable").has_value(),
          "边界：adminop/ 首结果与标记同批落盘");
    const auto optAudit = pMeta->getGeneric(MetaState::cfMeta(), keyAdminAudit("op-r07b-enable"));
    check(optAudit.has_value(), "边界：admin_audit/ 与标记同批落盘");
    if (optAudit.has_value()) {
        check(optAudit->find(strSession) == std::string::npos &&
                  optAudit->find("session_digest") == std::string::npos,
              "边界：审计不含会话摘要等凭据");
    }
    // ④ 激活时记录历史缺口：不能声称边界之前的失败键已享有首结果保证。
    const sp::Json jsEnableResp = jsEnable.value("response", sp::Json::object());
    check(jsEnableResp.value("flag", std::string()) == "admin_result_v1" &&
              jsEnableResp.value("enabled", false) &&
              jsEnableResp.value("already_enabled", true) == false &&
              jsEnableResp.value("prior_failures_recorded", true) == false &&
              jsEnableResp.value("history_gap", std::string()) == "prior_failures_unrecorded",
          "边界：激活响应记录历史缺口（边界前的失败与审计无法补造）");
    // ③ 幂等重放：同键同载荷 → 同一缓存结果。
    check(applyCommandForTest(engine, strEnable) == strEnableRes,
          "边界：同键同载荷重放返回同一缓存结果");
    // 重复启用（新键、更晚的 now_ms）：幂等，且**不移动**边界时刻（不假装旧失败键也被覆盖）。
    const sp::Json jsAgain = sp::parseJsonStrict(
        applyCommandForTest(
            engine,
            cmd::encodeEnableAdminResultV1(
                onlineEnv("op-r07b-enable-2", strAdmin, strSession, kNow + 60000))),
        "r07b enable-2");
    check(jsAgain.value("ok", false) &&
              jsAgain.value("response", sp::Json::object()).value("already_enabled", false),
          "边界：重复启用幂等（already_enabled=true）");
    check(pMeta->adminResultFlag().m_i64ActivatedAtMs == kNow,
          "边界：重复启用不移动边界时刻");
    // ⑤ 只允许启用：撤销标记属回滚流程，被拒为 invalid_state；该确定性失败同样留下首结果。
    const sp::Json jsDisable = sp::parseJsonStrict(
        applyCommandForTest(engine, sp::dumpJson({{"op", "enable_admin_result_v1"},
                                                  {"enabled", false},
                                                  {"admin_op_id", "op-r07b-disable"},
                                                  {"operator_user_id", strAdmin},
                                                  {"session_digest", strSession},
                                                  {"source", "online"},
                                                  {"now_ms", kNow}})),
        "r07b disable");
    check(jsDisable.value("code", std::string()) == "invalid_state" && pMeta->adminResultEnabled(),
          "边界：撤销标记被拒（invalid_state），标记保持启用");
    check(adminOpForTest(engine, "op-r07b-disable").has_value(),
          "边界：边界之后的确定性失败同样留下首结果缓存");
    // ⑥ 随快照往返；新库缺键 = 未启用。
    const std::string strSnapshot = pMeta->snapshotJson();
    engine.stop();
    fs::remove_all(pathRoot / "admin-result-flag-restore");
    MetaState metaRestore(makeEngineConfig(pathRoot / "admin-result-flag-restore"), "node-2");
    metaRestore.open();
    check(metaRestore.restoreSnapshotJson(strSnapshot), "边界：恢复快照成功");
    check(metaRestore.adminResultEnabled() &&
              metaRestore.adminResultFlag().m_i64ActivatedAtMs == kNow,
          "边界：标记与边界时刻随快照往返");
    metaRestore.close();
    // 提交侧 cv 门控：与其它复制边界命令同一条路径（凑不齐支持 cv=3 的多数派 → 拒绝）。
    sp::Config configGate = makeEngineConfig(pathRoot / "admin-result-flag-gate");
    configGate.m_strNodeId = "node-1";
    configGate.m_vClusterNodes = {"node-1", "node-2", "node-3"};
    DistributedEngine gateEngine(configGate, manualMetricsComponentsForTest());
    setPeerCommandVersionForTest(gateEngine, "node-2", 2);
    const auto optRejected = commitForTest(gateEngine, strEnable);
    check(optRejected.has_value() &&
              sp::parseJsonStrict(*optRejected, "r07b gate").value("code", std::string()) ==
                  "cluster_version_too_old",
          "边界：凑不齐支持 cv=3 的多数派时启用命令被提交门控拒绝");
    setPeerCommandVersionForTest(gateEngine, "node-2", cmd::kCurrentCommandVersion);
    const auto optPassed = commitForTest(gateEngine, strEnable);
    check(!optPassed.has_value() ||
              sp::parseJsonStrict(*optPassed, "r07b gate2").value("code", std::string()) !=
                  "cluster_version_too_old",
          "边界：多数派支持 cv=3 时通过提交门控");
}

void testAdminResumableUploadAssemblyFlag(const fs::path &pathRoot) {
    using namespace sp::engine;

    // ① 字面 cv 登记与编码器一致（两者漂移会让提交侧门控按错版本裁决）。
    check(cmd::minimumCommandVersionForOp("admin_enable_resumable_upload_assembly") ==
              cmd::kUploadAssemblyCommandVersion &&
              cmd::kUploadAssemblyCommandVersion == 3ULL,
          "§6.3 装配边界启用：管理 op 按字面常量登记为 cv=3");
    {
        cmd::AdminEnvelope env;
        env.m_strAdminOpId = "op-cv-asm";
        env.m_strOperatorUserId = "probe-operator";
        env.m_strSource = cmd::kAdminSourceOnline;
        env.m_i64NowMs = 1;
        const sp::Json jsEncoded = sp::parseJsonStrict(
            cmd::encodeAdminEnableResumableUploadAssembly(env), "asm cv probe");
        check(jsEncoded.value("op", std::string()) == "admin_enable_resumable_upload_assembly" &&
                  jsEncoded.value("cv", 0ULL) ==
                      cmd::minimumCommandVersionForOp("admin_enable_resumable_upload_assembly"),
              "§6.3 装配边界启用：编码器写入的 cv 与登记值一致");
    }

    fs::remove_all(pathRoot / "admin-asm-flag");
    sp::Config config = makeEngineConfig(pathRoot / "admin-asm-flag");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "§6.3 装配边界启用：引擎启动");
    waitEngineLeader(engine, "§6.3 装配边界启用");

    // 在线管理入口由引擎自己填 now_ms（真实时钟），因此这里的管理员会话必须用**真实
    // 时刻**创建——用固定历史时刻会先被会话过期判据拒掉，测不到目标分支。
    const int64_t i64Now =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count();
    auto [strAdmin, strSession] =
        seedAdminAndSession(engine, "admin-asm", "admin-asm", i64Now, i64Now + 3600000);
    check(!engine.resumableUploadAssemblyEnabled(),
          "§6.3 装配边界启用：初始未启用（键缺失 = 未启用）");

    // ② 在线管理入口：非管理员会话被拒（apply 内复核，网关初判不能代替）。
    const EngineResult resPlain =
        engine.adminEnableResumableUploadAssembly("user-plain", sp::sha256Hex("ws-plain"), "op-plain");
    check(resPlain.m_nStatus != 200, "§6.3 装配边界启用：非管理员会话不能启用");

    // ③ 管理员启用成功：标记与 adminop/、admin_audit/ 同批落盘。
    const EngineResult resEnable =
        engine.adminEnableResumableUploadAssembly(strAdmin, strSession, "op-asm-1");
    check(resEnable.m_nStatus == 200, "§6.3 装配边界启用：在线管理入口启用成功");
    check(resEnable.m_jsBody.value("resumable_upload_assembly", sp::Json::object())
                  .value("enabled", false),
          "§6.3 装配边界启用：响应汇报标记已启用");
    check(engine.resumableUploadAssemblyEnabled(), "§6.3 装配边界启用：标记已写入 meta CF");
    check(adminOpForTest(engine, "op-asm-1").has_value(),
          "§6.3 装配边界启用：adminop/ 去重记录与标记同批落盘");
    {
        const auto optRaw = metaStateForTest(engine)->getGeneric(
            MetaState::cfMeta(), keyResumableUploadAssemblyFeature());
        check(optRaw.has_value(), "§6.3 装配边界启用：标记键存在");
        if (optRaw.has_value()) {
            const sp::Json jsFlag = sp::parseJsonStrict(*optRaw, "asm flag");
            check(jsFlag.value("enabled", false) && jsFlag.size() == 1,
                  "§6.3 装配边界启用：标记值只有 enabled（纯边界命令，不改会话/对象）");
        }
    }
    // ④ 幂等：同 admin_op_id 重放返回成功（不产生第二份写入）。
    const EngineResult resAgain =
        engine.adminEnableResumableUploadAssembly(strAdmin, strSession, "op-asm-1");
    check(resAgain.m_nStatus == 200, "§6.3 装配边界启用：同 admin_op_id 重放幂等");
    // ⑤ 在线查询暴露新标记（与 CLI 的 bootstrap-feature-status 同名，便于对账）。
    const EngineResult resFlags = engine.adminFeatureFlags();
    check(resFlags.m_nStatus == 200 &&
              resFlags.m_jsBody.value("resumable_upload_assembly", sp::Json::object())
                  .value("enabled", false),
          "§6.3 装配边界启用：GET /v1/admin/features 汇报 resumable_upload_assembly");
    engine.stop();
}

// 项目质量配置与激活（cv=10，§4.1）：经 workflowRequest 覆盖读写接口形状与 HTTP 状态映射。
//
// - 写操作走真实 commit → apply：命令版本 10、幂等记录与配置记录同批落盘。
// - 读操作返回单对象或 {items,next_cursor}；未知配置 404，CAS 冲突 409，校验失败 422。
void testQualityProjectConfigEndToEnd(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "quality-project-api");
    sp::Config config = makeEngineConfig(pathRoot / "quality-project-api");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "项目配置接口：引擎启动");
    waitEngineLeader(engine, "项目配置接口");
    // workflowRequest 用真实时钟判定会话有效期，必须用真实毫秒时间戳。
    const int64_t i64Now = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
    auto [strAdmin, strSession] =
        seedAdminAndSession(engine, "admin-qc-cfg", "admin-qc-cfg", i64Now, i64Now + 3600000);
    const std::string strProject = "proj-qc-cfg";
    check(engine.adminCreateProject(strAdmin, strSession, "op-qc-project", "质检项目", strProject)
                  .m_nStatus == 201,
          "项目配置接口：创建项目");

    const sp::Json jsConfig = {
        {"mode", "annotated_multimodal_v1"},
        {"rules_version", "rules_v1"},
        {"extractor_version", "extractor_v1"},
        {"report_schema_version", "2"},
        {"mapping_version", "mapping_v1"},
        {"labels", sp::Json::array({{{"label_id", "pick"}, {"name", "抓取"}}})},
        {"layout", {{"cameras", sp::Json::array({{{"role", "top"}, {"file", "observation.images.top"}}})}}},
        {"robot", {{"version", "robot02_v3"}}},
        {"time", {{"clock_source", "host"}}},
        {"thresholds", {{"candidate", 0.5}}},
        {"training", {{"camera_usage", "all"}}},
        {"evidence", {{"chunk_bytes", 1048576}}}};
    auto fnRequest = [&](const std::string &strOperation, const sp::Json &jsInput,
                         const std::string &strKey) {
        return engine.workflowRequest(strProject, strAdmin, strSession, strOperation, jsInput,
                                      strKey);
    };

    // 创建：响应带服务端分配的 config_id / config_digest，记录可读回。
    const EngineResult resCreate =
        fnRequest("project-config-create", {{"config", jsConfig}}, "cfg-create-1");
    check(resCreate.m_nStatus == 200, "项目配置接口：创建配置 200（got " +
                                          std::to_string(resCreate.m_nStatus) + "）");
    const std::string strConfigId = resCreate.m_jsBody.value("config_id", "");
    const std::string strDigest = resCreate.m_jsBody.value("config_digest", "");
    check(strConfigId.size() == 32 &&
              strConfigId == sp::sha256Hex(sp::canonicalJson(jsConfig)).substr(0, 32),
          "项目配置接口：config_id 为规范化摘要前 32 位");
    check(strDigest == sp::sha256Hex(sp::canonicalJson(jsConfig)),
          "项目配置接口：config_digest 为完整规范化摘要");
    // 同内容不同幂等编号：返回同一记录（不可变配置的幂等创建）。
    const EngineResult resCreateReplay =
        fnRequest("project-config-create", {{"config", jsConfig}}, "cfg-create-2");
    check(resCreateReplay.m_nStatus == 200 && resCreateReplay.m_jsBody == resCreate.m_jsBody,
          "项目配置接口：同内容重复创建返回同一记录");

    // 单对象读取与 404。
    const EngineResult resGet =
        fnRequest("project-config-get", {{"config_id", strConfigId}}, "");
    check(resGet.m_nStatus == 200 && resGet.m_jsBody == resCreate.m_jsBody,
          "项目配置接口：GET 指定配置返回同一对象");
    const EngineResult resGetMissing =
        fnRequest("project-config-get", {{"config_id", std::string(32, 'f')}}, "");
    check(resGetMissing.m_nStatus == 404 &&
              resGetMissing.m_jsBody["error"].value("code", "") == "not_found",
          "项目配置接口：未知配置返回 404 not_found");

    // 列表：{items,next_cursor}，按 config_id 升序分页。
    sp::Json jsConfig2 = jsConfig;
    jsConfig2["rules_version"] = "rules_v2";
    const EngineResult resCreate2 =
        fnRequest("project-config-create", {{"config", jsConfig2}}, "cfg-create-3");
    check(resCreate2.m_nStatus == 200, "项目配置接口：第二份配置创建成功");
    const std::string strConfigId2 = resCreate2.m_jsBody.value("config_id", "");
    const EngineResult resListAll =
        fnRequest("project-config-list", {{"limit", 50}}, "");
    check(resListAll.m_nStatus == 200 && resListAll.m_jsBody.value("items", sp::Json::array()).size() == 2,
          "项目配置接口：列表返回全部配置");
    check(resListAll.m_jsBody.contains("next_cursor") && resListAll.m_jsBody["next_cursor"].is_null(),
          "项目配置接口：末页 next_cursor 为 null");
    const std::string strFirst = std::min(strConfigId, strConfigId2);
    const std::string strSecond = std::max(strConfigId, strConfigId2);
    check(resListAll.m_jsBody["items"][0].value("config_id", "") == strFirst &&
              resListAll.m_jsBody["items"][1].value("config_id", "") == strSecond,
          "项目配置接口：列表按 config_id 升序");
    const EngineResult resPage =
        fnRequest("project-config-list", {{"limit", 1}}, "");
    check(resPage.m_nStatus == 200 &&
              resPage.m_jsBody.value("items", sp::Json::array()).size() == 1 &&
              resPage.m_jsBody["next_cursor"] == strFirst,
          "项目配置接口：首页返回 1 条并给出 next_cursor");
    const EngineResult resPage2 = fnRequest(
        "project-config-list", {{"limit", 1}, {"cursor", resPage.m_jsBody["next_cursor"]}}, "");
    check(resPage2.m_nStatus == 200 &&
              resPage2.m_jsBody.value("items", sp::Json::array()).size() == 1 &&
              resPage2.m_jsBody["next_cursor"].is_null(),
          "项目配置接口：续页按游标返回剩余条目");

    // 激活：未激活时 revision=0 且 enabled=false 的稳定形状。
    const EngineResult resActivationInit = fnRequest("activation-get", sp::Json::object(), "");
    check(resActivationInit.m_nStatus == 200 &&
              resActivationInit.m_jsBody.value("revision", 0) == 0 &&
              !resActivationInit.m_jsBody.value("enabled", true) &&
              resActivationInit.m_jsBody.value("config_id", "x").empty(),
          "项目激活接口：未激活时返回 enabled=false、revision=0");

    // 启用：revision 0 → 1，记录带配置引用。
    const EngineResult resEnable = fnRequest(
        "activation-set",
        {{"expected_revision", 0}, {"enabled", true}, {"config_id", strConfigId},
         {"config_digest", strDigest}},
        "act-set-1");
    check(resEnable.m_nStatus == 200 && resEnable.m_jsBody.value("enabled", false) &&
              resEnable.m_jsBody.value("revision", 0) == 1 &&
              resEnable.m_jsBody.value("config_id", "") == strConfigId,
          "项目激活接口：启用成功并返回新修订号");
    const EngineResult resActivationAfter = fnRequest("activation-get", sp::Json::object(), "");
    check(resActivationAfter.m_nStatus == 200 && resActivationAfter.m_jsBody == resEnable.m_jsBody,
          "项目激活接口：GET 激活记录与写入响应一致");

    // CAS 冲突 409；启用不存在配置 404；摘要不符 422。
    const EngineResult resStale = fnRequest(
        "activation-set",
        {{"expected_revision", 0}, {"enabled", false}}, "act-set-2");
    check(resStale.m_nStatus == 409 &&
              resStale.m_jsBody["error"].value("code", "") == "workflow_conflict",
          "项目激活接口：修订号不匹配返回 409 workflow_conflict");
    const EngineResult resUnknownConfig = fnRequest(
        "activation-set",
        {{"expected_revision", 1}, {"enabled", true}, {"config_id", std::string(32, 'a')},
         {"config_digest", strDigest}},
        "act-set-3");
    check(resUnknownConfig.m_nStatus == 404 &&
              resUnknownConfig.m_jsBody["error"].value("code", "") == "not_found",
          "项目激活接口：启用不存在的配置返回 404 not_found");
    const EngineResult resBadDigest = fnRequest(
        "activation-set",
        {{"expected_revision", 1}, {"enabled", true}, {"config_id", strConfigId},
         {"config_digest", std::string(64, 'b')}},
        "act-set-4");
    check(resBadDigest.m_nStatus == 422 &&
              resBadDigest.m_jsBody["error"].value("code", "") == "invalid_request",
          "项目激活接口：配置摘要不符返回 422 invalid_request");

    // 暂停：只翻转 enabled，保留配置引用，修订号递增。
    const EngineResult resPause = fnRequest(
        "activation-set", {{"expected_revision", 1}, {"enabled", false}}, "act-set-5");
    check(resPause.m_nStatus == 200 && !resPause.m_jsBody.value("enabled", true) &&
              resPause.m_jsBody.value("revision", 0) == 2 &&
              resPause.m_jsBody.value("config_id", "") == strConfigId,
          "项目激活接口：暂停保留配置引用并递增修订号");

    // 缺字段与非法配置：请求侧预检返回 422，不落日志。
    const EngineResult resNoRevision =
        fnRequest("activation-set", {{"enabled", false}}, "act-set-6");
    check(resNoRevision.m_nStatus == 422 &&
              resNoRevision.m_jsBody["error"].value("code", "") == "invalid_request",
          "项目激活接口：缺少 expected_revision 返回 422");
    sp::Json jsBadConfig = jsConfig;
    jsBadConfig.erase("evidence");
    const EngineResult resBadConfig =
        fnRequest("project-config-create", {{"config", jsBadConfig}}, "cfg-create-bad");
    check(resBadConfig.m_nStatus == 422 &&
              resBadConfig.m_jsBody["error"].value("code", "") == "invalid_request",
          "项目配置接口：缺必需字段返回 422");
    engine.stop();
}

// §3.4/§8：浏览器会话服务端 TTL、存量 absolute=0 在 HTTP 边界补界、迟到的 touch
// 不复活过期会话、apply 复核保持历史语义（不读本机配置）与 GC 回收。
// 判别性：把 webSession/gc 的租约判定各自去掉 → 对应的过期/回收断言失败；
// 把 touch 改成写 apply 时刻或把闲置判定塞进 verifyAdminOperator → 一致性断言失败。
void testWebSessionTtlAndProjectSelection(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "session-ttl");
    sp::Config config = makeEngineConfig(pathRoot / "session-ttl");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    // 短租约只在本用例的引擎里生效，便于在真实时钟下观察过期；不修改部署默认值。
    // idle > 60s 才允许 touch 的写放大阈值生效（生产默认也是 300s 以上）。
    config.m_nWebSessionIdleSeconds = 120;
    config.m_nWebSessionAbsoluteSeconds = 300;
    config.m_nWebSessionGcGraceSeconds = 0;
    config.m_nWebProgramSessionSeconds = 240;
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "会话TTL：引擎启动");
    waitEngineLeader(engine, "会话TTL");

    const int64_t i64Now = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
    const std::string strProject = "proj-session-ttl";
    check(metaStateForTest(engine)->putProject(
              strProject,
              sp::dumpJson({{"project_id", strProject}, {"project_name", "TTL"}})),
          "会话TTL：预置项目");

    // ① 登录：浏览器写 20s 绝对期限，程序写 15s；不再写 0。
    (void)applyCommandForTest(engine, cmd::encodeCreateWebUser(
        "user-login", "login-user", "login-user", sp::passwordHash("pw-login"),
        "Login User", i64Now));
    const EngineResult resBrowserLogin =
        engine.webLogin("login-user", "pw-login", "browser", "1.2.3.4");
    check(resBrowserLogin.m_nStatus == 200 &&
              resBrowserLogin.m_jsBody.contains("session_token"),
          "会话TTL：浏览器登录成功");
    {
        const std::string strDigest = sp::tokenDigest(
            resBrowserLogin.m_jsBody.value("session_token", std::string()));
        const sp::Json jsRecord = orderSessionForTest(engine, strDigest);
        check(jsRecord.value("absolute_expires_ms", int64_t{0}) -
                      jsRecord.value("created_at_ms", int64_t{0}) ==
                  300000,
              "会话TTL：浏览器会话写入 WEB_SESSION_ABSOLUTE_SECONDS 绝对期限");
    }
    const EngineResult resProgramLogin =
        engine.webLogin("login-user", "pw-login", "program", "1.2.3.4");
    check(resProgramLogin.m_nStatus == 200 &&
              resProgramLogin.m_jsBody.contains("session_token"),
          "会话TTL：程序登录成功");
    {
        const std::string strDigest = sp::tokenDigest(
            resProgramLogin.m_jsBody.value("session_token", std::string()));
        const sp::Json jsRecord = orderSessionForTest(engine, strDigest);
        check(jsRecord.value("absolute_expires_ms", int64_t{0}) -
                      jsRecord.value("created_at_ms", int64_t{0}) ==
                  240000,
              "会话TTL：程序会话仍写 WEB_PROGRAM_SESSION_SECONDS 绝对期限");
    }

    // ② 浏览器会话闲置/绝对过期都在服务端生效；活跃会话仍可用。
    const std::string strLive = sp::sha256Hex("ws-ttl-live");
    (void)applyCommandForTest(engine, cmd::encodeCreateWebSession(
        strLive, "user-login-up", "", "browser", "metadata,transfer",
        i64Now - 1000, i64Now + 100000, sp::sha256Hex("csrf-ttl-live")));
    (void)applyCommandForTest(engine, cmd::encodeCreateWebUser(
        "user-login-up", "login-up", "login-up", "unused-hash", "Login Up", i64Now));
    check(engine.webSession(strLive).m_nStatus == 200,
          "会话TTL：闲置/绝对期限内的浏览器会话可用");

    const std::string strIdle = sp::sha256Hex("ws-ttl-idle");
    (void)applyCommandForTest(engine, cmd::encodeCreateWebSession(
        strIdle, "user-login-up", "", "browser", "metadata,transfer",
        i64Now - 300000, i64Now + 100000, sp::sha256Hex("csrf-ttl-idle")));
    const EngineResult resIdle = engine.webSession(strIdle);
    check(resIdle.m_nStatus == 401 &&
              resIdle.m_jsBody["error"].value("code", "") == "session_expired" &&
              resIdle.m_jsBody["error"].value("audit", sp::Json::object())
                      .value("expiry", "") == "idle",
          "会话TTL：浏览器闲置过期 → 401 session_expired(idle)");

    // ③ 迟到的 touch 不能把已过期会话复活。这里模拟"在有效期内被接受、但晚到 apply"
    //    的 touch：命令时间停在原闲置窗口内（created+119s），apply 后 last_seen 只推进到
    //    该命令时间；随后按真实当前时间读取仍因闲置过期被拒。历史 apply 语义保持不变。
    const sp::Json jsIdleBefore = orderSessionForTest(engine, strIdle);
    const int64_t i64TouchAccepted = i64Now - 181000;
    const sp::Json jsTouch = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeTouchWebSession(strIdle, i64TouchAccepted)),
        "delayed touch");
    check(jsTouch.value("ok", false),
          "会话TTL：有效期内被接受的 touch 仍按历史语义落盘");
    const int64_t i64SeenAfterTouch =
        orderSessionForTest(engine, strIdle).value("last_seen_at_ms", int64_t{0});
    check(i64SeenAfterTouch == i64TouchAccepted &&
              i64SeenAfterTouch != jsIdleBefore.value("last_seen_at_ms", int64_t{0}),
          "会话TTL：touch 只把 last_seen 推进到命令时间（不是 apply 时刻）");
    check(engine.webSession(strIdle).m_nStatus == 401,
          "会话TTL：迟到的 touch 未复活会话（真实当前时间仍判闲置过期）");

    // ③b 竞态/证明：在窗口内被接受、晚到的 touch 只补记该请求时刻（不按 apply 时刻续命）。
    //     - touch 时刻离 now 仍短于闲置窗口 → 请求仍有效；
    //     - touch 时刻已使闲置期限早于 now → 请求 401（HTTP 以当前时间判定）；
    //     - 绝对期限不会被 touch 延长 → 绝对过期后仍 401。
    const std::string strTouchFresh = sp::sha256Hex("ws-ttl-touch-fresh");
    (void)applyCommandForTest(engine, cmd::encodeCreateWebSession(
        strTouchFresh, "user-login-up", "", "browser", "metadata,transfer",
        i64Now - 200000, i64Now + 100000, sp::sha256Hex("csrf-ttl-touch-fresh")));
    (void)applyCommandForTest(engine, cmd::encodeTouchWebSession(strTouchFresh, i64Now - 81000));
    check(engine.webSession(strTouchFresh).m_nStatus == 200,
          "会话TTL：窗口内接受的活动补记后仍在闲置期内（200）");

    const std::string strTouchStale = sp::sha256Hex("ws-ttl-touch-stale");
    (void)applyCommandForTest(engine, cmd::encodeCreateWebSession(
        strTouchStale, "user-login-up", "", "browser", "metadata,transfer",
        i64Now - 200000, i64Now + 100000, sp::sha256Hex("csrf-ttl-touch-stale")));
    (void)applyCommandForTest(engine, cmd::encodeTouchWebSession(strTouchStale, i64Now - 130000));
    const EngineResult resTouchStale = engine.webSession(strTouchStale);
    check(resTouchStale.m_nStatus == 401 &&
              resTouchStale.m_jsBody["error"].value("audit", sp::Json::object())
                      .value("expiry", "") == "idle",
          "会话TTL：HTTP 以当前时间判定，晚到 touch 不能把闲置过期改成有效");

    const std::string strAbsDead = sp::sha256Hex("ws-ttl-abs-dead");
    (void)applyCommandForTest(engine, cmd::encodeCreateWebSession(
        strAbsDead, "user-login-up", "", "browser", "metadata,transfer",
        i64Now - 300000, i64Now - 1000, sp::sha256Hex("csrf-ttl-abs-dead")));
    (void)applyCommandForTest(engine, cmd::encodeTouchWebSession(strAbsDead, i64Now - 240000));
    const EngineResult resAbsDead = engine.webSession(strAbsDead);
    check(resAbsDead.m_nStatus == 401 &&
              resAbsDead.m_jsBody["error"].value("audit", sp::Json::object())
                      .value("expiry", "") == "absolute",
          "会话TTL：touch 不延长绝对期限（绝对过期后仍 401）");

    const std::string strLegacyTouched = sp::sha256Hex("ws-ttl-legacy-touched");
    (void)applyCommandForTest(engine, cmd::encodeCreateWebSession(
        strLegacyTouched, "user-login-up", "", "browser", "metadata,transfer",
        i64Now - 600000, 0, sp::sha256Hex("csrf-ttl-legacy-touched")));
    (void)applyCommandForTest(engine, cmd::encodeTouchWebSession(strLegacyTouched,
                                                                 i64Now - 500000));
    check(engine.webSession(strLegacyTouched).m_nStatus == 401,
          "会话TTL：legacy absolute=0 的补界不被 touch 延长（仍 401）");

    // ④ 存量 absolute=0：按 created_at + 配置租期补界并 fail closed。
    const std::string strLegacyLive = sp::sha256Hex("ws-ttl-legacy-live");
    (void)applyCommandForTest(engine, cmd::encodeCreateWebSession(
        strLegacyLive, "user-login-up", "", "browser", "metadata,transfer",
        i64Now - 1000, 0, sp::sha256Hex("csrf-ttl-legacy-live")));
    const EngineResult resLegacyLive = engine.webSession(strLegacyLive);
    check(resLegacyLive.m_nStatus == 200 &&
              resLegacyLive.m_jsBody.value("expires_at", std::string()).find("1970") ==
                  std::string::npos,
          "会话TTL：存量浏览器会话按 created_at+TTL 补界（expires_at 不为 1970）");

    const std::string strLegacyExpired = sp::sha256Hex("ws-ttl-legacy-expired");
    (void)applyCommandForTest(engine, cmd::encodeCreateWebSession(
        strLegacyExpired, "user-login-up", "", "browser", "metadata,transfer",
        i64Now - 600000, 0, sp::sha256Hex("csrf-ttl-legacy-expired")));
    check(engine.webSession(strLegacyExpired).m_nStatus == 401,
          "会话TTL：存量 absolute=0 且超过配置租期 → 401（fail closed）");

    // ⑤ 管理命令仍由 HTTP 入口做闲置判定；apply 复核保留历史的绝对期限语义，
    //    所以过期会话在 apply 层不会因本机配置不同而产生分歧。
    auto [strAdminIdle, strAdminIdleSession] =
        seedAdminAndSession(engine, "admin-ttl-idle", "admin-ttl-idle",
                            i64Now - 300000, i64Now + 100000);
    const EngineResult resAdminIdle = engine.webSession(strAdminIdleSession);
    check(resAdminIdle.m_nStatus == 401 &&
              resAdminIdle.m_jsBody["error"].value("code", "") == "session_expired" &&
              resAdminIdle.m_jsBody["error"].value("audit", sp::Json::object())
                      .value("expiry", "") == "idle",
          "会话TTL：HTTP 入口拒绝闲置过期的管理员会话");
    // apply 复核保持历史的绝对期限语义，不读本机配置：同一日志在不同配置节点上不会
    // 得到不同结果。生产请求在到达 apply 前已被 HTTP 入口拒绝。
    const sp::Json jsAdminIdle = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeCreateProject(
                                        "proj-admin-ttl", "Admin TTL",
                                        onlineEnv("op-admin-ttl", strAdminIdle,
                                                  strAdminIdleSession, i64Now))),
        "admin idle");
    check(jsAdminIdle.value("ok", false),
          "会话TTL：apply 复核不按本机配置判定闲置（历史/混合版本一致）");

    // ⑥ 项目选择：存在性在已追上 Leader 的 HTTP 预检里校验；管理员也不能选中不存在
    //    项目，失败不得改写会话当前项目。（apply 侧不新增按当前状态拒绝的分支，避免
    //    历史日志在混合版本重放中分歧；推进到 apply 需要单独的命令版本/op 边界。）
    auto [strAdminLive, strAdminLiveSession] =
        seedAdminAndSession(engine, "admin-ttl-live", "admin-ttl-live",
                            i64Now - 1000, i64Now + 100000);
    check(engine.webSelectProject(strAdminLiveSession, strProject).m_nStatus == 200,
          "会话TTL：选择已存在项目成功");
    check(engine.webSelectProject(strAdminLiveSession, "proj-ttl-missing").m_nStatus == 404,
          "会话TTL：选择不存在项目 → 404");
    const EngineResult resAfterMissing = engine.webSession(strAdminLiveSession);
    check(resAfterMissing.m_nStatus == 200 &&
              resAfterMissing.m_jsBody.value("project_id", std::string()) == strProject,
          "会话TTL：失败的选择未改写会话当前项目");
    // cv39 新 op：apply 内基于复制状态复核存在性；预检放行/竞态删除也必须 404。
    const sp::Json jsApplySelectV2 = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeSelectWebProjectV2(strAdminLiveSession,
                                                                  "proj-ttl-missing")),
        "apply select v2");
    check(jsApplySelectV2.value("code", std::string()) == "not_found" &&
              jsApplySelectV2.value("message", std::string()) == "对象不存在",
          "会话TTL：cv39 在 apply 内复核项目存在性 → not_found");
    // 旧 op（cv=1）字节/apply 语义不变：仍按历史行为写入，不能由新版本悄悄改写。
    auto [strAdminLegacyOp, strAdminLegacySession] =
        seedAdminAndSession(engine, "admin-ttl-legacy-op", "admin-ttl-legacy-op",
                            i64Now - 1000, i64Now + 100000);
    const sp::Json jsApplySelectOld = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeSelectWebProject(strAdminLegacySession,
                                                                "proj-ttl-missing")),
        "apply select old");
    check(jsApplySelectOld.value("ok", false),
          "会话TTL：旧 select_web_project 仍按历史语义成功（不变）");
    check(orderSessionForTest(engine, strAdminLegacySession)
                  .value("project_id", std::string()) == "proj-ttl-missing",
          "会话TTL：旧 op 的历史写入结果未被新逻辑改写");
    // cv39 的防御：缺失会话与已撤销会话都由 apply 的 checked 读取/撤销复核拒绝。
    const sp::Json jsV2NoSession = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeSelectWebProjectV2(
                                        sp::sha256Hex("ws-ttl-no-session"), strProject)),
        "apply select v2 no session");
    check(jsV2NoSession.value("code", std::string()) == "unauthorized",
          "会话TTL：cv39 缺失会话 → unauthorized");
    auto [strAdminRevoked, strAdminRevokedSession] =
        seedAdminAndSession(engine, "admin-ttl-revoked", "admin-ttl-revoked",
                            i64Now - 1000, i64Now + 100000);
    (void)strAdminRevoked;
    (void)applyCommandForTest(engine, cmd::encodeRevokeWebSession(strAdminRevokedSession));
    const sp::Json jsV2Revoked = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeSelectWebProjectV2(strAdminRevokedSession,
                                                                  strProject)),
        "apply select v2 revoked");
    check(jsV2Revoked.value("code", std::string()) == "unauthorized",
          "会话TTL：cv39 已撤销会话 → unauthorized（只读复制状态）");

    // ⑦ GC：先到者 min(absolute, idle) + 宽限期后回收；活跃浏览器会话保留。
    const std::string strGcDead = sp::sha256Hex("ws-ttl-gc-dead");
    (void)applyCommandForTest(engine, cmd::encodeCreateWebSession(
        strGcDead, "user-login-up", "", "browser", "metadata,transfer",
        i64Now - 300000, i64Now - 5000, sp::sha256Hex("csrf-ttl-gc-dead")));
    const std::string strGcLive = sp::sha256Hex("ws-ttl-gc-live");
    (void)applyCommandForTest(engine, cmd::encodeCreateWebSession(
        strGcLive, "user-login-up", "", "browser", "metadata,transfer",
        i64Now - 1000, i64Now + 100000, sp::sha256Hex("csrf-ttl-gc-live")));
    check(engine.sweepWebSessions(16) >= 1,
          "会话TTL：GC 回收已过期浏览器会话");
    check(!metaStateForTest(engine)
               ->getGeneric(MetaState::cfMeta(), keyWebSession(strGcDead))
               .has_value(),
          "会话TTL：已过期会话记录被删除");
    check(metaStateForTest(engine)
              ->getGeneric(MetaState::cfMeta(), keyWebSession(strGcLive))
              .has_value(),
          "会话TTL：未过期浏览器会话不被 GC 删除");

    engine.stop();
}

int runEngineAdminUnitTests(const fs::path &pathRoot) {
    // 管理操作的在线化（引擎侧：共用管理命令层 + 队列）。
    testAdminCommandsApply(pathRoot);
    testAdminRevokeAllTokensUsesWatermark(pathRoot);
    testAdminDisableAndRevokeSessionsUseWatermark(pathRoot);
    testWebSessionTtlAndProjectSelection(pathRoot);
    testAdminOpIdempotencyAndAudit(pathRoot);
    testAdminOperatorAuthorization(pathRoot);
    // 两个复制功能标记的管理命令层启用入口（§4「已决」+ §5.3）。
    testAdminFeatureFlagEnable(pathRoot);
    // 第三个标记 conversion_cancel_resolution 的管理命令层启用入口（§9）。
    testAdminConversionCancelResolutionFlagEnable(pathRoot);
    // §9：管理结果、去重和审计原子落盘。
    testAdminDeterministicFailureFirstResult(pathRoot);
    testAdminResultV1FlagBoundary(pathRoot);
    testAdminOperatorAuthPrecedesResultCache(pathRoot);
    testAdminResultBatchAtomicity(pathRoot);
    // 在线管理 HTTP 入口（2026-10-14 裁决）。
    testAdminSessionGate();
    testAdminOpIdDeterminism();
    testAdminOnlineEndToEnd(pathRoot);
    testAdminResumableUploadAssemblyFlag(pathRoot);
    // 项目质量配置与项目激活（cv=10）的读写接口形状与状态码。
    testQualityProjectConfigEndToEnd(pathRoot);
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
    return runEngineAdminUnitTests(pathRoot) == 0 ? 0 : 1;
}
