// 账号/会话/登录失败与租约恢复（引擎单测，P0-6 按域拆分，纯机械搬移）。
// 测试函数体逐字未改；共享 fixture 见 tests/support/（offline_fixtures 依次包含
// support 与 fixtures）。
#include "support/engine_unit_offline_fixtures.h"
#include "support/engine_unit_entrypoints.h"


// 账号与会话基础层（docs/ui-username-password-auth-design.md §3.2/§3.3/§10.1）：
// 用户名规范化、UTF-8 校验、Argon2id 哈希/校验、账号记录编解码往返。
void testWebAuthBasics() {
    // UTF-8 校验：合法与非法（过长编码、代理区、截断）。
    std::string strError;
    check(sp::validUtf8("alice", strError), "ASCII 是合法 UTF-8");
    check(sp::validUtf8("用户", strError), "多字节 UTF-8 合法");
    check(!sp::validUtf8("\xC0\x80", strError), "拒绝过长编码（overlong）");
    check(!sp::validUtf8("\xE0\x80\x80", strError), "拒绝三字节过长编码");
    check(!sp::validUtf8("\xED\xA0\x80", strError), "拒绝代理区码点（U+D800）");
    check(!sp::validUtf8("\xF4\x90\x80\x80", strError), "拒绝超出 U+10FFFF");

    // 标量值计数：按字符而非字节（汉字 3 字节算 1）。
    check(sp::utf8ScalarCount("用户") == 2, "标量值计数按字符而非字节");
    check(sp::utf8ScalarCount("ab") == 2, "ASCII 标量计数");

    // 用户名规范化：ASCII 大小写折叠（ICU 下含 NFC + case-fold）。
    check(sp::normalizeUsername("  Alice  ") == sp::normalizeUsername("alice"),
          "首尾空白裁剪 + 大小写折叠后一致");
    check(sp::normalizeUsername("Alice") != sp::normalizeUsername("bob"),
          "不同用户名折叠后不同");

    // 用户名字符合法性：允许字母数字与 . _ - @，拒绝路径分隔符与空格。
    check(sp::validUsernameChars("alice-01@example.com"), "合法用户名（含 @ . -）");
    check(!sp::validUsernameChars("alice/bob"), "拒绝路径分隔符 /");
    check(!sp::validUsernameChars("alice bob"), "拒绝空格");
    check(!sp::validUsernameChars("a\tb"), "拒绝控制字符");

    // 常量时间比较。
    check(sp::constantTimeEquals("abcd", "abcd"), "相等字符串返回 true");
    check(!sp::constantTimeEquals("abcd", "abce"), "不同字符串返回 false");
    check(!sp::constantTimeEquals("abc", "abcd"), "长度不同返回 false");

    // Argon2id：PHC 字符串、校验正确、错误密码不通过、参数升级判定。
    if (sp::argon2Available()) {
        const std::string strHash = sp::passwordHash("correct-horse-battery");
        check(strHash.starts_with("$argon2id$"), "哈希是 Argon2id PHC 字符串");
        check(sp::passwordVerify(strHash, "correct-horse-battery"), "正确密码校验通过");
        check(!sp::passwordVerify(strHash, "wrong-password"), "错误密码校验失败");
        check(sp::passwordHash("correct-horse-battery") != strHash, "每次加盐产生不同哈希");
        check(!sp::passwordNeedsRehash(strHash), "当前参数无需重哈希");
        check(sp::passwordNeedsRehash("$argon2id$v=19$m=8,t=1,p=1$abc$def"),
              "低参数哈希判定为需要升级");
    } else {
        check(true, "Argon2 不可用：跳过密码哈希检查（部署应安装 libargon2）");
    }

    // 账号/会话记录编解码往返（与离线引导工具共用，布局必须一致）。
    using namespace sp::engine;
    WebUserRecord user;
    user.m_strUserId = "0123456789abcdef0123456789abcdef";
    user.m_strUsername = "Alice";
    user.m_strUsernameNormalized = "alice";
    user.m_strPasswordHash = "$argon2id$v=19$m=65536,t=3,p=1$c2FsdA$aGFzaA";
    user.m_strDisplayName = "Alice";
    user.m_nFailedAttempts = 2;
    const auto optUser = decodeWebUser(encodeWebUser(user));
    check(optUser.has_value() && optUser->m_strUsernameNormalized == "alice" &&
              optUser->m_nFailedAttempts == 2,
          "UserRecord 编解码往返");

    WebSessionRecord session;
    session.m_strUserId = user.m_strUserId;
    session.m_strProjectId = "aaaa";
    session.m_strKind = "browser";
    session.m_strScope = "metadata,transfer";
    session.m_strCsrfDigest = std::string(64, 'a');
    session.i64AbsoluteExpiresMs = 123456;
    const auto optSession = decodeWebSession(encodeWebSession(session));
    check(optSession.has_value() && optSession->m_strKind == "browser" &&
              optSession->i64AbsoluteExpiresMs == 123456,
          "WebSessionRecord 编解码往返");

    // 键布局不重叠：user/id、user/name、user/project 前缀互不干扰。
    check(keyUserName("alice").rfind(std::string(kPrefixUser), 0) == 0,
          "用户名键以 user/ 开头");
    check(keyUserName("alice") != keyWebSession(std::string(64, 'a')),
          "用户名键与会话键空间不同");
    check(keyUserProject("u1", "p1") != keyUserProject("u1", "p2"),
          "不同项目的授权键不同");
}

// 回收限流记录的删除必须带 CAS。扫描到提交之间（毫秒级）若有新请求把该键的
// window_start_ms 刷新为当前，不带条件的删除会清掉**新窗口**的计数（GC 删新鲜数据）。
void testLoginAttemptDeleteCas(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "attempt-cas");
    DistributedEngine engine(makeEngineConfig(pathRoot / "attempt-cas"));
    check(engine.start(), "限流回收 CAS：引擎启动");
    const int64_t i64Now = 1780000000000;
    const int64_t i64OldWindow = i64Now - 7200 * 1000;  // 扫描员看到的是 2 小时前的老窗口

    check(sp::parseJsonStrict(
              applyCommandForTest(engine,
                                  cmd::encodeRecordLoginAttempt("ip", "203.0.113.9", i64Now, 2)),
              "record")
              .value("ok", false),
          "限流记录写入（当前窗口）");

    // 用老窗口提交删除：记录已被刷新 → 必须拒绝，且记录必须还在。
    const sp::Json jsStale = sp::parseJsonStrict(
        applyCommandForTest(engine,
                            cmd::encodeDeleteLoginAttempt("ip", "203.0.113.9", i64OldWindow)),
        "stale delete");
    check(!jsStale.value("ok", false), "窗口已刷新时删除被拒绝");
    check(jsStale.value("code", std::string()) == "invalid_state", "拒绝码为 invalid_state");

    // 带正确窗口的删除（记录仍在）→ 接受；随后再次删除按幂等处理。
    check(sp::parseJsonStrict(
              applyCommandForTest(engine,
                                  cmd::encodeDeleteLoginAttempt("ip", "203.0.113.9", i64Now)),
              "fresh delete")
              .value("ok", false),
          "窗口匹配时删除成功（说明记录没有被前面的误删带走）");
    check(sp::parseJsonStrict(
              applyCommandForTest(engine,
                                  cmd::encodeDeleteLoginAttempt("ip", "203.0.113.9", i64Now)),
              "idem delete")
              .value("ok", false),
          "记录不存在时删除仍幂等");
}

// 旧格式在途提交命令（缺少该修复才引入的三个字段）不得因缺字段直接
// invalid_request——否则跨版本升级时不同版本节点对同一日志产生不同状态。
// 这里用"包不存在"作为可观测终点：走到包校验即说明字段已按确定性值补齐。
void testLegacySubmitCommandAccepted(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "legacy-submit");
    DistributedEngine engine(makeEngineConfig(pathRoot / "legacy-submit"));
    check(engine.start(), "旧格式提交兼容：引擎启动");

    const std::string strLegacy =
        sp::dumpJson({{"op", cmd::kSubmitAnnotationEpisode},
                      {"project_id", "proj-legacy"},
                      {"package_id", "pkg-legacy"},
                      {"episode_index", 0},
                      {"lease_digest", sp::sha256Hex("lease-legacy")},
                      {"draft_revision", 1},
                      {"base_published_version", 0},
                      {"expected_latest_version", 0},
                      {"published_at", "2026-10-08T05:00:01Z"},
                      {"annotation_path", "annotations/lerobot_events/v1/episode-000000.jsonl"},
                      {"blob_id", std::string(32, 'b')},
                      {"blob_size", 2},
                      {"blob_sha256", std::string(64, 'c')},
                      {"idempotency_key", ""}});
    const sp::Json js = sp::parseJsonStrict(applyCommandForTest(engine, strLegacy), "legacy");
    check(js.value("code", std::string()) != "invalid_request",
          "旧格式提交命令不再因缺字段被拒（created_at/submission_id/上限已确定性推导）");
    check(js.value("code", std::string()) == "not_found",
          "推导后继续走到包校验（包不存在 → not_found）");
}

// 租约回收命令必须带 CAS——扫描到提交之间持有者已续租、任务已被重新
// 领取时不得用陈旧快照覆盖新状态；字段缺省的旧格式命令保持原有放行语义（跨版本重放
// 同一日志必须得到相同状态）。
void testLeaseRecoveryCas(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "recovery-cas");
    DistributedEngine engine(makeEngineConfig(pathRoot / "recovery-cas"));
    check(engine.start(), "回收 CAS：引擎启动");
    const std::string strProject = "proj-cas";
    const std::string strTaskId = "task-cas";
    const int64_t i64Lease = 1780000000000;
    const std::string strWorker = "worker-1";

    auto seedRunning = [&](int nAttempts) {
        sp::Json jsTask = {{"task_id", strTaskId},
                           {"project_id", strProject},
                           {"state", "RUNNING"},
                           {"worker_id", strWorker},
                           {"lease_expires_ms", i64Lease},
                           {"attempts", nAttempts},
                           {"progress", 10}};
        (void)applyCommandForTest(engine,
                                  cmd::encodePutConversion(strTaskId, sp::dumpJson(jsTask)));
    };
    auto recovery = [&](const std::string &strState, int64_t i64ExpectedLease,
                        const std::string &strExpectedWorker) {
        sp::Json jsNext = {{"task_id", strTaskId},
                           {"project_id", strProject},
                           {"state", strState},
                           {"worker_id", ""},
                           {"lease_expires_ms", 0},
                           {"attempts", 0}};
        return applyCommandForTest(
            engine, cmd::encodeTransitionConversion(strProject, strTaskId, sp::dumpJson(jsNext),
                                                    true, i64ExpectedLease, strExpectedWorker));
    };

    seedRunning(0);
    const sp::Json jsStale =
        sp::parseJsonStrict(recovery("QUEUED", i64Lease - 1000, strWorker), "stale");
    check(!jsStale.value("ok", false), "持有者已续租时陈旧回收被拒绝");
    check(jsStale.value("code", std::string()) == "stale_recovery", "拒绝码为 stale_recovery");
    const sp::Json jsOtherWorker =
        sp::parseJsonStrict(recovery("QUEUED", i64Lease, "worker-other"), "other");
    check(!jsOtherWorker.value("ok", false), "持有者不一致时陈旧回收被拒绝");
    // 用与快照一致的租约与持有者回收：这一次能成功，即证明前两次被拒时记录未被改动。
    const sp::Json jsOk = sp::parseJsonStrict(recovery("QUEUED", i64Lease, strWorker), "match");
    check(jsOk.value("ok", false), "租约与持有者一致时回收成功");
    check(jsOk.value("response", sp::Json::object()).value("state", std::string()) == "QUEUED",
          "回收后状态为 QUEUED");

    // 评审要求的场景：心跳已提交（原持有者把租约续到更晚），随后基于旧快照的回收必须不生效。
    seedRunning(0);
    auto heartbeat = [&](int64_t i64NewLease) {
        sp::Json jsNext = {{"task_id", strTaskId},
                           {"project_id", strProject},
                           {"state", "RUNNING"},
                           {"worker_id", strWorker},
                           {"lease_expires_ms", i64NewLease},
                           {"attempts", 0}};
        return applyCommandForTest(
            engine, cmd::encodeTransitionConversion(strProject, strTaskId, sp::dumpJson(jsNext),
                                                    false));
    };
    const sp::Json jsHeartbeat =
        sp::parseJsonStrict(heartbeat(i64Lease + 30000), "heartbeat");
    check(jsHeartbeat.value("ok", false), "持有者心跳把租约续期并提交");
    const sp::Json jsAfterHeartbeat =
        sp::parseJsonStrict(recovery("QUEUED", i64Lease, strWorker), "after-heartbeat");
    check(!jsAfterHeartbeat.value("ok", false), "心跳已提交后基于旧快照的回收不生效");
    check(jsAfterHeartbeat.value("code", std::string()) == "stale_recovery",
          "心跳已提交后回收返回 stale_recovery");
    const sp::Json jsRenewed =
        sp::parseJsonStrict(recovery("QUEUED", i64Lease + 30000, strWorker), "after-renewed");
    check(jsRenewed.value("ok", false), "按续期后的租约回收成功（记录未被旧快照改动）");
    check(jsRenewed.value("response", sp::Json::object()).value("state", std::string()) == "QUEUED",
          "按续期租约回收后状态为 QUEUED");

    // 旧格式命令（无 CAS 字段）必须保持放行语义。
    seedRunning(0);
    sp::Json jsLegacyNext = {{"task_id", strTaskId},
                             {"project_id", strProject},
                             {"state", "QUEUED"},
                             {"lease_expires_ms", 0}};
    const sp::Json jsLegacy = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeTransitionConversion(
                                        strProject, strTaskId, sp::dumpJson(jsLegacyNext), true)),
        "legacy");
    check(jsLegacy.value("ok", false), "旧格式回收命令（无 CAS 字段）保持原有放行语义");

    // 尝试次数用尽分支同样带 CAS。
    seedRunning(99);
    sp::Json jsNextFailed = {{"task_id", strTaskId},
                             {"project_id", strProject},
                             {"state", "FAILED"},
                             {"worker_id", strWorker},
                             {"lease_expires_ms", 0},
                             {"attempts", 99}};
    const sp::Json jsFailed = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeTransitionConversion(
                                        strProject, strTaskId, sp::dumpJson(jsNextFailed), true,
                                        i64Lease, strWorker)),
        "failed");
    check(jsFailed.value("ok", false), "尝试次数用尽时带 CAS 的回收被接受");
    check(jsFailed.value("response", sp::Json::object()).value("state", std::string()) == "FAILED",
          "回收后状态为 FAILED");
}

// 登录成功后的失败计数清理必须是"一条命令、一个 WriteBatch"且调用方
// 检查结果。用"窗口不匹配的删除"（delete_login_attempt 的 CAS）作判别器观察记录是否还在。
void testClearLoginStateAtomic(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "clear-login-state");
    DistributedEngine engine(makeEngineConfig(pathRoot / "clear-login-state"));
    check(engine.start(), "登录状态清理：引擎启动");
    const std::string strUserId = "user-clear";
    const std::string strNormalized = "clearcase";
    const int64_t i64Now = 1780000000000;
    check(sp::parseJsonStrict(applyCommandForTest(
                                  engine, cmd::encodeCreateWebUser(strUserId, "ClearCase",
                                                                 strNormalized, "hash-x",
                                                                 "Clear Case", i64Now)),
                              "create user")
              .value("ok", false),
          "播种用户记录");
    check(sp::parseJsonStrict(applyCommandForTest(
                                  engine, cmd::encodeRecordLoginAttempt("username", strNormalized,
                                                                        i64Now, 5)),
                              "attempt")
              .value("ok", false),
          "播种限流窗口记录");
    const sp::Json jsBefore = sp::parseJsonStrict(
        applyCommandForTest(engine,
                            cmd::encodeDeleteLoginAttempt("username", strNormalized, i64Now - 1000)),
        "probe before");
    check(jsBefore.value("code", std::string()) == "invalid_state",
          "清理前限流记录存在（CAS 判别器拒绝陈旧删除）");

    check(sp::parseJsonStrict(
              applyCommandForTest(
                  engine, cmd::encodeClearLoginState("username", strNormalized, strUserId)),
              "clear")
              .value("ok", false),
          "clear_login_state 一条命令原子清理成功");
    const sp::Json jsAfter = sp::parseJsonStrict(
        applyCommandForTest(engine,
                            cmd::encodeDeleteLoginAttempt("username", strNormalized, i64Now - 1000)),
        "probe after");
    check(jsAfter.value("ok", false),
          "清理后限流记录已不在（同一 CAS 判别器转为幂等 ok）");

    const sp::Json jsMissing = sp::parseJsonStrict(
        applyCommandForTest(engine,
                            cmd::encodeClearLoginState("username", "nobody", "user-missing")),
        "missing");
    check(jsMissing.value("code", std::string()) == "not_found", "用户不存在时清理显式失败");
    const sp::Json jsBad = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeClearLoginState("username", "", strUserId)), "bad");
    check(jsBad.value("code", std::string()) == "invalid_request", "字段缺失时清理显式失败");
}

// 预览索引（Blob）读取必须在读正文之前限大小。
void testPreviewIndexSizeCap(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "blob-cap");
    const sp::Config config = makeEngineConfig(pathRoot / "blob-cap");
    DistributedEngine engine(config);
    check(engine.start(), "预览索引上限：引擎启动");
    check(sp::Config().m_u64AnnotationPreviewIndexMaxBytes == (8ULL << 20),
          "预览索引读取上限默认 8 MiB");
    const std::string strProject = "proj-cap";

    // 小块：数据写进引擎使用的同一个 ChunkStore 目录（ChunkStore 按 m_pathRoot 派生路径）。
    const std::string strSmall = "tiny-blob-payload";
    const std::string strSmallId = sp::sha256Hex(strSmall);
    ChunkStore store(config);
    store.prepare();
    check(store.writeChunk("req-cap", strSmallId, strSmall.data(), strSmall.size()).m_bOk,
          "写入被测块数据");
    ChunkRecord chunkSmall;
    chunkSmall.m_strChunkId = strSmallId;
    chunkSmall.m_u64Length = strSmall.size();
    chunkSmall.m_strSha256 = strSmallId;
    chunkSmall.m_vReplicaNodes = {"node-1"};
    (void)applyCommandForTest(engine, cmd::encodePutChunk(chunkSmall));
    ObjectRecord objectSmall;
    objectSmall.m_strObjectId = strSmallId;
    objectSmall.m_strTenant = strProject;
    objectSmall.m_u64Size = strSmall.size();
    objectSmall.m_u32ChunkCount = 1;
    objectSmall.m_u64Version = 1;
    ChunkRef refSmall;
    refSmall.m_u32Index = 0;
    refSmall.m_strChunkId = strSmallId;
    refSmall.m_u64Length = strSmall.size();
    objectSmall.m_vChunks = {refSmall};
    (void)applyCommandForTest(engine, cmd::encodePutObject(objectSmall));
    std::string strOut;
    bool bTooLarge = false;
    check(readBlobFromMetadataForTest(engine, strProject, strSmallId, 8ULL << 20, &bTooLarge,
                                      strOut),
          "上限内的 Blob 读取成功");
    check(!bTooLarge, "上限内不报告超限");
    check(strOut == strSmall, "读回内容与写入一致");

    // 超大对象：块数据故意不存在——上限检查必须在读正文之前生效，否则这里会去读 9 MiB。
    const uint64_t u64Big = 9ULL << 20;
    const std::string strBigId = sp::sha256Hex("oversize-sentinel");
    ChunkRecord chunkBig;
    chunkBig.m_strChunkId = strBigId;
    chunkBig.m_u64Length = u64Big;
    chunkBig.m_strSha256 = strBigId;
    chunkBig.m_vReplicaNodes = {"node-1"};
    (void)applyCommandForTest(engine, cmd::encodePutChunk(chunkBig));
    ObjectRecord objectBig;
    objectBig.m_strObjectId = strBigId;
    objectBig.m_strTenant = strProject;
    objectBig.m_u64Size = u64Big;
    objectBig.m_u32ChunkCount = 1;
    objectBig.m_u64Version = 1;
    ChunkRef refBig;
    refBig.m_u32Index = 0;
    refBig.m_strChunkId = strBigId;
    refBig.m_u64Length = u64Big;
    objectBig.m_vChunks = {refBig};
    (void)applyCommandForTest(engine, cmd::encodePutObject(objectBig));
    std::string strBigOut;
    bool bBigTooLarge = false;
    check(!readBlobFromMetadataForTest(engine, strProject, strBigId, 8ULL << 20, &bBigTooLarge,
                                       strBigOut),
          "超过上限的 Blob 被拒绝");
    check(bBigTooLarge, "超限被标记为 too_large（读正文之前判定）");
    check(strBigOut.empty(), "超限时不返回任何内容");
    bool bNoCapTooLarge = true;
    check(!readBlobFromMetadataForTest(engine, strProject, strBigId, 0, &bNoCapTooLarge, strBigOut),
          "不设上限时按原路径读取（块数据缺失 → 失败）");
    check(!bNoCapTooLarge, "不设上限时不报告超限");
}

// 未知用户、口令错误、禁用、锁定四类认证失败必须共用同一条工作路径——一次
// 可执行的 Argon2id 验证之后都提交一次失败结果命令（未知/禁用/锁定在 apply 内是无操作，
// 但 Raft 往返不能省，否则响应耗时可枚举用户）。状态机条件无操作时只有提交次数可观测，
// 因此判据取"提交次数 +1"；计数是否真的递增只在"匹配的启用未锁定用户且口令错误"时发生。
void testLoginFailurePathIsUniform(const fs::path &pathRoot) {
    using namespace sp::engine;
    if (!sp::argon2Available()) {
        check(true, "Argon2 不可用：跳过登录失败路径一致性用例（运行期登录整体不可用）");
        return;
    }
    // dummy PHC 必须走完整 KDF：解析失败会在微秒级返回，与真实哈希相差三个数量级。
    const std::string strRealHash = sp::passwordHash("correct-password-uniform");
    const std::string strDummyHash =
        "$argon2id$v=19$m=65536,t=3,p=1$AAAAAAAAAAAAAAAAAAAAAA$"
        "0AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA";
    const auto tpDummyStart = std::chrono::steady_clock::now();
    (void)sp::passwordVerify(strDummyHash, "whatever");
    const double dDummyMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                  tpDummyStart)
            .count();
    check(dDummyMs > 1.0,
          "dummy PHC 在有效参数下完成 KDF（实测 " + std::to_string(dDummyMs) + "ms）");

    fs::remove_all(pathRoot / "login-uniform");
    DistributedEngine engine(makeEngineConfig(pathRoot / "login-uniform"));
    check(engine.start(), "登录失败路径：引擎启动");
    waitEngineLeader(engine, "登录失败路径");

    const int64_t i64Now = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::system_clock::now().time_since_epoch())
                              .count();
    const std::string strWrongId = "user-uniform-wrong";
    const std::string strDisabledId = "user-uniform-disabled";
    const std::string strLockedId = "user-uniform-locked";
    for (const std::string &strId : {strWrongId, strDisabledId, strLockedId}) {
        (void)applyCommandForTest(engine, cmd::encodeCreateWebUser(strId, strId, strId,
                                                                  strRealHash, strId, i64Now));
    }
    // 禁用用户：经离线来源的管理命令直接改状态机（与既有管理用例同法）。
    {
        cmd::AdminEnvelope envOffline;
        envOffline.m_strAdminOpId = "op-uniform-disable";
        envOffline.m_strOperatorUserId = "offline-queue";
        envOffline.m_strSource = cmd::kAdminSourceOfflineQueue;
        envOffline.m_i64NowMs = i64Now;
        (void)applyCommandForTest(
            engine, cmd::encodeSetWebUserDisabled(strDisabledId, true, envOffline));
    }
    // 锁定用户：直接植入"锁定截止时间在未来"的记录（登录路径按当前记录判定）。
    {
        WebUserRecord record;
        record.m_strUserId = strLockedId;
        record.m_strUsername = strLockedId;
        record.m_strUsernameNormalized = strLockedId;
        record.m_strPasswordHash = strRealHash;
        record.m_strDisplayName = strLockedId;
        record.m_nFailedAttempts = 3;
        record.i64LockedUntilMs = i64Now + 600000;
        // 两个键都写：按名查到的记录只是副本，登录仍以 user/<id> 为权威。
        const std::string strLockedJson = encodeWebUser(record);
        check(metaStateForTest(engine)->applyBatch(
                  {MetaState::rawPut(MetaState::cfMeta(), keyUser(strLockedId), strLockedJson),
                   MetaState::rawPut(MetaState::cfMeta(), keyUserName(strLockedId),
                                     strLockedJson)}),
              "植入已锁定用户记录");
    }

    const std::vector<std::pair<std::string, std::string>> vCases = {
        {"unknown-user-uniform", "whatever"},         // 未知用户
        {strWrongId, "wrong-password-uniform"},       // 口令错误
        {strDisabledId, "correct-password-uniform"},  // 禁用（口令正确）
        {strLockedId, "correct-password-uniform"},    // 锁定（口令正确）
    };
    for (const auto &[strUsername, strPassword] : vCases) {
        const uint64_t u64Before = loginFailureSubmitsForTest(engine);
        const EngineResult resLogin =
            engine.webLogin(strUsername, strPassword, "program", "127.0.0.1");
        const uint64_t u64After = loginFailureSubmitsForTest(engine);
        const sp::Json jsError =
            resLogin.m_jsBody.is_object() && resLogin.m_jsBody.contains("error")
                ? resLogin.m_jsBody["error"]
                : sp::Json(nullptr);
        check(resLogin.m_nStatus == 401,
              "四类失败统一 401 invalid_credentials：" + strUsername);
        check(jsError.is_object() &&
                  jsError.value("code", std::string()) == "invalid_credentials",
              "四类失败同一错误码：" + strUsername);
        check(u64After == u64Before + 1,
              "四类失败各提交一次失败结果命令（未省略 Raft 往返）：" + strUsername);
    }
    // 只有"存在且启用未锁定且口令错误"才递增失败计数；其余三类是无操作。
    const auto fnFailedAttempts = [&](const std::string &strUserId) -> int {
        const auto optRaw =
            metaStateForTest(engine)->getGeneric(MetaState::cfMeta(), keyUserName(strUserId));
        const auto optUser = optRaw.has_value() ? decodeWebUser(*optRaw) : std::nullopt;
        return optUser.has_value() ? optUser->m_nFailedAttempts : -1;
    };
    check(fnFailedAttempts(strWrongId) == 1, "口令错误：失败计数 +1");
    check(fnFailedAttempts(strDisabledId) == 0, "禁用用户：再次失败不计数");
    check(fnFailedAttempts(strLockedId) == 3, "仍锁定的用户：再次失败不叠加计数");
    engine.stop();
}

// 服务端侧：`X-Project-ID` 解析进 webSession 的按请求项目视图——此前单测
// 只以单参数调用过 webSession，带项目参数的分支（403/404、按请求重算 can_write、
// 不改会话当前项目）在 sanitizer 与单测下从未被执行。这里把四条契约一次钉住。
void testWebSessionPerRequestProject(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "websession-project");
    sp::Config config = makeEngineConfig(pathRoot / "websession-project");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "按请求项目：引擎启动");
    std::string strDetail;
    for (int nWait = 0; nWait < 150 && !engine.ready(strDetail); ++nWait) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(engine.ready(strDetail), "按请求项目：选举完成后就绪");

    const int64_t i64Now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    const std::string strUser = "user-proj";
    const std::string strP1 = "proj-p1";
    const std::string strP2 = "proj-p2";
    check(metaStateForTest(engine)->putProject(strP1, sp::dumpJson({{"project_id", strP1}, {"project_name", "P1"}})), "按请求项目：建立P1");
    check(metaStateForTest(engine)->putProject(strP2, sp::dumpJson({{"project_id", strP2}, {"project_name", "P2"}})), "按请求项目：建立P2");
    (void)applyCommandForTest(engine, cmd::encodeCreateWebUser(
        strUser, "proj-user", "proj-user", "unused-hash", "Proj User", i64Now));
    (void)applyCommandForTest(engine, cmd::encodeSetWebUserProject(strUser, strP1, true));
    (void)applyCommandForTest(engine, cmd::encodeSetWebUserProject(strUser, strP2, false));

    const std::string strBrowser = sp::sha256Hex("ws-browser");
    const std::string strProgram = sp::sha256Hex("ws-program");
    (void)applyCommandForTest(engine, cmd::encodeCreateWebSession(
        strBrowser, strUser, strP1, "browser", "metadata,transfer", i64Now,
        i64Now + 3600000, sp::sha256Hex("csrf-b")));
    (void)applyCommandForTest(engine, cmd::encodeCreateWebSession(
        strProgram, strUser, strP1, "program", "metadata", i64Now,
        i64Now + 3600000, sp::sha256Hex("csrf-p")));

    // ① 未指定请求项目：会话自己的当前项目（P1，可写）。
    const auto resOwn = engine.webSession(strBrowser);
    check(resOwn.m_nStatus == 200 && resOwn.m_jsBody.value("project_id", "") == strP1,
          "按请求项目：不带参数时用会话当前项目");

    // ② 指定一个**只读**项目：本次视图切到 P2 且 can_write 必须随之重算为 false。
    const auto resReadOnly = engine.webSession(strBrowser, strP2);
    check(resReadOnly.m_nStatus == 200 &&
              resReadOnly.m_jsBody.value("project_id", "") == strP2 &&
              !resReadOnly.m_jsBody.value("can_write", true),
          "按请求项目：只读项目只改本次视图且 can_write=false");

    // ③ 未授权/不存在的项目：统一 404（不泄露存在性）。
    check(engine.webSession(strBrowser, "proj-not-granted").m_nStatus == 404,
          "按请求项目：未授权项目 404");

    // ④ 请求项目只影响本次授权视图，**不得**修改会话当前项目。
    const auto resAfter = engine.webSession(strBrowser);
    check(resAfter.m_nStatus == 200 && resAfter.m_jsBody.value("project_id", "") == strP1,
          "按请求项目：不修改会话当前项目（跨标签页切换不串任务）");

    // ⑤ 仅浏览器会话可指定请求项目：程序会话带项目参数 403。
    check(engine.webSession(strProgram, strP2).m_nStatus == 403,
          "按请求项目：程序会话指定项目 403");

    // A request authorized before a grant change must be denied at replicated apply.
    const std::string strTask = "revoked-permission-task";
    sp::Json jsCommand = sp::parseJsonStrict(cmd::encodePutConversion(strTask,
        sp::dumpJson({{"task_id", strTask}, {"project_id", strP1}, {"state", "QUEUED"}})), "protected command");
    jsCommand["cv"] = 7;
    jsCommand["request_authorization"] = {{"project_id", strP1}, {"user_id", strUser},
        {"session_digest", strBrowser}, {"permission", "annotation.edit"}, {"now_ms", i64Now}};
    WebUserProjectRecord grant;
    grant.m_strUserId = strUser; grant.m_strProjectId = strP1;
    grant.m_jsPermissions = sp::Json::array({"data.read"}); grant.m_bCanWrite = false;
    check(metaStateForTest(engine)->putGeneric(MetaState::cfMeta(), keyUserProject(strUser, strP1), encodeUserProject(grant)), "权限撤销：更新当前项目授权");
    const sp::Json jsDenied = sp::parseJsonStrict(applyCommandForTest(engine, sp::dumpJson(jsCommand)), "revoked apply");
    check(!jsDenied.value("ok", true) && jsDenied.value("code", "") == "forbidden", "权限撤销：已预检的旧请求在 apply 再次被拒绝");
    check(!metaStateForTest(engine)->getConversion(strTask).has_value(), "权限撤销：被拒请求不产生任务");
}

// 3.5 租约回收：命令里的 now_ms 早于租约到期时刻时回收必须被拒。
// 判别性：撤销 apply 内的时间比较后，第一条"提前回收"断言失败。
void testLeaseRecoveryRequiresExpiryTime(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "recovery-time");
    DistributedEngine engine(makeEngineConfig(pathRoot / "recovery-time"));
    check(engine.start(), "租约时间：引擎启动");
    const std::string strProject = "proj-time";
    const std::string strTaskId = "task-time";
    const std::string strWorker = "worker-time";
    const int64_t i64Lease = 1780023000000;

    sp::Json jsTask = {{"task_id", strTaskId},
                       {"project_id", strProject},
                       {"state", "RUNNING"},
                       {"worker_id", strWorker},
                       {"lease_expires_ms", i64Lease},
                       {"attempts", 0},
                       {"progress", 10}};
    (void)applyCommandForTest(engine,
                              cmd::encodePutConversion(strTaskId, sp::dumpJson(jsTask)));

    auto recovery = [&](int64_t i64ExpectedLease, int64_t i64NowMs) {
        sp::Json jsNext = {{"task_id", strTaskId},
                           {"project_id", strProject},
                           {"state", "QUEUED"},
                           {"worker_id", ""},
                           {"lease_expires_ms", 0},
                           {"attempts", 0}};
        return sp::parseJsonStrict(
            applyCommandForTest(engine,
                                cmd::encodeTransitionConversion(
                                    strProject, strTaskId, sp::dumpJson(jsNext), true,
                                    i64ExpectedLease, strWorker, i64NowMs)),
            "recovery");
    };

    // 命令 now_ms 早于租约到期时刻（该节点墙钟偏快）→ 拒绝，任务保持 RUNNING。
    const sp::Json jsEarly = recovery(i64Lease, i64Lease - 60000);
    check(!jsEarly.value("ok", false), "租约时间：now_ms 早于租约到期时回收必须被拒");
    check(jsEarly.value("code", std::string()) == "lease_still_valid",
          "租约时间：拒绝码为 lease_still_valid");
    const auto optStill = conversionRawForTest(engine, strTaskId);
    check(optStill.has_value() &&
              sp::parseJsonStrict(*optStill, "task").value("state", std::string()) == "RUNNING",
          "租约时间：被拒后任务仍在 RUNNING");

    // 命令 now_ms 恰好等于租约到期时刻 → 允许回收（lease_expires_ms <= now_ms）。
    const sp::Json jsExpired = recovery(i64Lease, i64Lease);
    check(jsExpired.value("ok", false), "租约时间：now_ms 等于到期时刻时回收成功");
    check(jsExpired.value("response", sp::Json::object()).value("state", std::string()) == "QUEUED",
          "租约时间：回收后状态为 QUEUED");

    // 旧格式回收命令（无 now_ms 字段）保持放行语义（重放兼容）。
    sp::Json jsReSeed = {{"task_id", strTaskId},
                         {"project_id", strProject},
                         {"state", "RUNNING"},
                         {"worker_id", strWorker},
                         {"lease_expires_ms", i64Lease},
                         {"attempts", 0}};
    (void)applyCommandForTest(engine,
                              cmd::encodePutConversion(strTaskId, sp::dumpJson(jsReSeed)));
    sp::Json jsLegacyNext = {{"task_id", strTaskId},
                             {"project_id", strProject},
                             {"state", "QUEUED"},
                             {"worker_id", ""},
                             {"lease_expires_ms", 0}};
    const sp::Json jsLegacy = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeTransitionConversion(
                                        strProject, strTaskId, sp::dumpJson(jsLegacyNext), true,
                                        i64Lease, strWorker)),
        "legacy-recovery");
    check(jsLegacy.value("ok", false), "租约时间：旧格式回收命令（无 now_ms）保持放行");
    engine.stop();
}

int runEngineAnnotationAuthUnitTests(const fs::path &pathRoot) {
    testWebAuthBasics();
    testLoginAttemptDeleteCas(pathRoot);
    testLoginFailurePathIsUniform(pathRoot);
    testLegacySubmitCommandAccepted(pathRoot);
    testWebSessionPerRequestProject(pathRoot);
    testLeaseRecoveryCas(pathRoot);
    testClearLoginStateAtomic(pathRoot);
    testPreviewIndexSizeCap(pathRoot);
    testLeaseRecoveryRequiresExpiryTime(pathRoot);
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
    return runEngineAnnotationAuthUnitTests(pathRoot) == 0 ? 0 : 1;
}
